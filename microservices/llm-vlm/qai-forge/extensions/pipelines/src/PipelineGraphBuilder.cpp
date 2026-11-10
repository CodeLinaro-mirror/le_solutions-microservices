// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineGraphBuilder.h"

#include <algorithm>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace qai_forge::pipelines::internal {

using qai_forge::pipelines::MapStageSpec;
using qai_forge::pipelines::PipelineSpec;
using qai_forge::pipelines::PipelineSpecError;
using qai_forge::pipelines::PipelineStageSpec;
using qai_forge::pipelines::RepeatStageSpec;
using qai_forge::pipelines::StageKind;

namespace {

std::vector<std::string> mapValues(const std::map<std::string, std::string>& m) {
    std::vector<std::string> out;
    out.reserve(m.size());
    for (const auto& [k, v] : m) {
        (void)k;
        out.push_back(v);
    }
    return out;
}

void appendUnique(std::vector<std::string>& dst, const std::vector<std::string>& src) {
    for (const auto& s : src) {
        if (std::find(dst.begin(), dst.end(), s) == dst.end()) {
            dst.push_back(s);
        }
    }
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Dependency extraction
// ─────────────────────────────────────────────────────────────────────────────
std::vector<std::string> PipelineGraphBuilder::extractDependencies(const PipelineStageSpec& stage) {
    switch (stage.kind) {
        case StageKind::Model: {
            if (!stage.model.has_value()) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=model missing model spec");
            }
            std::vector<std::string> deps = mapValues(stage.model->inputs);
            if (stage.model->prompt_edge.has_value()) deps.push_back(*stage.model->prompt_edge);
            if (stage.model->messages_edge.has_value()) deps.push_back(*stage.model->messages_edge);
            return deps;
        }
        case StageKind::Transform: {
            if (!stage.transform.has_value()) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=transform missing transform spec");
            }
            // param_edges values are runtime dependencies too — a param
            // sourced from another stage's output must be visible to the
            // topological sort, same as a tensor input edge.
            std::vector<std::string> deps = mapValues(stage.transform->inputs);
            appendUnique(deps, mapValues(stage.transform->param_edges));
            return deps;
        }
        case StageKind::Map: {
            if (!stage.map_spec) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=map missing map spec");
            }
            std::vector<std::string> deps = mapValues(stage.map_spec->inputs);
            deps.push_back(stage.map_spec->over);
            return deps;
        }
        case StageKind::Repeat: {
            if (!stage.repeat_spec) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=repeat missing repeat spec");
            }
            return mapValues(stage.repeat_spec->inputs);
        }
        case StageKind::Const: {
            // Const stages carry no dependencies — their value is baked
            // into the spec itself.
            return {};
        }
    }
    throw PipelineSpecError("stage '" + stage.id + "': unknown stage kind");
}

// ─────────────────────────────────────────────────────────────────────────────
// Nested-body visibility
// ─────────────────────────────────────────────────────────────────────────────
std::vector<std::string> PipelineGraphBuilder::mapBodyDeclaredInputs(
    const MapStageSpec& map_spec,
    const std::vector<std::string>& parent_visible) {
    std::vector<std::string> visible = parent_visible;
    for (const auto& [alias, producer] : map_spec.inputs) {
        (void)producer;
        if (std::find(visible.begin(), visible.end(), alias) == visible.end()) {
            visible.push_back(alias);
        }
    }
    if (!map_spec.item_binding.empty() &&
        std::find(visible.begin(), visible.end(), map_spec.item_binding) == visible.end()) {
        visible.push_back(map_spec.item_binding);
    }
    return visible;
}

std::vector<std::string> PipelineGraphBuilder::repeatBodyDeclaredInputs(
    const RepeatStageSpec& repeat_spec,
    const std::vector<std::string>& parent_visible) {
    std::vector<std::string> visible = parent_visible;
    for (const auto& [alias, producer] : repeat_spec.inputs) {
        (void)producer;
        if (std::find(visible.begin(), visible.end(), alias) == visible.end()) {
            visible.push_back(alias);
        }
    }
    for (const auto& carry : repeat_spec.carry_names) {
        if (std::find(visible.begin(), visible.end(), carry) == visible.end()) {
            visible.push_back(carry);
        }
    }
    if (repeat_spec.index_binding.has_value() &&
        std::find(visible.begin(), visible.end(), *repeat_spec.index_binding) == visible.end()) {
        visible.push_back(*repeat_spec.index_binding);
    }
    return visible;
}

// ─────────────────────────────────────────────────────────────────────────────
// Map/repeat wiring validation
// ─────────────────────────────────────────────────────────────────────────────
void PipelineGraphBuilder::validateMapWiring(const MapStageSpec& map_spec,
                                              const PipelineGraph& nested_body,
                                              const std::string& stage_id) {
    if (map_spec.collect.empty()) {
        throw PipelineSpecError("map stage '" + stage_id + "': 'collect' must be set");
    }
    if (nested_body.producer_of.find(map_spec.collect) == nested_body.producer_of.end()) {
        throw PipelineSpecError(
            "map stage '" + stage_id + "': collect edge '" + map_spec.collect +
            "' is not produced by any stage in the map body");
    }
}

