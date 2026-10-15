// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// EmbeddingsController — OpenAI-compatible text embeddings
//
// Routes:
//   POST /v1/embeddings  — embed one string or a batch of strings
//   GET  /v1/ping        — liveness probe for embedding clients
//
// Request:  {"model"?: str, "input": str | [str], "dimensions"?: int,
//            "encoding_format"?: "float" | "base64"}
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
