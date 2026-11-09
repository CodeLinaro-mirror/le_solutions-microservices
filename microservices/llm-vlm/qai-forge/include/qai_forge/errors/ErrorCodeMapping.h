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

// True for codes representing a failure on our side (backend crash, OOM,
// hardware fault, internal bug) as opposed to a client mistake (bad request,
// not found, timeout). Schedulers use this to decide whether to recover a
// backend — a domain-level decision that must not be read off an HTTP status,
// so it gets its own exhaustive (no default:) switch rather than deriving
// from httpStatusFor() >= 500.
bool isServerFault(GenAIErrorCode code);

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
