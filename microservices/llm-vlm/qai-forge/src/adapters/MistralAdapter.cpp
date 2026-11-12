// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/adapters/MistralAdapter.h"
#include "qai_forge/adapters/ToolCallJsonUtils.h"
#include "qai_forge/utils/Logger.h"
#include <cctype>
#include <random>
#include <sstream>

namespace {

std::string generateToolCallId() {
    static std::mt19937_64 rng(std::random_device{}());
    std::ostringstream oss;
    oss << "call_" << std::hex << rng();
    return oss.str();
}

json toOpenAiToolCall(const json& mistral_call) {
    json tool_call = json::object();
    tool_call["id"] = generateToolCallId();
    tool_call["type"] = "function";
    json function = json::object();
    function["name"] = mistral_call.value("name", "");
    function["arguments"] = mistral_call.value("arguments", json::object()).dump();
    tool_call["function"] = std::move(function);
    return tool_call;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// MistralAdapter — Parse Tool Calls
//
// Format: "[TOOL_CALLS]" followed immediately by a JSON array of
// {"name": ..., "arguments": {...}} objects. Mistral does not emit a
// closing marker — the JSON array's own balanced brackets terminate the
// payload.
// ─────────────────────────────────────────────────────────────────────────────
json MistralAdapter::parseToolCalls(const std::string& response_text,
                                     const json& tools) const {
    json tool_calls = json::array();

    static const std::string kMarker = "[TOOL_CALLS]";
    std::size_t marker_pos = response_text.find(kMarker);
    if (marker_pos == std::string::npos) {
        return tool_calls;
    }

    std::size_t payload_start = marker_pos + kMarker.size();
    while (payload_start < response_text.size() &&
           std::isspace(static_cast<unsigned char>(response_text[payload_start]))) {
        ++payload_start;
    }
    if (payload_start >= response_text.size() ||
        response_text[payload_start] != '[') {
        LOG_WARN("[MistralAdapter] [TOOL_CALLS] marker found but no JSON "
                 "array follows");
        return tool_calls;
    }

    std::size_t end = ToolCallJsonUtils::findBalancedJsonEnd(response_text, payload_start);
    if (end == std::string::npos) {
        LOG_WARN("[MistralAdapter] Unbalanced JSON array after [TOOL_CALLS]");
        return tool_calls;
    }

    json parsed;
    if (!ToolCallJsonUtils::tryParseJsonWithRepair(
            response_text.substr(payload_start, end - payload_start + 1), parsed)) {
        return tool_calls;
    }
    if (!parsed.is_array()) {
        return tool_calls;
    }

    for (const auto& call : parsed) {
        if (!call.is_object() || !call.contains("name")) {
            continue;
        }
        tool_calls.push_back(toOpenAiToolCall(call));
    }

    // Case-insensitive tool-name remap / rejection against the caller's
    // declared tools.
    if (!tool_calls.empty() && tools.is_array() && !tools.empty()) {
        json filtered = json::array();
        for (auto& call : tool_calls) {
            std::string called_name =
                call.value("function", json::object()).value("name", "");
            auto normalized =
                ToolCallJsonUtils::normalizeToolName(called_name, tools);
            if (!normalized.has_value()) {
                LOG_WARN("[MistralAdapter] Dropping tool call for "
                         "unrecognized tool name: " << called_name);
                continue;
            }
            if (normalized.value() != called_name) {
                call["function"]["name"] = normalized.value();
            }
            filtered.push_back(std::move(call));
        }
        tool_calls = std::move(filtered);
    }

    return tool_calls;
}
