// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/dto/EmbeddingDTOs.h"

#include <string>

namespace qai_forge {

/**
 * Public ABI implemented by embedding runtime plugins.
 *
 * Embedding backends are stateless from the caller's perspective: each call
 * performs one blocking forward pass for a batch. Model lifecycle remains
 * explicit so scheduler pools can load, retain, and evict warm instances.
 */
class IEmbeddingBackend {
public:
    virtual ~IEmbeddingBackend() = default;

    virtual std::string name() const = 0;
    virtual void loadModel(const std::string& model_id) = 0;

    virtual void unloadModel(bool force = false) {
        terminateWorker(force);
    }

    virtual EmbeddingResponse embed(const EmbeddingRequest& request) = 0;
    virtual bool isHealthy() const = 0;
    virtual void terminateWorker(bool force = false) = 0;
};

}  // namespace qai_forge
