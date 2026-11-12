// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/adapters/ModelAdapter.h"
#include "qai_forge/adapters/ToolCallJsonUtils.h"
#include <cctype>
#include <random>
#include <sstream>

// ─────────────────────────────────────────────────────────────────────────────
// DefaultAdapter — Fallback for models without a dedicated adapter
//
// Vision/system-prompt: pass-through, no special handling.
//
// Tool calling: generic single-delimiter scan for "<|tool_call|>" followed
// by a JSON object/array. This is a best-effort fallback for any model
// family with no dedicated adapter (e.g. Phi-4-mini, Llama-3.x GGUF) — it
// does not construct an OpenAI "function" wrapper, it assumes the JSON
// emitted after the delimiter is already shaped correctly and only fills
// in missing "id"/"type" fields. Models using a different convention
// (Mistral's "[TOOL_CALLS]", LFM's "<|tool_call_start|>", Qwen's
// "<tool_call>", Gemma's "<|tool_call>") need their own dedicated adapter.
// ─────────────────────────────────────────────────────────────────────────────
class DefaultAdapter : public ModelAdapter {
public:
    json preprocessVision(const json& messages,
                          const json& chat_template = json::object(),
                          int extra_images = 0) const override {
        (void)chat_template;
        (void)extra_images;
        return messages;
    }
    std::string formatToolInstructions(const json& tools) const override {
        (void)tools;
        return "";
    }

    json parseToolCalls(const std::string& response_text) const override {
        return parseToolCalls(response_text, json::array());
    }

    json parseToolCalls(const std::string& response_text,
                        const json& tools) const override {
        static const std::string kDelimiter = "<|tool_call|>";
        const std::size_t delimiter_pos = response_text.find(kDelimiter);
        if (delimiter_pos == std::string::npos) {
            return json::array();
        }

        std::string payload = response_text.substr(delimiter_pos + kDelimiter.size());
        std::size_t start = 0;
        while (start < payload.size() &&
               std::isspace(static_cast<unsigned char>(payload[start]))) {
            ++start;
        }
        if (start >= payload.size() ||
            (payload[start] != '[' && payload[start] != '{')) {
            return json::array();
        }

        const std::size_t end = ToolCallJsonUtils::findBalancedJsonEnd(payload, start);
        if (end == std::string::npos) {
            return json::array();
        }

        json parsed;
        if (!ToolCallJsonUtils::tryParseJsonWithRepair(
                payload.substr(start, end - start + 1), parsed)) {
            return json::array();
        }
        if (parsed.is_object()) {
            parsed = json::array({parsed});
        }
        if (!parsed.is_array()) {
            return json::array();
        }

        for (auto& tool_call : parsed) {
            if (!tool_call.is_object()) {
                continue;
            }
            if (!tool_call.contains("id")) {
                tool_call["id"] = generateToolCallId();
            }
            if (!tool_call.contains("type")) {
                tool_call["type"] = "function";
            }
        }

        if (!tools.is_array() || tools.empty()) {
            return parsed;
        }

        json filtered = json::array();
        for (auto& call : parsed) {
            if (!call.is_object() || !call.contains("function")) {
                filtered.push_back(call);
                continue;
            }
            std::string called_name =
                call.value("function", json::object()).value("name", "");
            auto normalized = ToolCallJsonUtils::normalizeToolName(called_name, tools);
            if (!normalized.has_value()) {
                continue;
            }
            if (normalized.value() != called_name) {
                call["function"]["name"] = normalized.value();
            }
            filtered.push_back(std::move(call));
        }
        return filtered;
    }

    std::string formatToolResponse(const json& tool_results) const override {
        (void)tool_results;
        return "";
    }

    std::string buildSystemPrompt(const json& chat_template,
                                  const std::string& user_system,
                                  const json& tools) const override {
        (void)chat_template;
        (void)tools;
        return user_system;
    }

    std::string adapterName() const override { return "DefaultAdapter"; }
    bool supportsVision() const override { return false; }
    bool supportsToolCalling() const override { return true; }
    std::string toolCallStartMarker() const override { return "<|tool_call|>"; }

private:
    static std::string generateToolCallId() {
        static std::mt19937_64 rng(std::random_device{}());
        std::ostringstream oss;
        oss << "call_" << std::hex << rng();
        return oss.str();
    }
};
