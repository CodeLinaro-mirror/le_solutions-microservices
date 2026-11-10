// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineGraphExecutor — sequential walk of an already-compiled
// PipelineGraph.
//
// No dependency resolution happens here — PipelineGraphBuilder has already
// produced a topologically-sorted stage list, so this class just walks it:
//
//   for (const GraphStage& stage : graph.stages) {
//       executeStage(stage, scope);
//   }
//
// Stage-kind execution semantics:
//   model     : predictive  -> PipelineServices::inference.infer()
//               generative -> PipelineServices::inference.generate()
//               (stateless — no GenerateOptions::conversation is set unless
//               a future explicit pipeline session contract is designed)
//   transform : PipelineServices::transforms.runTransform()/runPostprocess(),
//               selected by which the next consumer expects (tensor vs JSON)
//   map       : iterate a JSON array edge, run the nested body once per
//               item in a fresh child scope, collect `collect` per iteration
//   repeat    : run the nested body `count` times, re-seeding carry ports
//               from the previous iteration's body outputs
//
// Ownership: any ABI-borrowed transform output is copied into an owned
// PipelineValue before being stored on an edge — see
// PipelineTransformResolver.h's runTransform() contract, which this
// executor relies on rather than re-implementing the copy itself.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"
#include "qai_forge/extensions/pipelines/PipelineExecutor.h"
#include "qai_forge/extensions/pipelines/PipelineGraph.h"
#include "qai_forge/extensions/pipelines/PipelineValue.h"

#include <map>
#include <string>
#include <vector>

namespace qai_forge::pipelines::internal {

// One scope's live edge values during execution — root scope, or one
// map-iteration/repeat-iteration child scope.
using PipelineScope = std::map<std::string, PipelineValue>;

class PipelineGraphExecutor {
public:
    explicit PipelineGraphExecutor(PipelineServices services);

    // Executes `graph` with `scope` already seeded with every edge in
    // graph.declared_inputs. On return, `scope` additionally contains every
    // stage output edge produced during this run. `trace`, if non-null,
    // receives one StageTrace per executed top-level stage (nested-body
    // stages are traced into the owning map/repeat stage's own trace entry
    // rather than flattened into the parent list).
    void execute(const PipelineGraph& graph,
                 PipelineScope& scope,
                 std::vector<StageTrace>* trace,
                 const PipelineRunOptions& options);

private:
    void executeStage(const GraphStage& stage,
                      PipelineScope& scope,
                      std::vector<StageTrace>* trace,
                      const PipelineRunOptions& options);

    void executeModelStage(const GraphStage& stage, PipelineScope& scope);
    void executeTransformStage(const GraphStage& stage, PipelineScope& scope);
    void executeMapStage(const GraphStage& stage,
                         PipelineScope& scope,
                         std::vector<StageTrace>* trace,
                         const PipelineRunOptions& options);
    void executeRepeatStage(const GraphStage& stage,
                            PipelineScope& scope,
                            std::vector<StageTrace>* trace,
                            const PipelineRunOptions& options);
    void executeConstStage(const GraphStage& stage, PipelineScope& scope);

    PipelineServices services_;
};

} // namespace qai_forge::pipelines::internal
