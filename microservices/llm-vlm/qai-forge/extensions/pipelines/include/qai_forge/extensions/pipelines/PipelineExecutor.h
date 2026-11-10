// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineExecutor — public entry point for compiling + running one
// PipelineSpec.
//
// Composes PipelineGraphBuilder (internal/, dependency extraction and
// topological sort) and PipelineGraphExecutor (internal/, sequential walk
// of the compiled graph) behind a small public surface.
//
// PipelineServices is the sole integration point with the rest of
// qai-forge: the executor calls only qai_forge::QaiForge::infer()/
// generate() (never scheduler/residency/placement internals) and only
// TransformResolver (never qai_forge::extensions::postprocess::
// PostprocessRegistry::getInstance() directly) — this keeps the pipeline
// package unit-testable with fakes and keeps core/extensions/postprocess
// free of any pipeline-shaped dependency back onto this package.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"
#include "qai_forge/extensions/pipelines/PipelineTransformResolver.h"
#include "qai_forge/QaiForge.h"

namespace qai_forge::pipelines {

// Dependency-injection bundle handed to PipelineExecutor at construction.
// Both references must outlive the PipelineExecutor instance.
struct PipelineServices {
    qai_forge::QaiForge& inference;
    TransformResolver& transforms;
};

class PipelineExecutor {
public:
    explicit PipelineExecutor(PipelineServices services);

    // Compiles `spec` (throws PipelineSpecError on any validation failure —
    // unknown edge, cycle, duplicate producer, invalid map/repeat wiring,
    // etc) and then executes the compiled graph against `inputs`.
    //
    // Compilation is NOT cached across calls — a caller that will run the
    // same spec repeatedly (e.g. PipelineRegistry) should compile once via
    // PipelineGraphBuilder and reuse the compiled PipelineGraph instead of
    // calling this convenience overload in a hot loop.
    PipelineResponse run(const PipelineSpec& spec,
                         const PipelineInputs& inputs,
                         const PipelineRunOptions& options = {});

private:
    PipelineServices services_;
};

} // namespace qai_forge::pipelines
