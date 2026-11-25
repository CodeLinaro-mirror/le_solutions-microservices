// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/RuntimePriority.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace qai_forge {

/**
 * One ordered content part in an embedding input.
 *
 * `type` must be either:
 *   - "text", with `text` populated
 *   - "image_url", with `image_url` populated
 *
 * Image URLs use the same URL, base64, and data-URI forms accepted by chat
 * vision requests.
 */
struct EmbeddingContentPart {
    std::string type;
    std::optional<std::string> text;
    std::optional<std::string> image_url;
};

/**
 * One logical input to embed. Multiple parts are combined by the model into a
 * single vector. A request can contain multiple inputs for batched inference.
 */
struct EmbeddingInput {
    std::vector<EmbeddingContentPart> content;
};

/**
 * Batched multimodal embedding request.
 *
 * `raw_images` is the OIP zero-copy image-byte channel. image_url values of
 * the form "raw_image://N" refer to the corresponding entry.
 */
struct EmbeddingRequest {
    std::string model;
    std::vector<EmbeddingInput> inputs;
    std::optional<int> dimensions;
    std::optional<std::string> task;
    std::vector<std::vector<std::uint8_t>> raw_images;
    std::string request_id;
    /**
     * Scheduling priority. Higher-priority requests are dequeued ahead of
     * lower-priority ones on the same replica and are routed by the work
     * queued ahead of them at their own priority. Running work is never
     * preempted. The priority is not passed to the llama.cpp worker, so
     * it affects scheduler queue order only.
     */
    RuntimePriority priority = RuntimePriority::NORMAL;
};

/** One embedding in a response, indexed by its request input position. */
struct EmbeddingResult {
    int index = 0;
    std::vector<float> embedding;
};

/** Batched embedding response. */
struct EmbeddingResponse {
    std::string model;
    std::vector<EmbeddingResult> data;
    int prompt_tokens = 0;
};

}  // namespace qai_forge
