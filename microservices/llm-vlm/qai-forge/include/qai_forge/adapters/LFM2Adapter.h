// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/adapters/ModelAdapter.h"

// ─────────────────────────────────────────────────────────────────────────────
// LFM2Adapter — LiquidAI LFM2 / LFM3 model family (text + VL variants)
//
// Covers LFM2-*, LFM2.5-*, LFM3-*, LFM2.5-VL-*, LFM3-VL-* — all share the
// same tool-call tag vocabulary (confirmed via GGUF special-token dumps
// across the family, different token IDs per model but identical literal
// tag strings):
//   <|tool_list_start|> / <|tool_list_end|>       — tool definitions (prompt side)
//   <|tool_call_start|> / <|tool_call_end|>        — model's tool call (output side)
//   <|tool_response_start|> / <|tool_response_end|> — tool result (prompt side)
//
// Prompt-side tags are rendered by llama.cpp's own embedded Jinja chat
// template (common_chat_templates_apply) — formatToolInstructions() /
// formatToolResponse() are no-ops here.
//
// Tool-call payload format (confirmed from live output):
//   <|tool_call_start|>[func_name(arg="value", nested={"k": "v"})]<|tool_call_end|>
// A bracketed list of Python-call-style invocations with JSON-valued
// keyword arguments (no escape-tag string wrapping, unlike Gemma's FC
// grammar).
//
// Thinking/reasoning channel (LFM2.5-Thinking): <|cot_start|> / <|cot_end|>.
// ─────────────────────────────────────────────────────────────────────────────
class LFM2Adapter : public ModelAdapter {
public:
    json preprocessVision(const json& messages,
                          const json& chat_template = json::object(),
                          int extra_images = 0) const override {
        (void)chat_template;
        (void)extra_images;
        // Vision tiling/markers for LFM2.5-VL/LFM3-VL are handled entirely
        // by llama.cpp's own libmtmd (tile slicing, <|img_row_N_col_M|>
        // token injection) — messages pass through unchanged here.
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

    std::string adapterName() const override { return "LFM2Adapter"; }
    bool supportsVision() const override { return true; }
    bool supportsToolCalling() const override { return true; }
    std::string toolCallStartMarker() const override { return "<|tool_call_start|>"; }

    bool supportsThinking() const override { return true; }
    std::string thinkingStartTag() const override { return "<think>"; }
    std::string thinkingEndTag() const override { return "</think>"; }

    // "<think>" confirmed via live output on LFM2.5-1.2B-Thinking;
    // "<|cot_start|>" kept as a fallback for other builds.
    std::vector<ThinkingTagPair> thinkingTagCandidates() const override {
        return {
            {"<think>", "</think>"},
            {"<|cot_start|>", "<|cot_end|>"}
        };
    }
};
