// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/errors/ErrorCodeMapping.h"

namespace qai_forge::errors {

int httpStatusFor(GenAIErrorCode code) {
    switch (code) {
        case GenAIErrorCode::MODEL_NOT_FOUND:          return 404;
        case GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED:  return 400;
        case GenAIErrorCode::UNSUPPORTED_MODALITY:     return 400;
        case GenAIErrorCode::MEDIA_TOO_LARGE:          return 400;
        case GenAIErrorCode::INVALID_MEDIA:            return 400;
        case GenAIErrorCode::AUDIO_DURATION_EXCEEDED:  return 400;
        case GenAIErrorCode::TOOL_RESPONSE_TIMEOUT:    return 408;
        case GenAIErrorCode::INFERENCE_FAILED:         return 500;
        case GenAIErrorCode::INSUFFICIENT_MEMORY:      return 503;
        case GenAIErrorCode::HARDWARE_UNAVAILABLE:     return 503;
        case GenAIErrorCode::INVALID_REQUEST:          return 400;
        case GenAIErrorCode::INTERNAL_ERROR:           return 500;
        case GenAIErrorCode::TOOL_CALL_PARSE_FAILED:   return 502;
        case GenAIErrorCode::REQUEST_CONFLICT:         return 409;
        case GenAIErrorCode::RESPONSE_NOT_FOUND:       return 404;
        case GenAIErrorCode::NOT_IMPLEMENTED:          return 501;
        case GenAIErrorCode::REQUEST_CANCELLED:        return 409;
    }
    return 500;  // unreachable: silences -Wreturn-type without a default: case
}

bool requiresBackendRecovery(GenAIErrorCode code) {
    switch (code) {
        case GenAIErrorCode::MODEL_NOT_FOUND:          return false;
        case GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED:  return false;
        case GenAIErrorCode::UNSUPPORTED_MODALITY:     return false;
        case GenAIErrorCode::MEDIA_TOO_LARGE:          return false;
        case GenAIErrorCode::INVALID_MEDIA:            return false;
        case GenAIErrorCode::AUDIO_DURATION_EXCEEDED:  return false;
        case GenAIErrorCode::TOOL_RESPONSE_TIMEOUT:    return false;
        case GenAIErrorCode::INFERENCE_FAILED:         return true;
        case GenAIErrorCode::INSUFFICIENT_MEMORY:      return true;
        case GenAIErrorCode::HARDWARE_UNAVAILABLE:     return true;
        case GenAIErrorCode::INVALID_REQUEST:          return false;
        case GenAIErrorCode::INTERNAL_ERROR:           return true;
        // Thrown after a successful generation — backend is healthy, no
        // recovery needed (and forcing one risks a DSP re-mapping storm).
        case GenAIErrorCode::TOOL_CALL_PARSE_FAILED:   return false;
        case GenAIErrorCode::REQUEST_CONFLICT:         return false;
        case GenAIErrorCode::RESPONSE_NOT_FOUND:       return false;
        case GenAIErrorCode::NOT_IMPLEMENTED:          return true;
        // Cancellation is a client action, not a backend fault.
        case GenAIErrorCode::REQUEST_CANCELLED:        return false;
    }
    return true;  // unreachable: silences -Wreturn-type without a default: case
}

const char* wireCodeFor(GenAIErrorCode code) {
    switch (code) {
        case GenAIErrorCode::MODEL_NOT_FOUND:          return "model_not_found";
        case GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED:  return "context_length_exceeded";
        case GenAIErrorCode::UNSUPPORTED_MODALITY:     return "unsupported_modality";
        case GenAIErrorCode::MEDIA_TOO_LARGE:          return "media_too_large";
        case GenAIErrorCode::INVALID_MEDIA:            return "invalid_media";
        case GenAIErrorCode::AUDIO_DURATION_EXCEEDED:  return "audio_duration_exceeded";
        case GenAIErrorCode::TOOL_RESPONSE_TIMEOUT:    return "tool_response_timeout";
        case GenAIErrorCode::INFERENCE_FAILED:         return "inference_failed";
        case GenAIErrorCode::INSUFFICIENT_MEMORY:      return "insufficient_memory";
        case GenAIErrorCode::HARDWARE_UNAVAILABLE:     return "hardware_unavailable";
        case GenAIErrorCode::INVALID_REQUEST:          return "invalid_request";
        case GenAIErrorCode::INTERNAL_ERROR:           return "internal_error";
        case GenAIErrorCode::TOOL_CALL_PARSE_FAILED:   return "tool_call_parse_failed";
        case GenAIErrorCode::REQUEST_CONFLICT:         return "request_conflict";
        case GenAIErrorCode::RESPONSE_NOT_FOUND:       return "response_not_found";
        case GenAIErrorCode::NOT_IMPLEMENTED:          return "not_implemented";
        case GenAIErrorCode::REQUEST_CANCELLED:        return "request_cancelled";
    }
    return "internal_error";  // unreachable
}

const char* errorTypeForHttpStatus(int http_status) {
    // All 4xx (including 404/408/409) are client-caused, matching OpenAI's
    // own wire convention; 5xx (500/501/502/503) are server-side problems.
    if (http_status >= 400 && http_status < 500) return "invalid_request_error";
    return "server_error";
}

ErrorEnvelope makeErrorEnvelope(const GenAIException& ex) {
    const int status = httpStatusFor(ex.code);
    return ErrorEnvelope{
        status,
        errorTypeForHttpStatus(status),
        wireCodeFor(ex.code),
        ex.message,
        ex.param,
    };
}

}  // namespace qai_forge::errors
