// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineDTOs — public data-transfer objects describing a pipeline
// specification, its runtime inputs, and its runtime outputs.
//
// No graph-compilation or execution logic lives here — see
// internal/qai_forge/extensions/pipelines/ (PipelineGraph.h,
// PipelineGraphBuilder.h, PipelineGraphExecutor.h) for that.
//
// Stage edge-wiring model:
//   Every stage declares `inputs` as a map of
//       local_alias_name -> producer_edge_name
//   `local_alias_name` is how the stage (or, for map/repeat, the stage's
//   nested body) refers to the value; `producer_edge_name` is the edge name
//   as visible in the *current* scope (a root pipeline input, or another
//   stage's output edge produced earlier in the same scope).
//
//   Every stage declares `outputs` as a list of edge names it produces,
//   visible to later stages in the same scope (and, for the pipeline's own
//   top-level stages, optionally exposed as a pipeline output).
//
// Dependency-extraction rule per stage kind:
//   model/transform : dependencies = values(stage.inputs)
//   map             : dependencies = values(stage.inputs) + stage.over
//   repeat          : dependencies = values(stage.inputs)
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/dto/TensorDTOs.h"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace qai_forge::pipelines {

// ─────────────────────────────────────────────────────────────────────────────
// PipelineSpecError — thrown by the JSON parser and the graph builder for any
// structurally or semantically invalid pipeline specification (unknown edge,
// cycle, duplicate producer, invalid map/repeat wiring, etc).
// ─────────────────────────────────────────────────────────────────────────────
class PipelineSpecError : public std::runtime_error {
public:
    explicit PipelineSpecError(const std::string& message)
        : std::runtime_error(message) {}
};

// ─────────────────────────────────────────────────────────────────────────────
// Stage kinds: model, transform, map, repeat, const.
// ─────────────────────────────────────────────────────────────────────────────
enum class StageKind {
    Model,
    Transform,
    Map,
    Repeat,
    Const,
};

inline const char* stageKindToString(StageKind kind) {
    switch (kind) {
        case StageKind::Model:     return "model";
        case StageKind::Transform: return "transform";
        case StageKind::Map:       return "map";
        case StageKind::Repeat:    return "repeat";
        case StageKind::Const:     return "const";
    }
    return "unknown";
}

// Forward declarations — PipelineStageSpec holds these only via shared_ptr,
// so the nested `body` vectors (declared after PipelineStageSpec below) can
// hold PipelineStageSpec by value without an incomplete-type cycle. Both
// libstdc++ and libc++ support std::vector<T> as a class member with T
// still incomplete at the point of declaration (only completed before any
// method of that vector is instantiated) — PipelineStageSpec is fully
// defined later in this same header, well before any .cpp file compiles
// any code that would instantiate MapStageSpec::body's/RepeatStageSpec::
// body's member functions.
struct PipelineStageSpec;
struct MapStageSpec;
struct RepeatStageSpec;

// ─────────────────────────────────────────────────────────────────────────────
// ModelStageSpec — a stage that calls qai_forge::QaiForge::infer() (for
// is_generative == false) or ::generate() (for is_generative == true).
//
// For infer(): each key of `inputs` is the InputTensor::name the backend
// expects; each value is the producer edge supplying that tensor. For
// generate(): exactly one of `prompt_edge` / `messages_edge` must be set
// (mirrors the OIP generate() contract: either a raw prompt string edge, or
// a messages JSON-array edge) — enforced by the JSON parser/graph builder,
// not by this struct itself.
// ─────────────────────────────────────────────────────────────────────────────
struct ModelStageSpec {
    std::string model;
    bool is_generative = false;

    std::map<std::string, std::string> inputs;  // tensor_name -> producer edge (infer())
    std::optional<std::string> prompt_edge;      // producer edge (generate(), raw prompt)
    std::optional<std::string> messages_edge;    // producer edge (generate(), messages array)
};

// ─────────────────────────────────────────────────────────────────────────────
// TransformStageSpec — a stage that invokes a registered transform or
// postprocess via the injected TransformResolver, rather than a core model
// call.
//
// `inputs` maps local alias -> producer edge (tensor-valued edges feed the
// underlying ITransform/IPostprocess tensor list). `params` are literal
// (non-edge) stage configuration values forwarded into the transform/
// postprocess's PostprocessConfig::extra. `param_edges` maps alias ->
// producer edge for params that must vary per-run (e.g. guidance_scale
// supplied by the caller) — resolved at execution time and stringified
// into the same params map, overriding a literal with the same key.
// ─────────────────────────────────────────────────────────────────────────────
struct TransformStageSpec {
    std::string transform;
    std::map<std::string, std::string> inputs;
    std::map<std::string, std::string> params;
    std::map<std::string, std::string> param_edges;  // alias -> producer edge (runtime-variable params)
};

