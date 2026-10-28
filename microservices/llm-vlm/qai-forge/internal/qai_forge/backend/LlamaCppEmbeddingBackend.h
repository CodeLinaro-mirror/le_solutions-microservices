// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/IEmbeddingBackend.h"
#include "qai_forge/backend/IPlacementAwareEmbeddingBackend.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <mutex>
#include <string>

class LlamaCppEmbeddingWorkerManager;

// Runtime-specific transport only. Text preparation and vector finalization
// are owned by EmbeddingOrchestrator.
class LlamaCppEmbeddingBackend : public qai_forge::IEmbeddingBackend,
                                 public IPlacementAwareEmbeddingBackend {
public:
    LlamaCppEmbeddingBackend();
    ~LlamaCppEmbeddingBackend() override;

    LlamaCppEmbeddingBackend(const LlamaCppEmbeddingBackend&) = delete;
    LlamaCppEmbeddingBackend& operator=(const LlamaCppEmbeddingBackend&) = delete;

    std::string name() const override;
    void loadModel(const std::string& model_id) override;
    void loadModel(
        const qai_forge::execution::RuntimeLaunchRequest& request) override;
    qai_forge::EmbeddingResponse embed(
        const qai_forge::EmbeddingRequest& request) override;
    bool isHealthy() const override;
    void terminateWorker(bool force = false) override;

private:
    void loadModelWithOptions(
        const std::string& model_id,
        const nlohmann::ordered_json& init_options);

    mutable std::mutex mutex_;
    std::unique_ptr<LlamaCppEmbeddingWorkerManager> worker_;
    std::string model_id_;
};
