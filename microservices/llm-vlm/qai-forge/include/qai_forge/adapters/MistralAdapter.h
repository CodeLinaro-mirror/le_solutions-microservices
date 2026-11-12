// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/adapters/ModelAdapter.h"

// ─────────────────────────────────────────────────────────────────────────────
// MistralAdapter — Mistral / Ministral model family
//
// Mistral-family tool calls use the "[TOOL_CALLS]" marker followed by a
// JSON array of {"name": ..., "arguments": {...}} objects:
//
//   [TOOL_CALLS][{"name": "get_weather", "arguments": {"city": "Paris"}}]
//
// Prompt-side tool definitions are rendered by llama.cpp's own embedded
// Jinja chat template — formatToolInstructions()/formatToolResponse() are
// no-ops here.
// ─────────────────────────────────────────────────────────────────────────────
class MistralAdapter : public ModelAdapter {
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
                        const json& tools) const override;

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

    std::string adapterName() const override { return "MistralAdapter"; }
    bool supportsVision() const override { return false; }
    bool supportsToolCalling() const override { return true; }
    std::string toolCallStartMarker() const override { return "[TOOL_CALLS]"; }
};
