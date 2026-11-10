// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineGraphBuilder — dependency extraction and stable topological sort.
//
//   Scope environment      — declared inputs, visible edges, producer
//                             map, declaration index, tracked per scope.
//   Dependency extraction  — per-stage-kind dependency rules.
//   Producer map           — duplicate/undeclared/self-dependency
//                             rejection.
//   Dependency graph        — indegree/dependents from producer edges
//                             only (declared inputs add no stage edge).
//   Stable Kahn sort        — declaration-index tie-break, cycle
//                             detection.
//   Nested graph validation — map/repeat body visibility + carry/collect
//                             wiring checks.
//
// This class has NO side effects beyond throwing PipelineSpecError — it does
// not touch qai_forge::QaiForge, does not load plugins, and performs no
// I/O. It is pure graph compilation over an in-memory PipelineSpec tree.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"
#include "qai_forge/extensions/pipelines/PipelineGraph.h"

#include <set>
#include <string>
#include <vector>

namespace qai_forge::pipelines::internal {

class PipelineGraphBuilder {
public:
    // Compiles the full pipeline (root scope + all nested map/repeat
    // bodies, recursively). Throws PipelineSpecError on any structural or
    // semantic violation.
    static PipelineGraph build(const PipelineSpec& spec);

private:
    // Compiles one scope's stage list into a topologically-sorted
    // PipelineGraph. `declared_inputs` are the edge names this scope
    // receives from its parent (root inputs, or map/repeat alias +
    // item_binding/carry names) and are therefore valid dependency targets
    // with no in-scope producer.
    //
    // `shadowable_inputs` (only ever non-empty for a repeat body — see
    // repeatBodyDeclaredInputs's carry_names) names declared inputs that a
    // body stage is ALLOWED to also produce as an output edge of the same
    // name — required for repeat carry ports, where a stage both reads the
    // carried-in value (declared input, resolved externally before the body
    // runs) and re-produces the carried-out value (stage output) under the
    // identical edge name. For any such edge, the declared input always
    // wins at dependency-resolution time: reads and indegree treat it as
    // externally satisfied, never as depending on (or cycling through) the
    // stage that also happens to produce it.
    static PipelineGraph buildScope(
        const std::vector<PipelineStageSpec>& stages,
        const std::vector<std::string>& declared_inputs,
        const std::vector<std::string>& shadowable_inputs = {});

    // Returns every edge name a single stage consumes, per the per-kind
    // rule. Does not validate the edges exist — buildScope() does that
    // once it has the full producer map.
    static std::vector<std::string> extractDependencies(const PipelineStageSpec& stage);

    // Nested-body visibility: computes the body's declared_inputs list
    // for a map stage (parent-visible declared_inputs ∪ producer edges +
    // map input alias names + item_binding) or a repeat stage (+ repeat
    // input alias names + carry_names). `parent_visible` is the union of
    // this scope's declared_inputs and every edge name produced by a stage
    // in this scope (available to a nested body regardless of Kahn order,
    // since the nested body is compiled as part of validating its owning
    // stage, not executed before the owning stage is reached).
    static std::vector<std::string> mapBodyDeclaredInputs(
        const MapStageSpec& map_spec,
        const std::vector<std::string>& parent_visible);

    static std::vector<std::string> repeatBodyDeclaredInputs(
        const RepeatStageSpec& repeat_spec,
        const std::vector<std::string>& parent_visible);

    // Checks specific to a map stage: `collect` must be among the
    // compiled nested body's stage outputs.
    static void validateMapWiring(const MapStageSpec& map_spec,
                                   const PipelineGraph& nested_body,
                                   const std::string& stage_id);

    // Checks specific to a repeat stage: every carry_names entry must be
    // seeded by repeat_spec.inputs AND produced by the compiled nested
    // body's stage outputs; the owning stage's declared `outputs` count
    // must equal carry_names.size().
    static void validateRepeatWiring(const RepeatStageSpec& repeat_spec,
                                      const PipelineGraph& nested_body,
                                      const PipelineStageSpec& owning_stage);
};

} // namespace qai_forge::pipelines::internal
