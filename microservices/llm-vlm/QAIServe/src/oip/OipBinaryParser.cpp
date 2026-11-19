// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "oip/OipBinaryParser.h"
#include <nlohmann/json.hpp>
#include <cstring>
#include <numeric>

using json = nlohmann::json;

namespace {

// IEEE 754 single- -> half-precision bit conversion (round toward zero on
// the mantissa, clamped to inf on overflow) -- mirrors the fp16ToFloat
// decode already used by postprocess-utils.cpp, just the other direction.
uint16_t floatToFp16(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mantissa = bits & 0x7FFFFFu;

    if (exponent <= 0) {
        return static_cast<uint16_t>(sign);  // underflow to signed zero
    }
    if (exponent >= 0x1F) {
        return static_cast<uint16_t>(sign | 0x7C00u);  // overflow to inf
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exponent) << 10) |
                                  (mantissa >> 13));
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// datatypeBytes — bytes per element for a given OIP datatype string
// ─────────────────────────────────────────────────────────────────────────────
size_t OipBinaryParser::datatypeBytes(const std::string& datatype) {
    if (datatype == "FP32" || datatype == "INT32" || datatype == "UINT32") return 4;
    if (datatype == "FP16" || datatype == "INT16" || datatype == "UINT16") return 2;
    if (datatype == "INT8"  || datatype == "UINT8" || datatype == "BOOL")  return 1;
    if (datatype == "FP64" || datatype == "INT64" || datatype == "UINT64") return 8;
    return 4; // default FP32
}

// ─────────────────────────────────────────────────────────────────────────────
// parseTensorJson — parse a single input tensor from JSON
// ─────────────────────────────────────────────────────────────────────────────
OipTensorInput OipBinaryParser::parseTensorJson(const json& j) {
    OipTensorInput t;
    t.name     = j.value("name", "");
    t.datatype = j.value("datatype", "FP32");

    if (j.contains("shape") && j["shape"].is_array()) {
        for (const auto& d : j["shape"]) {
            t.shape.push_back(d.get<int64_t>());
        }
    }

    bool has_data_array = j.contains("data") && j["data"].is_array() && !j["data"].empty();

    // Check for binary_data_size / shared_memory_region in parameters
    if (j.contains("parameters") && j["parameters"].is_object()) {
        const auto& params = j["parameters"];
        if (params.contains("binary_data_size")) {
            t.binary_data_size = params["binary_data_size"].get<int64_t>();
        }
        if (params.contains("shared_memory_region")) {
            t.shared_memory_region = params["shared_memory_region"].get<std::string>();
            t.shared_memory_offset = params.value("shared_memory_offset", static_cast<uint64_t>(0));
        }
    }

    int mode_count = (has_data_array ? 1 : 0) + (t.binary_data_size > 0 ? 1 : 0) +
                     (!t.shared_memory_region.empty() ? 1 : 0);
    if (mode_count > 1) {
        throw OipBinaryParseError(
            "Tensor '" + t.name + "' must set exactly one of: 'data', "
            "parameters.binary_data_size, parameters.shared_memory_region");
    }

    // JSON data array (non-binary, non-shm mode)
    if (has_data_array) {
        size_t elem_bytes = datatypeBytes(t.datatype);
        t.data.reserve(j["data"].size() * elem_bytes);
        for (const auto& val : j["data"]) {
            // Store as raw bytes (little-endian)
            if (t.datatype == "FP32") {
                float f = val.get<float>();
                uint8_t bytes[4];
                memcpy(bytes, &f, 4);
                t.data.insert(t.data.end(), bytes, bytes + 4);
            } else if (t.datatype == "FP16") {
                uint16_t v = floatToFp16(val.get<float>());
                uint8_t bytes[2];
                memcpy(bytes, &v, 2);
                t.data.insert(t.data.end(), bytes, bytes + 2);
            } else if (t.datatype == "INT32" || t.datatype == "UINT32") {
                int32_t v = val.get<int32_t>();
                uint8_t bytes[4];
                memcpy(bytes, &v, 4);
                t.data.insert(t.data.end(), bytes, bytes + 4);
            } else if (t.datatype == "INT16") {
                int16_t v = val.get<int16_t>();
                uint8_t bytes[2];
                memcpy(bytes, &v, 2);
                t.data.insert(t.data.end(), bytes, bytes + 2);
            } else if (t.datatype == "UINT16") {
                uint16_t v = val.get<uint16_t>();
                uint8_t bytes[2];
                memcpy(bytes, &v, 2);
                t.data.insert(t.data.end(), bytes, bytes + 2);
            } else if (t.datatype == "BOOL") {
                t.data.push_back(val.is_boolean()
                                      ? (val.get<bool>() ? uint8_t{1} : uint8_t{0})
                                      : static_cast<uint8_t>(val.get<int>()));
            } else if (t.datatype == "INT8" || t.datatype == "UINT8") {
                t.data.push_back(static_cast<uint8_t>(val.get<int>()));
            } else {
                // Generic: store as float32
                float f = val.get<float>();
                uint8_t bytes[4];
                memcpy(bytes, &f, 4);
                t.data.insert(t.data.end(), bytes, bytes + 4);
            }
        }
    }

    return t;
}

