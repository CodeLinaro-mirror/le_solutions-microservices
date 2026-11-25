// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// EmbeddingsController — OpenAI-compatible text and image embeddings
//
// Routes:
//   POST /v1/embeddings  — embed text, images, or ordered text-image inputs
//   GET  /v1/ping        — liveness probe for embedding clients
//
// Request:  {"model"?: str, "input": str | [str] | {"content": [part]}
//                                  | [{"content": [part]}],
//            "dimensions"?: int, "encoding_format"?: "float" | "base64"}
// Structured inputs contain at most one non-empty text part and one image part,
// with at least one present. Image-only inputs need no text/query placeholder.
// Images must be PNG/JPEG base64 data URLs; decoded bytes go to raw_images.
// A supplied text part must be non-empty, even when an image is also present.
// Response: {"object": "list", "model": str,
//            "data": [{"object": "embedding", "index": int,
//                      "embedding": [float] | base64}],
//            "usage": {"prompt_tokens": int, "total_tokens": int}}
//
// Errors use {"detail": "..."}: 422 for malformed requests, 400 for an
// unknown model or unsupported dimensions, otherwise the backend's status.
// Requests are forwarded to qai_forge::QaiForge::embed(), which owns
// tokenization, pooling, normalization, and Matryoshka truncation.
// ─────────────────────────────────────────────────────────────────────────────

#include <drogon/HttpController.h>

using namespace drogon;

class EmbeddingsController
    : public drogon::HttpController<EmbeddingsController> {
public:
    METHOD_LIST_BEGIN
        ADD_METHOD_TO(EmbeddingsController::createEmbeddings,
                      "/v1/embeddings", Post, Options);
        ADD_METHOD_TO(EmbeddingsController::ping,
                      "/v1/ping", Get, Options);
    METHOD_LIST_END

    void createEmbeddings(
        const HttpRequestPtr& req,
        std::function<void(const HttpResponsePtr&)>&& callback);

    void ping(const HttpRequestPtr& req,
              std::function<void(const HttpResponsePtr&)>&& callback);
};
