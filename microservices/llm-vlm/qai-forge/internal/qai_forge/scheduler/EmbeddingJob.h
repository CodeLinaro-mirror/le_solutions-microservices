// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/dto/EmbeddingDTOs.h"

#include <functional>
#include <memory>
#include <string>

namespace scheduler {

struct EmbeddingCallbacks {
    std::function<void(const qai_forge::EmbeddingResponse&)> on_complete;
    std::function<void(const GenAIException&)> on_error;
};

struct EmbeddingJobContext {
    std::string job_id;
    std::string model_id;
    qai_forge::EmbeddingRequest request;
};

struct EmbeddingJob {
    std::string job_id;
    std::string model_id;
    qai_forge::EmbeddingRequest prepared;
    EmbeddingCallbacks callbacks;

    EmbeddingJob() = default;
    ~EmbeddingJob() = default;

    EmbeddingJob(const EmbeddingJob&) = delete;
    EmbeddingJob& operator=(const EmbeddingJob&) = delete;
    EmbeddingJob(EmbeddingJob&&) = delete;
    EmbeddingJob& operator=(EmbeddingJob&&) = delete;
};

using EmbeddingJobPtr = std::shared_ptr<EmbeddingJob>;

}  // namespace scheduler
