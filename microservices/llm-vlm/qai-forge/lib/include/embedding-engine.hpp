// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace qai_forge {

/**
 * Backend-neutral configuration for an embedding engine.
 *
 * Backend implementations may ignore fields they do not support, but must
 * reject invalid or unsupported values rather than silently changing them.
 */
struct EmbeddingEngineConfig {
    std::string model_id;
    std::string model_path;
    int context_size = 4096;
    int threads = 1;
    std::string pooling_type = "mean";
    bool normalize = true;
    // Optional matching vision projector. Empty preserves text-only inference.
    std::string mmproj_path;
    // LlamaEmbeddingEngine always requires Hexagon/HTP for main and vision
    // graphs. Unsupported operations may still execute on CPU.
};

/** One logical text input. Multiple parts are joined in their given order. */
struct EmbeddingEngineInput {
    std::vector<std::string> text_parts;
    // Encoded image bytes, not a caption. Initially one image per input.
    // image_before_text preserves the ordering of the logical content parts.
    std::vector<unsigned char> image;
    bool image_before_text = false;
};

/** Backend-neutral batched embedding request. */
struct EmbeddingEngineRequest {
    std::string model_id;
    std::vector<EmbeddingEngineInput> inputs;
    int dimensions = 0;  // 0 requests the model's native dimension.
};

/** Backend-neutral result returned by an embedding engine. */
struct EmbeddingEngineResult {
    std::vector<std::vector<float>> embeddings;
    int prompt_tokens = 0;
};

/**
 * Runtime-independent embedding inference interface.
 *
 * Implementations own their backend resources and provide raw native vectors
 * through embedNative(). This base class validates native requests/results.
 * L2 normalization and dimension reduction belong to EmbeddingOrchestrator.
 */
class EmbeddingEngine {
public:
    virtual ~EmbeddingEngine() = default;

    EmbeddingEngine(const EmbeddingEngine&) = delete;
    EmbeddingEngine& operator=(const EmbeddingEngine&) = delete;
    EmbeddingEngine(EmbeddingEngine&&) = delete;
    EmbeddingEngine& operator=(EmbeddingEngine&&) = delete;

    virtual void initialize(const EmbeddingEngineConfig& config) = 0;
    virtual void unload() noexcept = 0;
    virtual bool isInitialized() const noexcept = 0;
    virtual const std::string& modelId() const noexcept = 0;
    virtual int nativeDimension() const noexcept = 0;

    EmbeddingEngineResult embed(const EmbeddingEngineRequest& request);

protected:
    EmbeddingEngine() = default;

    virtual std::size_t maxBatchSize() const noexcept = 0;
    virtual EmbeddingEngineResult embedNative(
        const std::vector<EmbeddingEngineInput>& inputs) = 0;

    bool normalizeEmbeddings() const noexcept;
    void setNormalizeEmbeddings(bool enabled) noexcept;

private:
    bool normalize_embeddings_ = true;
};

}  // namespace qai_forge
