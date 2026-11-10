// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#ifdef QAISERVE_ENABLE_PIPELINES

// ─────────────────────────────────────────────────────────────────────────────
// QaiServePipelineManager — QAIServe-local lazy singleton wrapping
// qai_forge::pipelines::PipelineRegistry.
//
// PipelineRegistry itself is deliberately NOT a singleton (so tests can
// construct independent registries with fake PipelineServices) — this class
// is QAIServe's own glue that wires one real PipelineRegistry to the real
// qai_forge::QaiForge instance and a real PostprocessTransformResolver,
// exactly analogous to how ModelConfigManager/PostprocessRegistry are
// process-wide singletons for QAIServe's own convenience, without forcing
// that design onto the reusable extension package itself.
//
// Meyer's singleton — lazily constructed on first use, destroyed at
// process exit. Thread-safe initialization is guaranteed by C++11's static
// local variable semantics.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineRegistry.h"

class QaiServePipelineManager {
public:
    static qai_forge::pipelines::PipelineRegistry& getInstance();

    QaiServePipelineManager() = delete;
    QaiServePipelineManager(const QaiServePipelineManager&) = delete;
    QaiServePipelineManager& operator=(const QaiServePipelineManager&) = delete;
};

#endif // QAISERVE_ENABLE_PIPELINES
