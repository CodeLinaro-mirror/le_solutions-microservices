// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/worker/InferenceWorkerManager.h"
#include "qai_forge/dto/EmbeddingDTOs.h"
#include "qai_forge/backend/PredictiveSharedMemory.h"

// Embedding-specific transport over the dedicated llamacpp-embedding-worker.
// Each instance owns a separate process initialized permanently in embedding
// mode. Instruction formatting, normalization and MRL remain in orchestration.
// Lifecycle/request calls are serialized by the owning embedding backend.
class LlamaCppEmbeddingWorkerManager final : public InferenceWorkerManager {
public:
    LlamaCppEmbeddingWorkerManager();
    ~LlamaCppEmbeddingWorkerManager() override;

    void ensureEmbeddingWorkerRunning(
        const std::string& model_id,
        const std::string& model_path,
        int context_size,
        const std::string& pooling_type,
        int threads,
        const std::string& mmproj_path = "",
        const json& init_options = json::object());

    // Sends prepared text and returns native vectors without postprocessing.
    qai_forge::EmbeddingResponse embed(
        const qai_forge::EmbeddingRequest& request);

private:
    // Inherited by the dedicated subprocess; output occupies the second half.
    // The owning backend serializes requests until their output has been copied.
    PredictiveSharedMemory shared_memory_{32u * 1024u * 1024u};
    int native_dimensions_ = 0;
    json executeEmbeddingRequest(const json& command, int timeout_seconds = 600);
    bool dispatchCustomEvent(const json& message) override;
    void failCustomPending(const std::string& reason) override;
    std::atomic<uint64_t> next_event_id_{0};
    std::mutex pending_embedding_mutex_;
    std::unordered_map<std::string, std::shared_ptr<std::promise<json>>>
        pending_embedding_;
};
