// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <chrono>
#include <string>
#include <optional>
#include <vector>
#include <map>
#include <nlohmann/json.hpp>

#include "qai_forge/RuntimePriority.h"

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// Transport-Agnostic Response DTOs (Layer 2 → Layer 1 boundary)
//
// Layer 2 (orchestration) yields these objects. Layer 1 (Drogon HTTP) is
// responsible for formatting them into the OpenAI HTTP/SSE wire format.
// ─────────────────────────────────────────────────────────────────────────────

/**
 * Base fields shared by all response chunks.
 */
struct BaseResponseChunk {
    std::string id;
    std::string model;
};

/**
 * A single streaming token delta.
 * Yielded by the InferenceExecutor → ReasoningRouter pipeline.
 */
struct StreamChunk : BaseResponseChunk {
    std::optional<std::string> role;
    std::optional<std::string> content_delta;
    std::optional<std::string> reasoning_content; // For reasoning models (e.g. DeepSeek-R1)
    std::optional<json> tool_calls;               // For streaming tool call deltas (llama.cpp)
    std::optional<std::string> finish_reason;
};

/**
 * A streaming tool call chunk.
 */
struct ToolCallChunk : BaseResponseChunk {
    json tool_calls; // Array of tool call objects
    std::optional<std::string> finish_reason;
};

/**
 * A complete non-streaming response.
 */
struct StandardResponse : BaseResponseChunk {
    std::string role;
    std::optional<std::string> content;
    std::optional<std::string> reasoning_content;
    std::optional<json> tool_calls;
    std::string finish_reason;
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int total_tokens = 0;
    int reasoning_tokens = 0;  // Thinking tokens generated (for output_tokens_details)
    int prompt_text_tokens = 0;
    int prompt_image_tokens = 0;
    int prompt_audio_tokens = 0;
    std::optional<std::chrono::steady_clock::time_point> first_token_time;
    std::optional<std::chrono::steady_clock::time_point> last_token_time;
    int decode_token_count = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// Domain Exceptions (Layer 2 raises these; Layer 1 maps them to HTTP errors)
// ─────────────────────────────────────────────────────────────────────────────

enum class GenAIErrorCode {
    MODEL_NOT_FOUND,
    CONTEXT_LENGTH_EXCEEDED,
    UNSUPPORTED_MODALITY,
    MEDIA_TOO_LARGE,
    INVALID_MEDIA,
    AUDIO_DURATION_EXCEEDED,
    TOOL_RESPONSE_TIMEOUT,
    INFERENCE_FAILED,
    INSUFFICIENT_MEMORY,
    HARDWARE_UNAVAILABLE,
    INVALID_REQUEST,
    INTERNAL_ERROR,
    // Split out of INFERENCE_FAILED: upstream tool-call output failed to parse.
    TOOL_CALL_PARSE_FAILED,
    // Split out of INVALID_REQUEST: lease/resumption conflicts (same response
    // already has a different active operation).
    REQUEST_CONFLICT,
    // Split out of TOOL_RESPONSE_TIMEOUT: the referenced response/operation
    // does not exist (as opposed to timing out waiting on it).
    RESPONSE_NOT_FOUND,
    // Backend does not implement an optional capability.
    NOT_IMPLEMENTED,
    // Split out of INTERNAL_ERROR: the request was cancelled mid-flight
    // (client cancel call, not a backend/scheduler fault).
    REQUEST_CANCELLED
};

struct GenAIException : std::exception {
    GenAIErrorCode code;
    std::string message;
    std::optional<std::string> param;
    json detail = json::object();

    GenAIException(GenAIErrorCode code, std::string message,
                    std::optional<std::string> param = std::nullopt,
                    json detail = json::object())
        : code(code), message(std::move(message)),
          param(std::move(param)), detail(std::move(detail)) {}

