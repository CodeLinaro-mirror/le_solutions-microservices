// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// Shared REST/WS error formatting for a caught GenAIException.
//
// Both QAIServe/src/controllers/* and responses/src/controllers/* previously
// carried their own, independently incomplete GenAIErrorCode -> wire "code"
// string tables and built the OpenAI-compatible error envelope by hand at
// each catch site. This header is the one place both trees go through — it
// just composes qai_forge::errors::makeErrorEnvelope() (the canonical
// GenAIErrorCode -> http_status/type/code mapping) into a Drogon response or
// a bare JSON frame.
//
// Identical copy kept in both QAIServe/include/errors/ and
// responses/include/errors/ — same convention as this project's other
// shared-but-not-libified headers (TokenBudgetUtils.h, ws/WsProtocol.h,
// mcp/McpClient.h, ...). QAIServe and responses/ are separate executables
// (separate CMakeLists, no shared static lib target today), so a header-only
// duplicate is cheaper than introducing a new library target for a handful
// of small functions. Keep both copies in sync by hand when editing.
// -----------------------------------------------------------------------------

#pragma once

#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <nlohmann/json.hpp>

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/errors/ErrorCodeMapping.h"

namespace common::errors {

using ErrorJson = nlohmann::ordered_json;

inline ErrorJson makeErrorBody(const qai_forge::errors::ErrorEnvelope& envelope) {
    return ErrorJson{
        {"error", {
            {"message", envelope.message},
            {"type", envelope.error_type},
            {"param", envelope.param.has_value()
                          ? ErrorJson(envelope.param.value())
                          : ErrorJson(nullptr)},
            {"code", envelope.code}
        }}
    };
}

// Builds the full Drogon HTTP response (status + JSON body) for a caught
// GenAIException — the standard REST error path.
inline drogon::HttpResponsePtr makeErrorResponse(const GenAIException& ex) {
    const auto envelope = qai_forge::errors::makeErrorEnvelope(ex);
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(envelope.http_status));
    resp->addHeader("Content-Type", "application/json; charset=utf-8");
    resp->setBody(makeErrorBody(envelope).dump());
    return resp;
}

// Builds just the JSON error envelope, for WS/SSE frames that don't carry
// their own HTTP status line.
inline ErrorJson makeErrorFrame(const GenAIException& ex) {
    return makeErrorBody(qai_forge::errors::makeErrorEnvelope(ex));
}

}  // namespace common::errors
