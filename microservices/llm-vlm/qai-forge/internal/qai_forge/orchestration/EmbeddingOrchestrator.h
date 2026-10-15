// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/IEmbeddingBackend.h"
#include "qai_forge/scheduler/EmbeddingJob.h"

class EmbeddingOrchestrator {
public:
    scheduler::EmbeddingJobPtr createJob(
        scheduler::EmbeddingJobContext context,
        scheduler::EmbeddingCallbacks callbacks) const;

    qai_forge::EmbeddingResponse execute(
        scheduler::EmbeddingJob& job,
        qai_forge::IEmbeddingBackend& backend) const;
};
