// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "llama-embedding-engine.hpp"

#include <llama.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace qai_forge {
namespace {

constexpr std::size_t kMaxSequences = 64;

enum llama_pooling_type poolingType(
    const std::string& value) {
    if (value == "cls") {
        return LLAMA_POOLING_TYPE_CLS;
    }
    if (value == "last") {
        return LLAMA_POOLING_TYPE_LAST;
    }
    if (value == "model") {
        return LLAMA_POOLING_TYPE_UNSPECIFIED;
    }
    if (value == "mean") {
        return LLAMA_POOLING_TYPE_MEAN;
    }
    throw std::invalid_argument(
        "Unsupported llama.cpp embedding pooling type: " +
        value);
}

class LlamaBatch final {
public:
    LlamaBatch(
        int32_t token_capacity,
        int32_t sequence_capacity)
        : value(llama_batch_init(
              token_capacity, 0, sequence_capacity)) {}

    ~LlamaBatch() {
        llama_batch_free(value);
    }

    LlamaBatch(const LlamaBatch&) = delete;
    LlamaBatch& operator=(const LlamaBatch&) = delete;

    llama_batch value;
};

}  // namespace

LlamaEmbeddingEngine::LlamaEmbeddingEngine() {
    llama_backend_init();
}

LlamaEmbeddingEngine::~LlamaEmbeddingEngine() {
    unload();
    llama_backend_free();
}

void LlamaEmbeddingEngine::initialize(
    const EmbeddingEngineConfig& config) {
    unload();

    if (config.model_id.empty() ||
        config.model_path.empty()) {
        throw std::invalid_argument(
            "Embedding engine requires model_id and model_path");
    }
    if (config.context_size <= 0) {
        throw std::invalid_argument(
            "Embedding context size must be positive");
    }
    if (config.threads <= 0) {
        throw std::invalid_argument(
            "Embedding thread count must be positive");
    }

    llama_model_params model_params =
        llama_model_default_params();
    model_ = llama_model_load_from_file(
        config.model_path.c_str(), model_params);
    if (!model_) {
        throw std::runtime_error(
            "Failed to load embedding GGUF: " +
            config.model_path);
    }

    try {
        const bool encoder =
            llama_model_has_encoder(model_);
        const bool decoder =
            llama_model_has_decoder(model_);
        if (encoder == decoder) {
            throw std::runtime_error(
                encoder
                    ? "Encoder-decoder embedding models are unsupported"
                    : "GGUF has neither encoder nor decoder");
        }

        native_dimension_ =
            llama_model_n_embd_out(model_);
        if (native_dimension_ <= 0 ||
            llama_model_get_vocab(model_) == nullptr) {
            throw std::runtime_error(
                "GGUF has invalid embedding metadata");
        }

        llama_context_params params =
            llama_context_default_params();
        params.embeddings = true;
        params.pooling_type =
            poolingType(config.pooling_type);
        params.n_ctx =
            static_cast<uint32_t>(config.context_size);
        params.n_batch =
            static_cast<uint32_t>(config.context_size);
        params.n_ubatch =
            static_cast<uint32_t>(config.context_size);
        params.n_seq_max =
            static_cast<uint32_t>(kMaxSequences);
        params.n_threads = config.threads;
        params.n_threads_batch = config.threads;

        context_ = llama_init_from_model(model_, params);
        if (!context_) {
            throw std::runtime_error(
                "Failed to create llama embedding context");
        }
        if (llama_pooling_type(context_) ==
            LLAMA_POOLING_TYPE_NONE) {
            throw std::runtime_error(
                "Embedding model requires sequence pooling");
        }

        model_id_ = config.model_id;
        setNormalizeEmbeddings(config.normalize);
    } catch (...) {
        unload();
        throw;
    }
}

void LlamaEmbeddingEngine::unload() noexcept {
    if (context_) {
        llama_free(context_);
    }
    if (model_) {
        llama_model_free(model_);
    }
    context_ = nullptr;
    model_ = nullptr;
    model_id_.clear();
    native_dimension_ = 0;
}

bool LlamaEmbeddingEngine::isInitialized() const noexcept {
    return model_ != nullptr && context_ != nullptr;
}

const std::string&
LlamaEmbeddingEngine::modelId() const noexcept {
    return model_id_;
}

