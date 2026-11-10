// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineGraph — compiled representation of one pipeline scope (the
// top-level pipeline, or a map/repeat stage's nested body).
//
// Produced exclusively by PipelineGraphBuilder::build()/buildScope(). A
// PipelineGraph's `stages` vector is already topologically sorted — the
// executor (PipelineGraphExecutor) walks it in order with no further
// dependency resolution at runtime.
//
// Does not own the underlying PipelineStageSpec objects — those remain
// owned by the PipelineSpec the caller supplied to the builder, which must
// outlive any PipelineGraph built from it (and, transitively, any
// PipelineExecutor::run() call using that graph).
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace qai_forge::pipelines::internal {

// One compiled stage: a pointer to its (externally-owned) spec, its
// original declaration index (used only as the Kahn-sort tie-breaker — not
// meaningful after compilation), the edge names it consumes, and — for
// map/repeat stages only — the recursively-compiled nested body graph.
struct GraphStage {
    const PipelineStageSpec* spec = nullptr;
    size_t declaration_index = 0;

    // All edge names this stage reads, as extracted by
    // PipelineGraphBuilder::extractDependencies():
    //   model/transform : values(stage.inputs)
    //   map             : values(stage.inputs) + stage.over
    //   repeat          : values(stage.inputs)
    std::vector<std::string> dependency_edges;

    // Populated only for StageKind::Map / StageKind::Repeat.
    std::shared_ptr<struct PipelineGraph> nested_body;
};

// A compiled scope. `stages` is in final topological (Kahn-stable) order.
struct PipelineGraph {
    // Edge names this scope receives from its parent (root pipeline inputs
    // for the top-level graph; map input aliases + item_binding for a map
    // body; repeat input aliases + carry_names for a repeat body).
    std::vector<std::string> declared_inputs;

    std::vector<GraphStage> stages;

    // edge name (produced by a stage in `stages`) -> index into `stages`.
    // Declared-input edges are deliberately NOT present here — input edges
    // do not add stage dependencies, so they are resolved directly against
    // the scope's incoming value map at execution time rather than through
    // this producer map.
    std::map<std::string, size_t> producer_of;
};

} // namespace qai_forge::pipelines::internal
