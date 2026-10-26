// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// MetricsController — Implementation
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/MetricsController.h"

#include <qai_forge/QaiForge.h>

#include <drogon/HttpResponse.h>
#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace {

HttpResponsePtr jsonResp(const json& body, HttpStatusCode code = k200OK) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump(2));
    return resp;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// GET /v1/metrics — system + per-model inference metrics
// ─────────────────────────────────────────────────────────────────────────────
void MetricsController::getMetrics(const HttpRequestPtr& /*req*/,
                                    std::function<void(const HttpResponsePtr&)>&& callback) {
    const std::string snapshot = qai_forge::QaiForge::getInstance().metricsSnapshot();
    callback(jsonResp(json::parse(snapshot)));
}