// ─────────────────────────────────────────────────────────────────────────────
// MapStageSpec — iterate over a JSON array edge, run a nested body once per
// item, collect one declared body output edge into a result array.
//
// `inputs` aliases are visible inside `body` alongside `item_binding` (the
// per-iteration item value):
//   map body visible edges = parent-visible edges
//                           + map input alias names
//                           + item_binding
// ─────────────────────────────────────────────────────────────────────────────
struct MapStageSpec {
    std::string over;                              // producer edge of a JSON array
    std::string item_binding;                      // body-visible name for each item
    std::map<std::string, std::string> inputs;     // alias -> producer edge, visible in body
    std::vector<struct PipelineStageSpec> body;     // nested stages (own scope)
    std::string collect;                            // body output edge to collect per-iteration
    std::string on_error = "abort";                 // "abort" | "skip"
};

// ─────────────────────────────────────────────────────────────────────────────
// RepeatStageSpec — run a nested body a fixed number of times, carrying named
// values ("carry ports") from one iteration to the next.
//
// `inputs` seeds the initial value of each carry port (and any other
// body-visible read-only aliases). `carry_names` lists the ports that must
// be re-produced as body output edges on every iteration:
//   every carry port is produced by body outputs;
//   repeat output count equals carry count.
//
// `index_binding`, if set, exposes the 0-based iteration index to the body
// as a JSON number edge of that name — mirrors MapStageSpec::item_binding,
// letting body stages (e.g. a schedule-table lookup) branch on which
// iteration they're in.
// ─────────────────────────────────────────────────────────────────────────────
struct RepeatStageSpec {
    int count = 0;
    std::map<std::string, std::string> inputs;      // alias -> producer edge (seeds + reads)
    std::vector<std::string> carry_names;            // carry port names
    std::vector<struct PipelineStageSpec> body;       // nested stages (own scope)
    std::optional<std::string> index_binding;         // body-visible name for the iteration index
};

// ─────────────────────────────────────────────────────────────────────────────
// ConstStageSpec — a stage producing a single literal value with no
// dependencies, for data baked into the spec at construction time (e.g. a
// precomputed schedule table). Zero inputs; its one output is the literal
// value itself.
// ─────────────────────────────────────────────────────────────────────────────
struct ConstStageSpec {
    nlohmann::json json_value;      // used when the output is JSON-valued
    std::optional<OutputTensor> tensor_value;  // used when tensor-valued
};

// ─────────────────────────────────────────────────────────────────────────────
// PipelineStageSpec — one stage declaration within a scope (top-level
// pipeline, or a map/repeat body).
//
// `id` must be unique within its scope. `outputs` lists the edge name(s)
// this stage produces, visible to later stages in the same scope. Exactly
// one of `model` / `transform` / `map_spec` / `repeat_spec` is populated,
// matching `kind`.
// ─────────────────────────────────────────────────────────────────────────────
struct PipelineStageSpec {
    std::string id;
    StageKind kind = StageKind::Model;
    std::vector<std::string> outputs;

    std::optional<ModelStageSpec> model;
    std::optional<TransformStageSpec> transform;
    std::shared_ptr<MapStageSpec> map_spec;
    std::shared_ptr<RepeatStageSpec> repeat_spec;
    std::optional<ConstStageSpec> const_spec;
};

// ─────────────────────────────────────────────────────────────────────────────
// PipelineSpec — a complete, named pipeline definition.
//
// `inputs` declares the root-scope input edge names a caller must supply via
// PipelineInputs. `outputs` lists which edges (produced by top-level stages)
// are returned to the caller in PipelineResponse.
// ─────────────────────────────────────────────────────────────────────────────
struct PipelineSpec {
    std::string name;
    std::vector<std::string> inputs;
    std::vector<PipelineStageSpec> stages;
    std::vector<std::string> outputs;
};

// ─────────────────────────────────────────────────────────────────────────────
// PipelineInputs — caller-supplied root-scope edge values for one run.
//
// A given root input edge name must appear in exactly one of the two maps
// (tensor-valued or JSON-valued) — never both, never neither, unless the
// pipeline spec does not declare it as a required input.
// ─────────────────────────────────────────────────────────────────────────────
struct PipelineInputs {
    std::map<std::string, nlohmann::json> json_values;
    std::map<std::string, OutputTensor> tensor_values;
};

// ─────────────────────────────────────────────────────────────────────────────
// StageTrace / PipelineRunOptions — optional per-stage execution tracing.
// ─────────────────────────────────────────────────────────────────────────────
struct StageTrace {
    std::string stage_id;
    double latency_ms = 0.0;
    bool skipped = false;
    std::string error;  // non-empty if this stage failed (map on_error=skip)
};

struct PipelineRunOptions {
    bool trace = false;
};

struct StageMetadata {
    std::string stage_id;
    StageKind kind;
};

// ─────────────────────────────────────────────────────────────────────────────
// PipelineResponse — the result of one pipeline run: every declared pipeline
// output edge, split by value kind (tensor vs JSON), plus optional tracing.
// ─────────────────────────────────────────────────────────────────────────────
struct PipelineResponse {
    std::map<std::string, nlohmann::json> json_outputs;
    std::map<std::string, OutputTensor> tensor_outputs;
    std::vector<StageTrace> trace;
};

} // namespace qai_forge::pipelines
