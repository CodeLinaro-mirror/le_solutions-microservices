// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/IEmbeddingBackend.h"

#include <memory>
#include <mutex>
#include <string>

class LlamaCppEmbeddingWorkerManager;

// Runtime-specific transport only. Text preparation and vector finalization
// are owned by EmbeddingOrchestrator.
class LlamaCppEmbeddingBackend final : public qai_forge::IEmbeddingBackend {
public:
    LlamaCppEmbeddingBackend();
    ~LlamaCppEmbeddingBackend() override;

    LlamaCppEmbeddingBackend(const LlamaCppEmbeddingBackend&) = delete;
    LlamaCppEmbeddingBackend& operator=(const LlamaCppEmbeddingBackend&) = delete;

    std::string name() const override;
    void loadModel(const std::string& model_id) override;
    qai_forge::EmbeddingResponse embed(
        const qai_forge::EmbeddingRequest& request) override;
    bool isHealthy() const override;
    void terminateWorker(bool force = false) override;

private:
    mutable std::mutex mutex_;
    std::unique_ptr<LlamaCppEmbeddingWorkerManager> worker_;
    std::string model_id_;
};
