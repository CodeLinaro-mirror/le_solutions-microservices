// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// SystemOneController — Decision model ("System One") endpoint
//
// Routes:
//   POST /v1/systemone — score caller-supplied options against a decision
//                         model in a single forward pass (no decode loop,
//                         no sampler). Matches upstream llama-server's
//                         POST /v1/systemone wire contract byte-for-byte.
//
// ─────────────────────────────────────────────────────────────────────────────

#include <drogon/HttpController.h>
#include <string>

using namespace drogon;

class SystemOneController : public drogon::HttpController<SystemOneController> {
public:
    METHOD_LIST_BEGIN
        // POST /v1/systemone — decision model scoring
        ADD_METHOD_TO(SystemOneController::createDecision,
                      "/v1/systemone", Post, Options);
    METHOD_LIST_END

    /** Scores options using a decision model.
     * Returns answers and token usage; 400 for invalid requests, 404 if the model is unknown.
     */
    void createDecision(const HttpRequestPtr& req,
                        std::function<void(const HttpResponsePtr&)>&& callback);
};
