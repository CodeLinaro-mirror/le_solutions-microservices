// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "grpc/GrpcErrorMapping.h"

namespace grpc_util {

grpc::StatusCode MapErrorCode(GenAIErrorCode code) {
    switch (code) {
        case GenAIErrorCode::MODEL_NOT_FOUND:
            return grpc::StatusCode::NOT_FOUND;
        case GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::UNSUPPORTED_MODALITY:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::MEDIA_TOO_LARGE:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::INVALID_MEDIA:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::AUDIO_DURATION_EXCEEDED:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::TOOL_RESPONSE_TIMEOUT:
            return grpc::StatusCode::DEADLINE_EXCEEDED;
        case GenAIErrorCode::INFERENCE_FAILED:
            return grpc::StatusCode::INTERNAL;
        case GenAIErrorCode::INSUFFICIENT_MEMORY:
            return grpc::StatusCode::RESOURCE_EXHAUSTED;
        case GenAIErrorCode::HARDWARE_UNAVAILABLE:
            return grpc::StatusCode::UNAVAILABLE;
        case GenAIErrorCode::INVALID_REQUEST:
            return grpc::StatusCode::INVALID_ARGUMENT;
        case GenAIErrorCode::INTERNAL_ERROR:
            return grpc::StatusCode::INTERNAL;
        case GenAIErrorCode::TOOL_CALL_PARSE_FAILED:
            return grpc::StatusCode::INTERNAL;
        case GenAIErrorCode::REQUEST_CONFLICT:
            return grpc::StatusCode::ABORTED;
        case GenAIErrorCode::RESPONSE_NOT_FOUND:
            return grpc::StatusCode::NOT_FOUND;
        case GenAIErrorCode::NOT_IMPLEMENTED:
            return grpc::StatusCode::UNIMPLEMENTED;
        case GenAIErrorCode::REQUEST_CANCELLED:
            return grpc::StatusCode::CANCELLED;
    }
    return grpc::StatusCode::INTERNAL;  // unreachable: silences -Wreturn-type without a default: case
}

} // namespace grpc_util