void PipelineGraphBuilder::validateRepeatWiring(const RepeatStageSpec& repeat_spec,
                                                 const PipelineGraph& nested_body,
                                                 const PipelineStageSpec& owning_stage) {
    if (repeat_spec.count <= 0) {
        throw PipelineSpecError("repeat stage '" + owning_stage.id + "': count must be positive");
    }
    if (repeat_spec.carry_names.empty()) {
        throw PipelineSpecError("repeat stage '" + owning_stage.id + "': carry_names must be non-empty");
    }

    // Every carry port must be seeded by repeat_spec.inputs...
    for (const auto& carry : repeat_spec.carry_names) {
        bool seeded = repeat_spec.inputs.find(carry) != repeat_spec.inputs.end();
        if (!seeded) {
            throw PipelineSpecError(
                "repeat stage '" + owning_stage.id + "': carry port '" + carry +
                "' has no seed in repeat.inputs");
        }
        // ...and produced by the body's own stage outputs.
        if (nested_body.producer_of.find(carry) == nested_body.producer_of.end()) {
            throw PipelineSpecError(
                "repeat stage '" + owning_stage.id + "': carry port '" + carry +
                "' is not re-produced by any stage in the repeat body");
        }
    }

    if (owning_stage.outputs.size() != repeat_spec.carry_names.size()) {
        throw PipelineSpecError(
            "repeat stage '" + owning_stage.id + "': outputs count (" +
            std::to_string(owning_stage.outputs.size()) + ") must equal carry_names count (" +
            std::to_string(repeat_spec.carry_names.size()) + ")");
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Producer map, dependency graph, stable Kahn sort
// ─────────────────────────────────────────────────────────────────────────────
PipelineGraph PipelineGraphBuilder::buildScope(
    const std::vector<PipelineStageSpec>& stages,
    const std::vector<std::string>& declared_inputs,
    const std::vector<std::string>& shadowable_inputs) {

    PipelineGraph graph;
    graph.declared_inputs = declared_inputs;

    const std::unordered_set<std::string> declared_set(declared_inputs.begin(), declared_inputs.end());
    const std::unordered_set<std::string> shadow_set(shadowable_inputs.begin(), shadowable_inputs.end());

    // ── Producer map ────────────────────────────────────────────────────────
    std::unordered_map<std::string, size_t> producer_of;  // edge -> stage index
    std::unordered_set<std::string> seen_ids;

    for (size_t i = 0; i < stages.size(); ++i) {
        const PipelineStageSpec& stage = stages[i];

        if (stage.id.empty()) {
            throw PipelineSpecError("stage at index " + std::to_string(i) + ": empty stage id");
        }
        if (!seen_ids.insert(stage.id).second) {
            throw PipelineSpecError("duplicate stage id: '" + stage.id + "'");
        }

        for (const auto& out_edge : stage.outputs) {
            if (out_edge.empty()) {
                throw PipelineSpecError("stage '" + stage.id + "': empty output edge name");
            }
            // A shadowable input (repeat carry port) is explicitly allowed
            // to also be a stage output of the same name — the declared
            // input always wins for dependency resolution (see shadow_set
            // use below); any other declared-input/output name collision
            // is still rejected.
            if (declared_set.count(out_edge) && !shadow_set.count(out_edge)) {
                throw PipelineSpecError(
                    "stage '" + stage.id + "': output edge '" + out_edge +
                    "' conflicts with a declared scope input");
            }
            auto [it, inserted] = producer_of.emplace(out_edge, i);
            if (!inserted) {
                throw PipelineSpecError(
                    "duplicate producer for edge '" + out_edge + "' (stages '" +
                    stages[it->second].id + "' and '" + stage.id + "')");
            }
        }
    }

    // ── Build GraphStage list (unsorted), validating dependency edges ──────
    std::vector<GraphStage> unsorted;
    unsorted.reserve(stages.size());

    for (size_t i = 0; i < stages.size(); ++i) {
        const PipelineStageSpec& stage = stages[i];
        GraphStage gs;
        gs.spec = &stage;
        gs.declaration_index = i;
        gs.dependency_edges = extractDependencies(stage);

        for (const auto& dep : gs.dependency_edges) {
            if (dep.empty()) {
                throw PipelineSpecError("stage '" + stage.id + "': empty dependency edge name");
            }
            bool is_declared = declared_set.count(dep) > 0;
            // A shadowed dep (repeat carry port) always resolves to the
            // externally-supplied declared value, never to this scope's
            // own producer of the same name — a stage reading AND
            // re-producing a carry port under one edge name is the whole
            // point of the shadow mechanism, not a self-dependency/cycle.
            bool is_shadowed = shadow_set.count(dep) > 0;
            bool is_produced = producer_of.count(dep) > 0 && !is_shadowed;
            if (!is_declared && !is_produced) {
                throw PipelineSpecError(
                    "stage '" + stage.id + "': references unknown edge '" + dep + "'");
            }
            if (is_produced && producer_of.at(dep) == i) {
                throw PipelineSpecError(
                    "stage '" + stage.id + "': self-dependency on edge '" + dep + "'");
            }
        }

        // Recursively compile + validate nested bodies before this stage is
        // considered fully built, so a bad nested body fails at build() time
        // regardless of where in the Kahn order the owning stage ends up.
        if (stage.kind == StageKind::Map) {
            const auto& parent_visible_base = declared_inputs;
            std::vector<std::string> parent_visible = parent_visible_base;
            for (const auto& [edge, idx] : producer_of) {
                (void)idx;
                appendUnique(parent_visible, {edge});
            }
            std::vector<std::string> body_inputs =
                mapBodyDeclaredInputs(*stage.map_spec, parent_visible);
            auto nested = std::make_shared<PipelineGraph>(
                buildScope(stage.map_spec->body, body_inputs));
            validateMapWiring(*stage.map_spec, *nested, stage.id);
            gs.nested_body = nested;
        } else if (stage.kind == StageKind::Repeat) {
            std::vector<std::string> parent_visible = declared_inputs;
            for (const auto& [edge, idx] : producer_of) {
                (void)idx;
                appendUnique(parent_visible, {edge});
            }
            std::vector<std::string> body_inputs =
                repeatBodyDeclaredInputs(*stage.repeat_spec, parent_visible);
            // carry_names must be shadowable within the repeat body: the
            // stage that re-produces a carry port's updated value for the
            // next iteration does so under the SAME edge name it also
            // reads as a declared input (the previous iteration's carried
            // value) — see buildScope's shadowable_inputs parameter.
            auto nested = std::make_shared<PipelineGraph>(
                buildScope(stage.repeat_spec->body, body_inputs, stage.repeat_spec->carry_names));
            validateRepeatWiring(*stage.repeat_spec, *nested, stage);
            gs.nested_body = nested;
        }

        unsorted.push_back(std::move(gs));
    }

    // ── Dependency graph: indegree / dependents from produced edges only ──────
    std::vector<int> indegree(unsorted.size(), 0);
    std::vector<std::vector<size_t>> dependents(unsorted.size());

    for (size_t i = 0; i < unsorted.size(); ++i) {
        for (const auto& dep : unsorted[i].dependency_edges) {
            // Shadowed deps (repeat carry ports) are always satisfied
            // externally, even if this scope also has a producer of the
            // same name (frequently the stage itself) — never add a Kahn
            // edge for them, or a stage that both reads and re-produces a
            // carry port would depend on itself and never become ready.
            if (shadow_set.count(dep)) continue;
            auto it = producer_of.find(dep);
            if (it == producer_of.end()) continue;  // declared input — no stage edge
            size_t producer_idx = it->second;
            dependents[producer_idx].push_back(i);
            indegree[i] += 1;
        }
    }

    // ── Stable Kahn sort — declaration index tie-break ─────────────────────
    // `ready` kept sorted by declaration_index via a std::set of indices
    // ordered by that field.
    auto cmp = [&unsorted](size_t a, size_t b) {
        return unsorted[a].declaration_index < unsorted[b].declaration_index;
    };
    std::set<size_t, decltype(cmp)> ready(cmp);

    for (size_t i = 0; i < unsorted.size(); ++i) {
        if (indegree[i] == 0) ready.insert(i);
    }

    std::vector<GraphStage> ordered;
    ordered.reserve(unsorted.size());
    std::vector<bool> emitted(unsorted.size(), false);

    while (!ready.empty()) {
        size_t idx = *ready.begin();
        ready.erase(ready.begin());
        emitted[idx] = true;
        ordered.push_back(std::move(unsorted[idx]));

        for (size_t dep_idx : dependents[idx]) {
            if (--indegree[dep_idx] == 0) {
                ready.insert(dep_idx);
            }
        }
    }

    if (ordered.size() != unsorted.size()) {
        std::ostringstream oss;
        oss << "cycle detected among stages:";
        for (size_t i = 0; i < unsorted.size(); ++i) {
            if (!emitted[i]) oss << " '" << stages[i].id << "'";
        }
        throw PipelineSpecError(oss.str());
    }

    graph.stages = std::move(ordered);
    for (size_t i = 0; i < graph.stages.size(); ++i) {
        for (const auto& out_edge : graph.stages[i].spec->outputs) {
            graph.producer_of[out_edge] = i;
        }
    }

    return graph;
}

PipelineGraph PipelineGraphBuilder::build(const PipelineSpec& spec) {
    if (spec.name.empty()) {
        throw PipelineSpecError("pipeline spec: 'name' must be non-empty");
    }
    PipelineGraph root = buildScope(spec.stages, spec.inputs);

    for (const auto& out_edge : spec.outputs) {
        bool is_declared_input =
            std::find(spec.inputs.begin(), spec.inputs.end(), out_edge) != spec.inputs.end();
        if (!is_declared_input && root.producer_of.find(out_edge) == root.producer_of.end()) {
            throw PipelineSpecError(
                "pipeline '" + spec.name + "': output edge '" + out_edge +
                "' is not produced by any top-level stage");
        }
    }

    return root;
}

} // namespace qai_forge::pipelines::internal
