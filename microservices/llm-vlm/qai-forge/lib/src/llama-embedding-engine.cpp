// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "llama-embedding-engine.hpp"

#include <llama.h>
#include <ggml-backend.h>
#ifdef QAI_FORGE_LLAMACPP_COMMON
// common_memory_breakdown_rows()
#include "common/fit.h"
#endif
#include <filesystem>
#include <iostream>
#ifdef QAI_FORGE_EMBEDDING_MTMD
#include <mtmd.h>
// Give stb_image functions internal linkage to avoid symbol collisions with
// other stb_image implementations linked into the worker.
#define STB_IMAGE_STATIC
// Compile stb_image's implementation in this translation unit.
#define STB_IMAGE_IMPLEMENTATION
// Include the JPEG decoder; together with STBI_ONLY_PNG, exclude other formats.
#define STBI_ONLY_JPEG
// Include the PNG decoder, matching the embedding API's accepted image formats.
#define STBI_ONLY_PNG
#include <stb_image.h>
#include <memory>
#include <cstring>
#endif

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

#ifndef QAI_FORGE_EMBEDDING_MTMD
    if (!config.mmproj_path.empty()) {
        throw std::invalid_argument("This worker was built without multimodal embedding support");
    }
#endif

    llama_model_params model_params =
        llama_model_default_params();
    // GGML_HEXAGON_DEVICES is set from the admitted execution plan before
    // this process initializes the backend. Use the exposed HTP devices,
    // rather than independently pinning every embedding runtime to the first.
    std::vector<ggml_backend_dev_t> selected_devices;
    ggml_backend_load_all();
    for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
        auto device = ggml_backend_dev_get(i);
        auto registry = ggml_backend_dev_backend_reg(device);
        // The pinned ggml-hexagon backend registers as "HTP".
        if (registry && std::string(ggml_backend_reg_name(registry)) == "HTP") {
            selected_devices.push_back(device);
        }
    }
    if (selected_devices.empty()) {
        throw std::runtime_error(
            "Hexagon is required for embeddings but no HTP device is available");
    }
    // MTMD accepts one device; keep its projector on an admitted HTP.
    const auto hexagon_device = selected_devices.front();
    const auto device_count = selected_devices.size();
    selected_devices.push_back(nullptr);
    model_params.devices = selected_devices.data();
    model_params.n_gpu_layers = -1;
    model_params.split_mode = device_count > 1
        ? LLAMA_SPLIT_MODE_LAYER : LLAMA_SPLIT_MODE_NONE;
    model_params.main_gpu = 0;
    std::cerr << "[embedding_config] hexagon_devices=" << device_count
              << " vision_device=" << ggml_backend_dev_name(hexagon_device)
              << " requested_layers=all; unsupported operations may use CPU\n";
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
        // One shared KV pool of context_size cells. Otherwise each sequence gets
        // its own 256-cell stream: inputs over 256 tokens fail in find_slot and
        // 64 x 256 cells are allocated regardless of context_size. embedText()
        // already caps a batch at n_batch (= context_size) tokens.
        params.kv_unified = true;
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

#ifdef QAI_FORGE_EMBEDDING_MTMD
        if (!config.mmproj_path.empty()) {
            char architecture[128] = {};
            llama_model_meta_val_str(model_, "general.architecture", architecture, sizeof(architecture));

            if (std::string(architecture) != "gemma-embedding2" ||
                native_dimension_ != 768 ||
                llama_pooling_type(context_) != LLAMA_POOLING_TYPE_MEAN ||
                config.context_size > 8192) {
                throw std::invalid_argument(
                    "Joint embeddings require EmbeddingGemma 2, mean pooling and context <=8192");
            }

            auto vision_params = mtmd_context_params_default();
            vision_params.use_gpu = true;
            vision_params.device = hexagon_device;
            vision_params.n_threads = config.threads;
            vision_params.image_max_tokens = 280;
            vision_ = mtmd_init_from_file(config.mmproj_path.c_str(), model_, vision_params);

            if (!vision_ || !mtmd_support_vision(vision_) || mtmd_decode_use_mrope(vision_)) {
                throw std::runtime_error("Cannot initialize matching EmbeddingGemma 2 vision projector");
            }

            // The memory breakdown omits the projector.
            std::error_code size_ec;
            const auto mmproj_size = std::filesystem::file_size(config.mmproj_path, size_ec);
            mmproj_bytes_ = size_ec ? 0 : static_cast<std::size_t>(mmproj_size);
        }
#endif

        model_id_ = config.model_id;
        setNormalizeEmbeddings(config.normalize);
    } catch (...) {
        unload();
        throw;
    }
}

void LlamaEmbeddingEngine::unload() noexcept {
#ifdef QAI_FORGE_EMBEDDING_MTMD
    if (vision_) mtmd_free(vision_);
#endif

    vision_ = nullptr;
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
    mmproj_bytes_ = 0;
}

