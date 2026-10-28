// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/IEmbeddingBackend.h"
#include "qai_forge/execution/ExecutionPlan.h"

#include <memory>
#include <string>

class EmbeddingBackendAdapter {
public:
    explicit EmbeddingBackendAdapter(
        std::unique_ptr<qai_forge::IEmbeddingBackend> impl);

    std::string name() const;
    void loadModel(const std::string& model_id);
    void loadModel(
        const qai_forge::execution::RuntimeLaunchRequest& request);
    qai_forge::EmbeddingResponse embed(
        const qai_forge::EmbeddingRequest& request);
    bool isHealthy() const;
    void unloadModel(bool force = false);
    void terminateWorker(bool force = false);

    qai_forge::IEmbeddingBackend& publicBackend() {
        return *impl_;
    }

private:
    std::unique_ptr<qai_forge::IEmbeddingBackend> impl_;
};