int LlamaEmbeddingEngine::nativeDimension() const noexcept {
    return native_dimension_;
}

std::size_t
LlamaEmbeddingEngine::maxBatchSize() const noexcept {
    return kMaxSequences;
}

EmbeddingEngineResult LlamaEmbeddingEngine::embedNative(
    const std::vector<EmbeddingEngineInput>& inputs) {
    const llama_vocab* vocab =
        llama_model_get_vocab(model_);
    if (!vocab) {
        throw std::runtime_error(
            "llama.cpp model has no vocabulary");
    }

    std::vector<std::vector<int>> sequences;
    sequences.reserve(inputs.size());
    std::size_t total_tokens = 0;
    for (const auto& input : inputs) {
        auto tokens = tokenize(
            vocab, combineText(input));
        total_tokens += tokens.size();
        sequences.push_back(std::move(tokens));
    }

    if (total_tokens == 0 ||
        total_tokens >
            static_cast<std::size_t>(
                llama_n_batch(context_))) {
        throw std::invalid_argument(
            "Embedding batch exceeds context capacity");
    }

    llama_memory_clear(
        llama_get_memory(context_), true);
    LlamaBatch batch(
        static_cast<int32_t>(total_tokens),
        static_cast<int32_t>(sequences.size()));
    batch.value.n_tokens = 0;

    for (std::size_t sequence = 0;
         sequence < sequences.size(); ++sequence) {
        const auto& tokens = sequences[sequence];
        for (std::size_t position = 0;
             position < tokens.size(); ++position) {
            const int index = batch.value.n_tokens++;
            batch.value.token[index] = tokens[position];
            batch.value.pos[index] =
                static_cast<llama_pos>(position);
            batch.value.n_seq_id[index] = 1;
            batch.value.seq_id[index][0] =
                static_cast<llama_seq_id>(sequence);
            batch.value.logits[index] = true;
        }
    }

    const int status =
        llama_model_has_encoder(model_)
            ? llama_encode(context_, batch.value)
            : llama_decode(context_, batch.value);
    if (status != 0) {
        throw std::runtime_error(
            "llama evaluation failed with status " +
            std::to_string(status));
    }

    EmbeddingEngineResult result;
    result.prompt_tokens =
        static_cast<int>(total_tokens);
    result.embeddings.reserve(sequences.size());
    for (std::size_t sequence = 0;
         sequence < sequences.size(); ++sequence) {
        const float* source =
            llama_get_embeddings_seq(
                context_,
                static_cast<llama_seq_id>(sequence));
        if (!source) {
            throw std::runtime_error(
                "llama_get_embeddings_seq returned null");
        }
        result.embeddings.emplace_back(
            source, source + native_dimension_);
    }
    return result;
}

std::vector<int> LlamaEmbeddingEngine::tokenize(
    const llama_vocab* vocab,
    const std::string& text) {
    int32_t count = llama_tokenize(
        vocab,
        text.data(),
        static_cast<int32_t>(text.size()),
        nullptr,
        0,
        true,
        true);
    if (count >= 0) {
        throw std::runtime_error(
            "llama_tokenize size query unexpectedly succeeded");
    }

    std::vector<int> tokens(
        static_cast<std::size_t>(-count));
    count = llama_tokenize(
        vocab,
        text.data(),
        static_cast<int32_t>(text.size()),
        tokens.data(),
        static_cast<int32_t>(tokens.size()),
        true,
        true);
    if (count < 0) {
        throw std::runtime_error(
            "llama_tokenize failed");
    }
    tokens.resize(static_cast<std::size_t>(count));
    return tokens;
}

std::string LlamaEmbeddingEngine::combineText(
    const EmbeddingEngineInput& input) {
    if (input.text_parts.empty()) {
        throw std::invalid_argument(
            "Each embedding input requires text content");
    }

    std::string text;
    for (const auto& part : input.text_parts) {
        if (part.empty()) {
            throw std::invalid_argument(
                "Embedding text must not be empty");
        }
        if (!text.empty()) {
            text.push_back('\n');
        }
        text += part;
    }
    if (text.empty()) {
        throw std::invalid_argument(
            "Embedding text must not be empty");
    }
    return text;
}

}  // namespace qai_forge