LlamaEmbeddingEngine::MemoryUsage LlamaEmbeddingEngine::memoryUsage() const noexcept {
    MemoryUsage usage;
#ifdef QAI_FORGE_LLAMACPP_COMMON
    if (!context_) {
        return usage;
    }
    try {
        for (const auto& row : common_memory_breakdown_rows(context_)) {
            usage.model_bytes   += row.model;
            usage.context_bytes += row.context;
            usage.compute_bytes += row.compute;
        }
        usage.mmproj_bytes = mmproj_bytes_;
        usage.valid = true;
    } catch (...) {
        usage = MemoryUsage{};
    }
#endif
    return usage;
}

std::string LlamaEmbeddingEngine::sessionBudgetError(long limit_mb,
                                                     bool host_buffer_mapped) const {
#ifdef QAI_FORGE_LLAMACPP_COMMON
    if (!context_ || limit_mb <= 0) {
        return {};
    }
    constexpr std::size_t kMiB = 1024ull * 1024ull;
    try {
        struct Use { std::string name; std::size_t bytes = 0; };
        std::vector<Use> sessions;
        std::size_t host_model = 0;
        for (const auto& row : common_memory_breakdown_rows(context_)) {
            if (row.kind == common_memory_breakdown_row::DEVICE &&
                row.name.rfind("HTP", 0) == 0) {
                sessions.push_back({row.name, row.model + row.context + row.compute});
            } else if (row.kind == common_memory_breakdown_row::HOST) {
                host_model = row.model;
            }
        }
        if (sessions.empty()) {
            return {};
        }
        if (host_buffer_mapped) {
            sessions.front().bytes += host_model;
        }
        const std::size_t limit = static_cast<std::size_t>(limit_mb) * kMiB;
        for (const auto& s : sessions) {
            if (s.bytes > limit) {
                return "NPU session " + s.name + " would map " +
                       std::to_string(s.bytes / kMiB) + " MiB, over the " +
                       std::to_string(limit_mb) + " MiB per-session budget "
                       "(GENAI_HEXAGON_SESSION_LIMIT_MB)";
            }
        }
    } catch (...) {
        // Accounting unavailable: do not block the load.
    }
#else
    (void)limit_mb;
    (void)host_buffer_mapped;
#endif
    return {};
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
    // One engine owns model/context/projector lifetime. Text-only models are
    // the no-projector subcase; preserve their multi-sequence batching.
    return vision_ ? embedWithProjector(inputs) : embedText(inputs);
}