    const char* what() const noexcept override {
        return message.c_str();
    }
};

// ─────────────────────────────────────────────────────────────────────────────
// Request DTO (parsed from HTTP body by Layer 1, passed to Layer 2)
// ─────────────────────────────────────────────────────────────────────────────

struct CreateChatCompletionRequest {
    std::string model;
    json messages;                              // Raw JSON array of messages
    bool stream = false;
    std::optional<int> max_completion_tokens;
    std::optional<float> temperature;
    std::optional<float> top_p;
    std::optional<int> top_k;
    std::optional<float> frequency_penalty;
    std::optional<float> presence_penalty;
    std::optional<float> repetition_penalty;
    std::optional<json> tools;
    std::optional<std::string> user;

    // ── Scheduling priority ───────────────────────────────────────────────────
    // Native SDK-level priority, baked into the replica at model-load time
    // (not a per-turn override). Defaults to NORMAL.
    qai_forge::RuntimePriority priority = qai_forge::RuntimePriority::NORMAL;

    // ── Reasoning model parameters ────────────────────────────────────────────
    // reasoning_effort: "none"/"minimal"/"low"/"medium"/"high"/"xhigh"/"max"
    // Controls the thinking budget via ReasoningBudgetCalculator.
    // When absent, defaults to "medium" for models that support thinking.
    std::optional<std::string> reasoning_effort;

    // ── OIP raw prompt mode ───────────────────────────────────────────────────
    // Set by InferController when the OIP /generate request uses "text_input"
    // (raw pre-formatted prompt) instead of "messages" (server applies template).
    // When set, ChatOrchestratorImpl::buildContextPrompt() returns this string
    // directly without applying the chat template.
    std::optional<std::string> raw_prompt;

    // ── OIP raw image bytes ───────────────────────────────────────────────────
    // Set by InferController::buildChatRequest from OipGenerateRequest::images
    // (already resolved from multipart/base64/images_shm — see
    // InferController::resolveShmImageRefs). Compressed image bytes (e.g. JPEG),
    // already in memory. GenieOrchestrator::preprocessImagesToBuffers feeds
    // these straight to ImageUtils::preprocessImage(), bypassing the
    // URL/base64-string parsing that `messages[].content[].image_url` goes
    // through — this is what makes the images_shm extension zero-copy on the
    // server side instead of just avoiding the HTTP body transfer.
    std::vector<std::vector<uint8_t>> raw_images;

    static CreateChatCompletionRequest from_json(const json& j) {
        CreateChatCompletionRequest req;
        req.model = j.at("model").get<std::string>();
        req.messages = j.at("messages");
        req.stream = j.value("stream", false);
        if (j.contains("max_completion_tokens") && !j["max_completion_tokens"].is_null())
            req.max_completion_tokens = j["max_completion_tokens"].get<int>();
        if (j.contains("temperature") && !j["temperature"].is_null())
            req.temperature = j["temperature"].get<float>();
        if (j.contains("top_p") && !j["top_p"].is_null())
            req.top_p = j["top_p"].get<float>();
        if (j.contains("top_k") && !j["top_k"].is_null())
            req.top_k = j["top_k"].get<int>();
        if (j.contains("frequency_penalty") && !j["frequency_penalty"].is_null())
            req.frequency_penalty = j["frequency_penalty"].get<float>();
        if (j.contains("presence_penalty") && !j["presence_penalty"].is_null())
            req.presence_penalty = j["presence_penalty"].get<float>();
        if (j.contains("repetition_penalty") && !j["repetition_penalty"].is_null())
            req.repetition_penalty = j["repetition_penalty"].get<float>();
        if (j.contains("tools") && !j["tools"].is_null())
            req.tools = j["tools"];
        if (j.contains("user") && !j["user"].is_null())
            req.user = j["user"].get<std::string>();
        if (j.contains("reasoning_effort") && !j["reasoning_effort"].is_null())
            req.reasoning_effort = j["reasoning_effort"].get<std::string>();
        if (j.contains("priority") && !j["priority"].is_null() && j["priority"].is_string())
            req.priority = qai_forge::runtimePriorityFromString(j["priority"].get<std::string>());
        return req;
    }
};
