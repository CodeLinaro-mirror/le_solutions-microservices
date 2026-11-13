// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// Canonical GenAIErrorCode -> transport-facing mapping.
//
// GenAIException (InternalDTOs.h) is a pure Layer-2 domain exception with no
// HTTP/transport concept. This is the ONE place that derives HTTP status,
// OpenAI-style wire "type"/"code" strings from a GenAIErrorCode — every
// REST/WS transport boundary (QAIServe, responses) goes through
// makeErrorEnvelope() instead of hand-picking a status at the throw site.
//
// gRPC is intentionally NOT derived from this table (see GrpcErrorMapping.h) —
// grpc::StatusCode isn't a pure function of HTTP status (e.g. REQUEST_CONFLICT
// maps to HTTP 409 but to ABORTED/FAILED_PRECONDITION, not a status computed
// from 409) — so gRPC keeps its own hand-written switch, independently kept
// exhaustive (no default: case) the same way httpStatusFor() is.
// -----------------------------------------------------------------------------

#pragma once

#include <optional>
#include <string>

#include "qai_forge/InternalDTOs.h"  // GenAIErrorCode, GenAIException

namespace qai_forge::errors {

// Canonical, exhaustive GenAIErrorCode -> HTTP status. No default: case in
// the implementation — adding a new GenAIErrorCode without adding a case
// here is a compile error (-Wswitch).
int httpStatusFor(GenAIErrorCode code);

// True if this error means the backend must be force-unloaded and
// respawned (crash, OOM, hardware fault) rather than left running. Not a
// "whose fault" classification — e.g. TOOL_CALL_PARSE_FAILED happens after
// a successful generation and must return false, since the backend is
// still healthy. Own exhaustive switch (no default:), not derived from
// httpStatusFor() >= 500.
bool requiresBackendRecovery(GenAIErrorCode code);

// OpenAI-compatible wire "error.code" string, e.g. "context_length_exceeded".
const char* wireCodeFor(GenAIErrorCode code);

// Buckets an HTTP status into the two wire "error.type" values the
// OpenAI-compatible error envelope uses.
const char* errorTypeForHttpStatus(int http_status);

// Everything a transport boundary needs to build a wire error body/frame
// from a caught GenAIException, computed in one place.
struct ErrorEnvelope {
    int http_status;
    std::string error_type;
    std::string code;
    std::string message;
    std::optional<std::string> param;
};

ErrorEnvelope makeErrorEnvelope(const GenAIException& ex);

}  // namespace qai_forge::errors
