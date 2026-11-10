// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/dto/TensorDTOs.h"
#include "qai_forge/utils/RequestTrace.h"

#include <functional>
#include <memory>
#include <cstddef>
#include <string>
#include <vector>

namespace scheduler {

struct PredictiveCallbacks {
    // Receives the response by rvalue so the consumer can take ownership
    // without copying the output tensors.
    std::function<void(TensorInferenceResponse&&)> on_complete;
    std::function<void(const GenAIException&)> on_error;
};

struct PredictiveJobContext {
    std::string job_id;
    std::string model_id;
    TensorInferenceRequest request;
};

struct PredictiveJob {
    std::string job_id;
    std::string model_id;
    TensorInferenceRequest prepared;
    PredictiveCallbacks callbacks;
    // Sourced from TensorInferenceRequest::priority at job creation.
    qai_forge::RuntimePriority runtime_priority = qai_forge::RuntimePriority::NORMAL;
    // Per-request stage timestamps for the tracing subsystem (see
    // utils::RequestTrace); populated across pool/runtime hops.
    qai_forge::utils::RequestTrace trace;

    PredictiveJob() = default;
    ~PredictiveJob() = default;

    PredictiveJob(const PredictiveJob&) = delete;
    PredictiveJob& operator=(const PredictiveJob&) = delete;
    PredictiveJob(PredictiveJob&&) = delete;
    PredictiveJob& operator=(PredictiveJob&&) = delete;
};

using PredictiveJobPtr = std::shared_ptr<PredictiveJob>;

struct PredictiveBatchEntry {
    PredictiveJobPtr job;
    size_t batch_offset = 0;
    size_t batch_count = 0;
};

struct PredictiveBatch {
    std::string model_id;
    size_t capacity = 1;
    std::vector<PredictiveBatchEntry> entries;
};

} // namespace scheduler