EmbeddingEngineResult LlamaEmbeddingEngine::embedText(
    const std::vector<EmbeddingEngineInput>& inputs) {
    for (const auto& input : inputs) {
        if (!input.image.empty()) {
            throw std::invalid_argument("Image input requires a configured vision projector");
        }
    }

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

    if (total_tokens == 0) {
        throw std::invalid_argument(
            "Embedding input produced no tokens");
    }
    if (total_tokens >
        static_cast<std::size_t>(llama_n_batch(context_))) {
        // The inputs of one request share the context, so this limit is on
        // the whole request, not per input.
        throw std::invalid_argument(
            "Embedding request has " + std::to_string(total_tokens) +
            " tokens in total, which exceeds the model's limit of " +
            std::to_string(llama_n_batch(context_)) +
            " tokens per request (shared by all inputs); shorten the input"
            " or send fewer inputs per request");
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
        if (!input.image.empty()) {
            return {};
        }
        throw std::invalid_argument(
            "Each embedding input requires text or an image");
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

EmbeddingEngineResult LlamaEmbeddingEngine::embedWithProjector(
    const std::vector<EmbeddingEngineInput>& inputs) {
#ifndef QAI_FORGE_EMBEDDING_MTMD
    (void) inputs;
    throw std::runtime_error("Multimodal embedding support is not compiled");
#else
    EmbeddingEngineResult result;
    // Every logical input is evaluated in a single bidirectional batch.
    // Decoding text and images separately would produce incorrect embeddings.
    // Each logical input uses sequence 0 and positions starting at zero, so
    // discard the preceding input's encoder/KV state before evaluating it.
    for (const auto& input : inputs) {
        llama_memory_clear(llama_get_memory(context_), /*data=*/true);
        const auto text = combineText(input);

        if (text.size() > 32768 || input.image.size() > 8u * 1024u * 1024u) {
            throw std::invalid_argument("Embedding input exceeds byte limits");
        }

        mtmd::bitmap_ptr bitmap;

        if (!input.image.empty()) {
            const auto* data = input.image.data();
            const auto size = static_cast<int>(input.image.size());
            const unsigned char png[] = {137, 80, 78, 71, 13, 10, 26, 10};
            const bool is_png = size >= 8 && std::memcmp(data, png, 8) == 0;
            const bool is_jpeg = size >= 3 && data[0] == 255 && data[1] == 216 && data[2] == 255;
            int width = 0, height = 0, channels = 0;

            if ((!is_png && !is_jpeg) ||
                !stbi_info_from_memory(data, size, &width, &height, &channels) ||
                width <= 0 || height <= 0 ||
                static_cast<uint64_t>(width) * height > 20000000) {
                throw std::invalid_argument("Invalid PNG/JPEG or image exceeds pixel limit");
            }

            std::unique_ptr<unsigned char, decltype(&stbi_image_free)> rgb(
                stbi_load_from_memory(data, size, &width, &height, &channels, 3),
                stbi_image_free
            );

            if (!rgb) {
                throw std::invalid_argument("Image decoding failed");
            }

            bitmap.reset(mtmd_bitmap_init(width, height, rgb.get()));

            if (!bitmap) {
                throw std::runtime_error("Cannot allocate image bitmap");
            }
        }

        mtmd_input_text text_part{text.data(), text.size(), false, false};
        mtmd_input_part text_input{&text_part, nullptr};
        mtmd_input_part image_input{nullptr, bitmap.get()};
        // Omitted text must not become an artificial caption or empty text
        // part. Preserve the caller's order when both modalities are present.
        const mtmd_input_part* parts[2];
        size_t part_count = 0;
        if (input.image_before_text && bitmap) {
            parts[part_count++] = &image_input;
        }
        if (!text.empty()) {
            parts[part_count++] = &text_input;
        }
        if (!input.image_before_text && bitmap) {
            parts[part_count++] = &image_input;
        }

        mtmd::input_chunks_ptr chunks(mtmd_input_chunks_init());

        if (!chunks || mtmd_tokenize_from_parts(
                vision_, chunks.get(), parts, part_count, true) != 0) {
            throw std::invalid_argument("Multimodal tokenization failed");
        }

        size_t count = 0;

        for (size_t i = 0; i < mtmd_input_chunks_size(chunks.get()); ++i) {
            count += mtmd_input_chunk_get_n_tokens(mtmd_input_chunks_get(chunks.get(), i));
        }

        if (!count || count > 8192 || count > llama_n_batch(context_) ||
            count > llama_n_ubatch(context_)) {
            throw std::invalid_argument("Joint input exceeds embedding context capacity");
        }

        std::unique_ptr<llama_batch_ext, decltype(&llama_batch_ext_free)> batch(
            llama_batch_ext_init(context_),
            llama_batch_ext_free
        );

        if (!batch) {
            throw std::runtime_error("Cannot allocate mixed embedding batch");
        }

        // Keep image rows alive until the complete mixed batch has executed.
        std::vector<std::vector<float>> image_rows;
        llama_pos position = 0;
        const size_t width = llama_model_n_embd_inp(model_);

        for (size_t i = 0; i < mtmd_input_chunks_size(chunks.get()); ++i) {
            const auto* chunk = mtmd_input_chunks_get(chunks.get(), i);
            const auto type = mtmd_input_chunk_get_type(chunk);
            size_t rows = mtmd_input_chunk_get_n_tokens(chunk);
            const llama_token* tokens = nullptr;
            const float* embeddings = nullptr;

            if (type == MTMD_INPUT_CHUNK_TYPE_TEXT) {
                tokens = mtmd_input_chunk_get_tokens_text(chunk, &rows);
            } else if (type == MTMD_INPUT_CHUNK_TYPE_IMAGE) {
                if (mtmd_encode_chunk(vision_, chunk) != 0) {
                    throw std::runtime_error("Vision encoding failed");
                }

                embeddings = mtmd_get_output_embd(vision_);

                if (!embeddings) {
                    throw std::runtime_error("Vision encoder returned no data");
                }

                image_rows.emplace_back(embeddings, embeddings + rows * width);
                embeddings = image_rows.back().data();
            } else {
                throw std::invalid_argument("Only text and images are supported");
            }

            for (size_t row = 0; row < rows; ++row) {
                const int index = tokens
                    ? llama_batch_ext_add_token(batch.get(), 0, tokens[row])
                    : llama_batch_ext_add_embd(batch.get(), 0,
                        llama_embd{embeddings + row * width, 1, width});

                if (index < 0 ||
                    !llama_batch_ext_set_pos(batch.get(), index, &position) ||
                    !llama_batch_ext_set_output_embd(batch.get(), index, true)) {
                    throw std::runtime_error("Cannot construct joint embedding batch");
                }

                ++position;
            }
        }

        const auto process = llama_model_has_encoder(model_)
            ? LLAMA_PROCESS_TYPE_ENCODE : LLAMA_PROCESS_TYPE_DECODE;

        if (llama_process(context_, process, batch.get()) != 0) {
            throw std::runtime_error("Joint embedding evaluation failed");
        }

        const float* vector = llama_get_embeddings_seq(context_, 0);

        if (!vector) {
            throw std::runtime_error("No pooled joint embedding returned");
        }

        result.embeddings.emplace_back(vector, vector + native_dimension_);
        result.prompt_tokens += static_cast<int>(count);
    }

    return result;
#endif
}

}  // namespace qai_forge
