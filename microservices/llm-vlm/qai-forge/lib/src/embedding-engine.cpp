// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "embedding-engine.hpp"

#include <cmath>
#include <stdexcept>

namespace qai_forge {

EmbeddingEngineResult EmbeddingEngine::embed(
    const EmbeddingEngineRequest& request) {
    if (!isInitialized()) {
        throw std::runtime_error("Embedding engine is not initialized");
    }
    if (request.model_id != modelId()) {
        throw std::invalid_argument("Embedding request model does not match loaded model");
    }
    if (request.inputs.empty() || request.inputs.size() > maxBatchSize()) {
        throw std::invalid_argument("Embedding input count is outside the supported range");
    }
    if (request.dimensions != 0 && request.dimensions != nativeDimension()) {
        throw std::invalid_argument("Workers return native embedding dimensions only");
    }
    auto result = embedNative(request.inputs);
    if (result.embeddings.size() != request.inputs.size()) {
        throw std::runtime_error("Embedding backend returned an unexpected result count");
    }
    for (const auto& values : result.embeddings) {
        if (values.empty() ||
            values.size() != static_cast<std::size_t>(nativeDimension())) {
            throw std::runtime_error("Embedding backend returned invalid dimensions");
        }
        for (float value : values) {
            if (!std::isfinite(value)) {
                throw std::runtime_error("Embedding backend returned non-finite values");
            }
        }
    }
    return result;
}

bool EmbeddingEngine::normalizeEmbeddings() const noexcept {
    return normalize_embeddings_;
}

void EmbeddingEngine::setNormalizeEmbeddings(bool enabled) noexcept {
    // Kept for source compatibility; finalization belongs to orchestration.
    normalize_embeddings_ = enabled;
}

} // namespace qai_forge
