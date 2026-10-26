// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// MetricsController — Inference metrics endpoint
//
// Routes:
//   GET /v1/metrics — Live system resource usage and per-model inference
//                      metrics (TTFT, tokens/sec, stream latency,
//                      preprocessing time, total pipeline latency).
// ─────────────────────────────────────────────────────────────────────────────

#include <drogon/HttpController.h>

using namespace drogon;

class MetricsController : public drogon::HttpController<MetricsController> {
public:
    METHOD_LIST_BEGIN
        ADD_METHOD_TO(MetricsController::getMetrics,
                      "/v1/metrics", Get, Options);
    METHOD_LIST_END

    /**
     * GET /v1/metrics
     *
     * Returns a snapshot combining live system stats with per-model
     * moving-average inference metrics:
     *   { "system": {...}, "models": { "<model_id>": {...}, ... } }
     */
    void getMetrics(const HttpRequestPtr& req,
                     std::function<void(const HttpResponsePtr&)>&& callback);
};
