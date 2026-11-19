// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <cctype>
#include <cstddef>
#include <cstdint>

#include "qai_forge/RuntimePriority.h"

// ─────────────────────────────────────────────────────────────────────────────
// TensorDTOs — Transport-agnostic DTOs for Predictive AI inference
//
// These DTOs sit at the Layer 1 / Layer 2 boundary for Predictive AI models
// (classification, detection, segmentation). They mirror the KFServing v2
// inference protocol wire format but contain raw bytes — no base64, no HTTP
// multipart. The transport layer (Layer 1) handles encoding/decoding.
//
// Design invariants:
//   - Transport layer decodes base64/multipart → InputTensor.data (raw bytes),
//     or lends its receive buffer via InputTensor::setView() (zero-copy)
//   - Orchestration layer receives raw bytes, runs inference, returns raw bytes
//   - Transport layer encodes OutputTensor payload → base64/JSON arrays
//   - The orchestration layer NEVER sees base64 or HTTP multipart
// ─────────────────────────────────────────────────────────────────────────────

/**
 * Tensor element data type.
 * Matches KFServing v2 datatype strings.
 */
enum class TensorDataType {
    FLOAT32,   // "FP32"
    FLOAT16,   // "FP16"
    INT32,     // "INT32"
    INT16,     // "INT16"
    UINT16,    // "UINT16"
    INT8,      // "INT8"
    UINT8,     // "UINT8"
    BOOL,      // "BOOL"
    BYTES,     // "BYTES" — raw byte buffer
};

/**
 * Convert TensorDataType to KFServing v2 datatype string.
 */
inline std::string tensorDataTypeToString(TensorDataType dt) {
    switch (dt) {
        case TensorDataType::FLOAT32: return "FP32";
        case TensorDataType::FLOAT16: return "FP16";
        case TensorDataType::INT32:   return "INT32";
        case TensorDataType::INT16:   return "INT16";
        case TensorDataType::UINT16:  return "UINT16";
        case TensorDataType::INT8:    return "INT8";
        case TensorDataType::UINT8:   return "UINT8";
        case TensorDataType::BOOL:    return "BOOL";
        case TensorDataType::BYTES:   return "BYTES";
        default:                      return "FP32";
    }
}

/**
 * Parse KFServing v2 datatype string to TensorDataType.
 *
 * Case-insensitive, and also accepts each backend engine's native spelling
 * (e.g. SNPEEngine's "float32"/"uint8" from snpeEncodingToString(), not just
 * the KFServing v2 "FP32"/"UINT8" abbreviations) — without this, any
 * non-canonical spelling silently fell through to the FLOAT32 default below,
 * mislabeling every quantized SNPE-backend output tensor as 4-byte float and
 * corrupting downstream byte-width math (e.g. PostprocessUtils::readFloat).
 */
inline TensorDataType tensorDataTypeFromString(const std::string& s) {
    std::string upper;
    upper.reserve(s.size());
    for (char c : s) upper += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    if (upper == "FP32"  || upper == "FLOAT32" || upper == "FLOAT")  return TensorDataType::FLOAT32;
    if (upper == "FP16"  || upper == "FLOAT16")                      return TensorDataType::FLOAT16;
    if (upper == "INT32" || upper == "UINT32")                       return TensorDataType::INT32;
    if (upper == "INT16")                                            return TensorDataType::INT16;
    if (upper == "UINT16")                                           return TensorDataType::UINT16;
    if (upper == "INT8")                                             return TensorDataType::INT8;
    if (upper == "UINT8")                                            return TensorDataType::UINT8;
    if (upper == "BOOL")                                             return TensorDataType::BOOL;
    if (upper == "BYTES")                                            return TensorDataType::BYTES;
    return TensorDataType::FLOAT32;  // safe default
}

/**
 * Raw tensor bytes, either owned or borrowed. Shared by InputTensor and
 * OutputTensor.
 *
 * The payload lives in one of two places:
 *   - owned:    `data`, or
 *   - borrowed: a non-owning view set with setView(), so bytes can be handed
 *     over without a copy (a transport's receive buffer on the input side; a
 *     slice of the batch's shared output buffer on the output side).
 *
 * Always read the payload through bytes()/size(), never `data` directly.
 *
 * Borrowed-view lifetime: the viewed memory must stay valid for as long as the
 * tensor is used. Pass an `owner` to tie that lifetime to the tensor (e.g. the
 * HttpRequestPtr, a shm region, the shared output buffer). Without an owner,
 * the caller guarantees validity itself (see InputTensor).
 */
