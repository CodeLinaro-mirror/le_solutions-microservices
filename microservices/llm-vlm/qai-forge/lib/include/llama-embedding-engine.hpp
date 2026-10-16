// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "embedding-engine.hpp"

#include <cstddef>
#include <string>
#include <vector>

struct llama_context;
struct llama_model;
struct llama_vocab;
struct mtmd_context;

namespace qai_forge {

/** llama.cpp implementation of the backend-neutral embedding engine. */
class LlamaEmbeddingEngine final : public EmbeddingEngine {
public:
    LlamaEmbeddingEngine();
    ~LlamaEmbeddingEngine() override;

    void initialize(const EmbeddingEngineConfig& config) override;
    void unload() noexcept override;
    bool isInitialized() const noexcept override;
    const std::string& modelId() const noexcept override;
    int nativeDimension() const noexcept override;

protected:
    std::size_t maxBatchSize() const noexcept override;
    EmbeddingEngineResult embedNative(
        const std::vector<EmbeddingEngineInput>& inputs) override;

private:
    static std::vector<int> tokenize(
        const llama_vocab* vocab,
        const std::string& text);
    static std::string combineText(
        const EmbeddingEngineInput& input);

    EmbeddingEngineResult embedText(
        const std::vector<EmbeddingEngineInput>& inputs);
    EmbeddingEngineResult embedWithProjector(
        const std::vector<EmbeddingEngineInput>& inputs);

    mtmd_context* vision_ = nullptr;
    llama_model* model_ = nullptr;
    llama_context* context_ = nullptr;
    std::string model_id_;
    int native_dimension_ = 0;
};

}  // namespace qai_forge
