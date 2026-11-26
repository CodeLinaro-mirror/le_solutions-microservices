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

    /** Memory held after initialize() per llama.cpp's accounting, plus the
     *  mmproj file size. valid is false if uninitialized or libllama-common
     *  is missing. */
    struct MemoryUsage {
        std::size_t model_bytes = 0;
        std::size_t context_bytes = 0;
        std::size_t compute_bytes = 0;
        std::size_t mmproj_bytes = 0;
        bool valid = false;

        std::size_t totalBytes() const noexcept {
            return model_bytes + context_bytes + compute_bytes + mmproj_bytes;
        }
    };
    MemoryUsage memoryUsage() const noexcept;

    /**
     * Checks each NPU session's weights + context + compute against limit_mb
     * (0 = off); host-buffer weights count against the first session when
     * host_buffer_mapped. Returns "" if all fit, else a message naming the
     * first session that does not.
     */
    std::string sessionBudgetError(long limit_mb, bool host_buffer_mapped) const;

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
    std::size_t mmproj_bytes_ = 0;
};

}  // namespace qai_forge
