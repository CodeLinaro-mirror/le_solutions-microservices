// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "imsdk_bridge/ImsdkCapsParser.h"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace imsdk_bridge {

namespace {

// TensorDataType has no INT64/UINT64 counterpart — those format strings are
// skipped (best-effort mapping; a module that only lists INT64/UINT64 will
// end up with an empty accepted_dtypes, which never matches during
// matchLayout() and is logged by the caller).
bool mapFormat(const std::string& fmt, TensorDataType& out) {
    if (fmt == "UINT8")  { out = TensorDataType::UINT8;  return true; }
    if (fmt == "INT8")   { out = TensorDataType::INT8;   return true; }
    if (fmt == "UINT16") { out = TensorDataType::UINT16; return true; }
    if (fmt == "INT16")  { out = TensorDataType::INT16;  return true; }
    if (fmt == "INT32")  { out = TensorDataType::INT32;  return true; }
    if (fmt == "FP16")   { out = TensorDataType::FLOAT16; return true; }
    if (fmt == "FP32")   { out = TensorDataType::FLOAT32; return true; }
    return false;
}

// One "dimensions" entry is a JSON array; each element is either a plain
// int (exact size) or a 2-element [min,max] array (range — the GStreamer
// element maps the leading batch dim to such a range). Both collapse to our
// wildcard model: ranges become -1, exact ints pass through.
std::vector<int64_t> parseDims(const nlohmann::json& dims) {
    std::vector<int64_t> shape;
    for (const auto& d : dims) {
        if (d.is_array()) {
            shape.push_back(-1);
        } else if (d.is_number_integer()) {
            shape.push_back(d.get<int64_t>());
        } else {
            shape.push_back(-1);
        }
    }
    return shape;
}

}  // namespace

ParsedCaps parseCaps(const std::string& caps_json) {
    ParsedCaps result;

    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(caps_json);
    } catch (const std::exception&) {
        return result;  // type stays "" — caller treats as failure
    }

    if (!doc.is_object() || !doc.contains("type") || !doc.contains("tensors")) {
        return result;
    }
    result.type = doc.at("type").get<std::string>();

    const auto& tensors = doc.at("tensors");
    if (!tensors.is_array()) return result;

    // tensors[i].dimensions holds N layout variants for tensor position i.
    // Transpose into our layouts[variant][position] shape.
    size_t max_variants = 0;
    for (const auto& t : tensors) {
        if (t.contains("dimensions") && t.at("dimensions").is_array()) {
            max_variants = std::max(max_variants, t.at("dimensions").size());
        }
    }

    for (size_t variant = 0; variant < max_variants; ++variant) {
        std::vector<TensorExpectation> layout;
        for (const auto& t : tensors) {
            TensorExpectation expect;

            if (t.contains("format") && t.at("format").is_array()) {
                for (const auto& f : t.at("format")) {
                    TensorDataType dt;
                    if (f.is_string() && mapFormat(f.get<std::string>(), dt)) {
                        expect.accepted_dtypes.push_back(dt);
                    }
                }
            }

            if (t.contains("dimensions") && t.at("dimensions").is_array() &&
                variant < t.at("dimensions").size()) {
                expect.shape = parseDims(t.at("dimensions")[variant]);
            }

            layout.push_back(std::move(expect));
        }
        result.layouts.push_back(std::move(layout));
    }

    return result;
}

}  // namespace imsdk_bridge