struct TensorPayload {
    std::vector<uint8_t>  data;   // owned raw bytes (unused when is_view)

    bool                  is_view   = false;
    const uint8_t*        view_ptr  = nullptr;
    size_t                view_size = 0;
    std::shared_ptr<const void> view_owner;  // optional keep-alive for the view

    void setView(const uint8_t* ptr, size_t size,
                 std::shared_ptr<const void> owner = {}) {
        data.clear();
        is_view    = true;
        view_ptr   = ptr;
        view_size  = size;
        view_owner = std::move(owner);
    }

    const uint8_t* bytes() const { return is_view ? view_ptr : data.data(); }
    size_t         size()  const { return is_view ? view_size : data.size(); }
};

/**
 * A single input tensor.
 *
 * Input views: infer() blocks until the backend is done reading the bytes, so
 * a transport whose buffer outlives that call (e.g. a gRPC request message, a
 * caller-owned C buffer) needs no owner. A transport whose buffer could
 * otherwise be released earlier passes an owner.
 */
struct InputTensor : TensorPayload {
    std::string           name;   // tensor name (e.g. "input_0")
    std::vector<int64_t>  shape;  // tensor shape (e.g. [1, 224, 224, 3])
    TensorDataType        dtype;  // element data type
};

/**
 * A single output tensor.
 * The payload is raw bytes — the transport layer encodes it to base64/JSON
 * arrays before sending to the client. When a physical batch served several
 * requests, each request's tensors are views into one shared buffer (the
 * owner keeps it alive).
 */
struct OutputTensor : TensorPayload {
    std::string           name;   // tensor name (e.g. "output_0")
    std::vector<int64_t>  shape;  // tensor shape (e.g. [1, 1000])
    TensorDataType        dtype;  // element data type
};

/**
 * Inference performance statistics.
 * Populated by the backend after inference completes.
 */
struct InferenceStats {
    double      latency_ms   = 0.0;  // end-to-end inference latency
    std::string backend_name;        // "LiteRT", "QNN", etc.
};

/**
 * Predictive AI inference request.
 * Parsed from HTTP/gRPC/D-Bus by Layer 1, passed to Layer 2.
 * Layer 2 NEVER touches HTTP, gRPC, or D-Bus.
 */
struct TensorInferenceRequest {
    std::string              model;        // model identifier
    std::string              request_id;   // unique request ID (generated by Layer 1)
    std::vector<InputTensor> inputs;       // input tensors (raw bytes)
    std::vector<std::string> output_names; // which outputs to return (empty = all)
    // Baked in at model-load time, not per-request. Mirrors
    // CreateChatCompletionRequest::priority.
    qai_forge::RuntimePriority priority = qai_forge::RuntimePriority::NORMAL;
};

/**
 * Non-owning input pieces for one backend invocation. The scheduler can join
 * several requests without first allocating and copying a combined tensor.
 * Sources must remain alive until infer() returns.
 */
struct TensorInputSegment {
    const uint8_t* data = nullptr;
    size_t         size = 0;
};

struct SegmentedInputTensor {
    std::string                     name;
    std::vector<int64_t>            shape;
    TensorDataType                  dtype;
    std::vector<TensorInputSegment> segments;
    size_t                          byte_size = 0;
    uint8_t                         padding_value = 0;
};

struct SegmentedTensorInferenceRequest {
    std::string                       model;
    std::string                       request_id;
    std::vector<SegmentedInputTensor> inputs;
    std::vector<std::string>          output_names;
};

/**
 * Predictive AI inference response.
 * Returned by Layer 2 to Layer 1.
 * Layer 1 formats this into the KFServing v2 JSON wire format.
 */
struct TensorInferenceResponse {
    std::string               model;      // model identifier
    std::string               request_id; // matches TensorInferenceRequest.request_id
    std::vector<OutputTensor> outputs;    // output tensors (raw bytes)
    InferenceStats            stats;      // latency, backend name
};