// ─────────────────────────────────────────────────────────────────────────────
// isBinaryRequest
// ─────────────────────────────────────────────────────────────────────────────
bool OipBinaryParser::isBinaryRequest(const std::string& header_value) {
    return !header_value.empty();
}

// ─────────────────────────────────────────────────────────────────────────────
// parseJson — standard JSON /infer request
// ─────────────────────────────────────────────────────────────────────────────
OipInferRequest OipBinaryParser::parseJson(std::string_view body) {
    OipInferRequest req;
    try {
        json j = json::parse(body.begin(), body.end());
        req.id = j.value("id", "");
        req.priority = j.value("priority", "");

        if (j.contains("inputs") && j["inputs"].is_array()) {
            for (const auto& inp : j["inputs"]) {
                req.inputs.push_back(parseTensorJson(inp));
            }
        }
        if (j.contains("outputs") && j["outputs"].is_array()) {
            for (const auto& out : j["outputs"]) {
                OipRequestedOutput ro;
                if (out.is_string()) {
                    ro.name = out.get<std::string>();
                } else if (out.is_object()) {
                    ro.name = out.value("name", "");
                    if (out.contains("parameters") && out["parameters"].is_object()) {
                        const auto& params = out["parameters"];
                        if (params.contains("shared_memory_region")) {
                            ro.shared_memory_region = params["shared_memory_region"].get<std::string>();
                            ro.shared_memory_offset = params.value("shared_memory_offset", static_cast<uint64_t>(0));
                        }
                    }
                }
                req.outputs.push_back(std::move(ro));
            }
        }
    } catch (const json::exception& e) {
        throw OipBinaryParseError(std::string("JSON parse error: ") + e.what());
    }
    return req;
}

// ─────────────────────────────────────────────────────────────────────────────
// parse — OIP binary extension
//
// Body layout:
//   [0 .. header_len-1]  JSON header
//   [header_len .. end]  Binary tensor data (concatenated in input order)
// ─────────────────────────────────────────────────────────────────────────────
OipInferRequest OipBinaryParser::parse(std::string_view body, size_t header_len) {
    if (body.size() < header_len) {
        throw OipBinaryParseError(
            "Body too short: expected at least " + std::to_string(header_len)
            + " bytes for JSON header, got " + std::to_string(body.size()));
    }

    // Parse JSON header (view into the body — no copy)
    OipInferRequest req = parseJson(body.substr(0, header_len));

    // Point binary tensors at their slice of the body (zero-copy)
    size_t binary_offset = header_len;
    for (auto& tensor : req.inputs) {
        if (tensor.binary_data_size <= 0) continue;

        size_t n = static_cast<size_t>(tensor.binary_data_size);
        if (n > body.size() - binary_offset) {
            throw OipBinaryParseError(
                "Binary data for tensor '" + tensor.name + "' extends beyond body: "
                "need " + std::to_string(n) + " bytes at offset "
                + std::to_string(binary_offset) + ", body size "
                + std::to_string(body.size()));
        }

        tensor.binary_ptr = reinterpret_cast<const uint8_t*>(body.data() + binary_offset);
        tensor.binary_len = n;
        binary_offset += n;
    }

    return req;
}
