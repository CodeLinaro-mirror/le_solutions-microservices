// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// GenieOrchestrator — Genie-specific generative orchestrator implementation.
// Implements qai_forge::IGenerativeOrchestrator for the Qualcomm GenIE SDK
// backend. See internal/qai_forge/orchestration/GenieOrchestrator.h for the
// pipeline overview (prepare/execute/postTurn).

#include "qai_forge/orchestration/GenieOrchestrator.h"
#include "qai_forge/backend/GenIEBackend.h"
#include "qai_forge/reasoning/ReasoningRouter.h"
#include "qai_forge/reasoning/ReasoningBudgetCalculator.h"
#include "qai_forge/adapters/ModelAdapterFactory.h"
#include "qai_forge/adapters/ToolCallJsonUtils.h"
#include "qai_forge/managers/MetricsManager.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/session/ConversationSession.h"
#include "qai_forge/utils/ImageUtils.h"
#include "qai_forge/utils/Logger.h"
#include "qai_forge/utils/TokenEstimation.h"
#include "genai-engine.hpp"  // kGenieContextExceededMarker

#include "minja/minja.hpp"
#include "minja/chat-template.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <regex>
#include <sstream>
#include <chrono>
#include <iomanip>
#include <random>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr int DEFAULT_MAX_OUTPUT_TOKENS    = 512;
constexpr int MAX_COMPLETION_SAFETY_MARGIN = 64;

std::string getStringOrDefault(const json& obj,
                                const std::string& key,
                                const std::string& def = "") {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null()) {
        return def;
    }
    const json& val = obj[key];
    return val.is_string() ? val.get<std::string>() : def;
}

bool currentTurnHasToolResponse(const json& messages) {
    if (!messages.is_array()) {
        return false;
    }
    for (const auto& msg : messages) {
        if (msg.is_object() && getStringOrDefault(msg, "role", "") == "tool") {
            return true;
        }
    }
    return false;
}

std::string generateEventId() {
    static std::mt19937_64 rng(std::random_device{}());
    std::ostringstream oss;
    oss << "evt-" << std::hex << rng();
    return oss.str();
}

// With KV reuse the session keeps its KV for the next turn (Genie matches the
// next prompt against it), so reset only after a failed turn, when the KV
// state is unknown. Without reuse, reset after every turn.
void resetKvUnlessReused(qai_forge::IGenerativeBackend& backend,
                         const std::string& session_id,
                         bool failed) {
    const auto* genie_backend = dynamic_cast<const GenIEBackend*>(&backend);
    if (failed || !genie_backend || !genie_backend->kvReuseEnabled()) {
        backend.resetKvAsync(session_id);
    }
}

json canonicalConversationMessages(const json& messages) {
    json canonical = json::array();
    if (!messages.is_array()) {
        return canonical;
    }
    for (const auto& message : messages) {
        if (!message.is_object() || message.value("role", "") == "system") {
            continue;
        }
        json clean = json::object();
        for (const auto& item : message.items()) {
            if (item.key().empty() || item.key().front() != '_') {
                clean[item.key()] = item.value();
            }
        }
        canonical.push_back(std::move(clean));
    }
    return canonical;
}

std::string canonicalPrefixDigest(const json& messages, std::size_t boundary) {
    if (!messages.is_array() || boundary > messages.size()) {
        return {};
    }
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t index = 0; index < boundary; ++index) {
        const std::string serialized = messages[index].dump();
        for (const unsigned char value : serialized) {
            hash ^= value;
            hash *= 1099511628211ULL;
        }
        hash ^= static_cast<unsigned char>('\n');
        hash *= 1099511628211ULL;
    }
    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << hash;
    return stream.str();
}

bool memoryMatchesTranscript(const qai_forge::ConversationMemorySnapshot& memory,
                             const json& messages) {
    if (memory.canonical_boundary == 0) {
        return true;
    }
    return memory.canonical_boundary <= messages.size() &&
           !memory.transcript_digest.empty() &&
           memory.transcript_digest == canonicalPrefixDigest(
               messages, memory.canonical_boundary);
}

std::string messageText(const json& message) {
    auto content = message.find("content");
    if (content == message.end() || content->is_null()) {
        return {};
    }
    if (content->is_string()) {
        return content->get<std::string>();
    }
    if (!content->is_array()) {
        return content->dump();
    }

    std::ostringstream text;
    for (const auto& part : *content) {
        if (part.is_string()) {
            text << part.get<std::string>();
        } else if (part.is_object() && part.contains("text") &&
                   part["text"].is_string()) {
            text << part["text"].get<std::string>();
        }
    }
    return text.str();
}

std::vector<std::vector<uint8_t>> preprocessImagesToBuffers(
    const json& messages,
    const std::vector<std::vector<uint8_t>>& raw_images,
    const std::string& model_id) {
    VisionPreprocessConfig vision_cfg = VisionPreprocessConfig::defaults();
    auto opt_preprocess =
        ModelConfigManager::getInstance().getVisionPreprocessing(model_id);
    if (opt_preprocess.has_value() && !opt_preprocess->is_null()) {
        vision_cfg = VisionPreprocessConfig::fromJson(*opt_preprocess);
    }

    std::vector<std::string> image_urls;
    for (const auto& msg : messages) {
        if (!msg.is_object()) {
            continue;
        }
        const auto& content = msg.value("content", json{});
        if (!content.is_array()) {
            continue;
        }
        for (const auto& part : content) {
            if (!part.is_object()) {
                continue;
            }
            std::string type = part.value("type", "");
            if (type != "image_url" && type != "input_image") {
                continue;
            }

            auto img = part.value("image_url", json::object());
            if (img.is_string()) {
                std::string url = img.get<std::string>();
                if (!url.empty()) {
                    image_urls.push_back(url);
                }
                continue;
            }
            if (img.is_object()) {
                std::string url = img.value("url", "");
                if (!url.empty()) {
                    image_urls.push_back(url);
                }
                continue;
            }
        }
    }

    std::vector<std::vector<uint8_t>> buffers;
    for (size_t i = 0; i < image_urls.size(); ++i) {
        try {
            buffers.push_back(ImageUtils::preprocessImageToBuffer(
                image_urls[i],
                vision_cfg,
                model_id));
            LOG_INFO("[GenieOrchestrator] Preprocessed VLM image "
                     << (i + 1) << "/" << image_urls.size()
                     << ": model=" << model_id
                     << " bytes=" << buffers.back().size());
        } catch (const GenAIException&) {
            throw;
        } catch (const std::exception& e) {
            throw GenAIException(
                GenAIErrorCode::INVALID_REQUEST,
                std::string("Failed to preprocess image ") +
                    std::to_string(i + 1) + ": " + e.what());
        }
    }

    // Raw compressed bytes already resolved to memory by the caller (OIP
    // /generate's images/images_shm — see InferController::buildChatRequest).
    for (size_t i = 0; i < raw_images.size(); ++i) {
        try {
            buffers.push_back(
                ImageUtils::preprocessImage(raw_images[i], vision_cfg, model_id)
                    .toBytes());
            LOG_INFO("[GenieOrchestrator] Preprocessed raw VLM image "
                     << (i + 1) << "/" << raw_images.size()
                     << ": model=" << model_id
                     << " bytes=" << buffers.back().size());
        } catch (const GenAIException&) {
            throw;
        } catch (const std::exception& e) {
            throw GenAIException(
                GenAIErrorCode::INVALID_REQUEST,
                std::string("Failed to preprocess raw image ") +
                    std::to_string(i + 1) + ": " + e.what());
        }
    }

    return buffers;
}

// Build a chat-template-formatted prompt for a single user message. Used
// only by generateSummary()/extractFacts() during postTurnProcessing().
std::string buildSingleTurnPrompt(
    const std::string& user_content,
    const std::string& model_id)
{
    auto& config_mgr = ModelConfigManager::getInstance();
    json chat_template = config_mgr.getChatTemplate(model_id);

    std::string system_prefix    = chat_template.value("system_prefix",    "<|system|>\n");
    std::string system_suffix    = chat_template.value("system_suffix",    "\n");
    std::string user_prefix      = chat_template.value("user_prefix",      "<|user|>\n");
    std::string user_suffix      = chat_template.value("user_suffix",      "\n");
    std::string assistant_prefix = chat_template.value("assistant_prefix", "<|assistant|>\n");

    std::ostringstream oss;
    oss << system_prefix
        << "You are a helpful assistant."
        << system_suffix
        << user_prefix
        << user_content
        << user_suffix
        << assistant_prefix;
    return oss.str();
}

// ─────────────────────────────────────────────────────────────────────────────
// Jinja-path message transforms (buildContextPrompt() only) — convert
// messages into the shape the model's own Jinja chat template expects.
// ─────────────────────────────────────────────────────────────────────────────

// Historical assistant tool_calls are stored with function.arguments as a
// JSON-encoded STRING (see e.g. GemmaAdapter::parseToolCalls(), which does
// `function["arguments"] = fc_call.value("arguments", json::object()).dump();`
// to match the client-facing OpenAI response shape). Standard HF chat
// templates — this one included, confirmed by direct inspection of the real
// bundle's tokenizer_config.json chat_template — require `arguments` to
// already be a parsed JSON object/mapping: feeding a string either throws
// via the template's own raise_exception(), or (with minja's tool-call
// polyfills disabled, as buildContextPrompt() does — see there for why)
// is passed through verbatim as an unusable string. Re-parse defensively.
json normalizeForJinja(const json& msg) {
    json out = msg;
    if (out.contains("tool_calls") && out["tool_calls"].is_array()) {
        for (auto& tool_call : out["tool_calls"]) {
            if (!tool_call.is_object() || !tool_call.contains("function")) continue;
            auto& function = tool_call["function"];
            if (function.contains("arguments") && function["arguments"].is_string()) {
                try {
                    function["arguments"] = json::parse(function["arguments"].get<std::string>());
                } catch (const std::exception& e) {
                    LOG_WARN("[GenieOrchestrator] Jinja path: failed to re-parse tool_call "
                             "arguments as JSON, using empty object: " << e.what());
                    function["arguments"] = json::object();
                }
            }
        }
    }
    return out;
}

// Injects `raw_images_count` structured `{"type":"image"}` content parts into
// the first role=="user" message of `messages` — the current turn's OIP
// raw_images/images_shm carry image bytes outside of `messages` entirely, so
// there is no image_url content part to mark their position. Mirrors the
// legacy path's "inject one marker pair into the current turn's text"
// behavior (see Qwen3Adapter::preprocessVision()), but with a structured
// content part instead of a literal vision_start/vision_end string splice —
// this template hardcodes a single `<|image|>` token per {"type":"image"}
// part, independent of the tokenizer_config vision_start/vision_end fields
// the legacy path reads. Pre-existing image_url content parts already in
// `messages` are left untouched — the template understands them natively.
json injectVisionParts(json messages, int raw_images_count) {
    if (raw_images_count <= 0 || !messages.is_array()) {
        return messages;
    }
    for (auto& msg : messages) {
        if (getStringOrDefault(msg, "role", "") != "user") continue;

        json parts = json::array();
        for (int i = 0; i < raw_images_count; ++i) {
            parts.push_back({{"type", "image"}});
        }
        if (msg.contains("content") && msg["content"].is_array()) {
            for (const auto& part : msg["content"]) parts.push_back(part);
        } else {
            std::string text = messageText(msg);
            if (!text.empty()) parts.push_back({{"type", "text"}, {"text", text}});
        }
        msg["content"] = std::move(parts);
        break;
    }
    return messages;
}

} // namespace

// GenieOrchestrator::PreparedState — concrete opaque prepared-state
// subclass. Holds the final prompt, generation parameters, and the "before"
// memory snapshot + conversation messages carried forward for postTurn()
// to consume.
struct GenieOrchestrator::PreparedState : qai_forge::PreparedGenerationState {
    std::string final_prompt;

    int max_tokens = DEFAULT_MAX_OUTPUT_TOKENS;
    float temperature = 1.0f;
    float top_p = 1.0f;
    int top_k = 40;
    float presence_penalty = 0.0f;
    float frequency_penalty = 0.0f;
    bool streaming = false;
    bool use_reasoning = false;
    int thinking_budget = 0;
    std::string thinking_start_tag = "<think>";
    std::string thinking_end_tag = "</think>";

    std::vector<std::vector<uint8_t>> vision_buffers;
    std::optional<float> preprocessing_time_ms;

    json tools = json::array();

    // "Before" memory snapshot this prepare() call was given — carried
    // forward so postTurn() can rehydrate the same ConversationSession
    // state it started from.
    qai_forge::ConversationMemorySnapshot input_memory;
    bool uses_private_memory = false;

    // Full conversation transcript for this turn (canonicalized when
    // private memory is in use), appended to the rehydrated session by
    // postTurn() before adding the assistant's response.
    json conversation_messages = json::array();

    std::optional<float> preprocessingTimeMs() const override {
        return preprocessing_time_ms;
    }
};

// ─────────────────────────────────────────────────────────────────────────────
GenieOrchestrator::GenieOrchestrator() = default;

// ─────────────────────────────────────────────────────────────────────────────
// validateRequest
// ─────────────────────────────────────────────────────────────────────────────
void GenieOrchestrator::validateRequest(
    const CreateChatCompletionRequest& request) const {
    auto& config_mgr = ModelConfigManager::getInstance();
    if (!config_mgr.validateModel(request.model)) {
        throw GenAIException(
            GenAIErrorCode::MODEL_NOT_FOUND,
            "Model '" + request.model + "' not found. Check the model registry for available models.");
    }
    if (request.messages.empty() || !request.messages.is_array()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "messages array is required and must not be empty.");
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// buildContextPrompt — Slot-based prompt assembly
//
// Slot 1: System block (caller's system prompt)
// Slot 1.5: Budget info (reasoning budget notification, if applicable)
// Slot 2: Tool instructions (injected by model adapter)
// Slot 3: Episodic summary (rolling summary of prior history)
// Slot 4: History queue (recent turns, oldest-first)
// Slot 5: Current turn (new user/tool messages)
// ─────────────────────────────────────────────────────────────────────────────
// ─────────────────────────────────────────────────────────────────────────────
// buildContextPrompt — renders the model's own Jinja chat template
//
// Folds Slot 1 / 1.25 / 1.5 / 2 / 3 (system prompt, tool-continuation
// steering, reasoning budget, facts, summary) into a single leading system message, because
// the real Gemma4 canonical template (and standard HF templates generally)
// only special-cases messages[0] as "the" system turn — any later
// role=="system" message renders as its own separate turn instead of being
// merged, confirmed by direct inspection of the template source.
//
// Slot 1.5 (reasoning budget notification) is rendered as free-text in the
// system message since the Jinja template only exposes a boolean
// `enable_thinking` extra_context variable, not a slot for structured budget
// instructions. The free-text format matches the pre-Jinja behavior to maintain
// consistency with prior model training/tuning.
//
// Slot 4 (session.getHistoryMessages()) and Slot 5 (request.messages, minus
// any system entries) are appended additively — this relies on the same
// non-overlap invariant createJob() already guarantees: getHistoryMessages()
// is empty in stateless mode (the full transcript arrives via
// request.messages) and non-empty in private-memory mode (where
// request.messages is pre-trimmed to system-only), so no "which mode"
// branching is needed here.
//
// Requires the resolved model to have a usable Jinja chat template — throws
// GenAIException if initJinjaIfNeeded() can't compile one, or if rendering
// itself throws. There is no fallback to a different prompt format: a model
// bundle without a working Jinja chat_template is a configuration problem
// that should surface as a clear request failure, not silently produce a
// differently-shaped prompt.
// ─────────────────────────────────────────────────────────────────────────────
std::string GenieOrchestrator::buildContextPrompt(const ConversationSession& session,
                                                    const CreateChatCompletionRequest& request,
                                                    int thinking_budget,
                                                    int answer_budget,
                                                    bool has_tool_response) const {
    if (!initJinjaIfNeeded(request.model)) {
        json legacy_chat_template = ModelConfigManager::getInstance().getChatTemplate(request.model);
        if (!legacy_chat_template.empty()) {
            return buildLegacyPrompt(session, request, legacy_chat_template,
                                      thinking_budget, answer_budget, has_tool_response);
        }
        throw GenAIException(
            GenAIErrorCode::INFERENCE_FAILED,
            "Model " + request.model + " has no usable Jinja chat template "
            "(missing tokenizer_config.json chat_template, or it failed to "
            "compile) and no legacy chat_template config either");
    }

    // answer_budget has no equivalent in this template (see the free-text
    // budget notice note above) — only thinking_budget feeds enable_thinking.
    (void)answer_budget;
    json tools = request.tools.value_or(json::array());

    // ── Slot 1: System block (caller's system prompt) ──────────────────────────
    std::string user_system;
    for (const auto& msg : request.messages) {
        if (getStringOrDefault(msg, "role", "") == "system") {
            user_system = messageText(msg);
            break;
        }
    }

    std::ostringstream sys;
    bool sys_has_content = false;
    auto append_sys = [&](const std::string& text) {
        if (text.empty()) return;
        if (sys_has_content) sys << "\n\n";
        sys << text;
        sys_has_content = true;
    };
    append_sys(user_system);
    // ── Slot 1.5: Budget info (reasoning budget notification) ─────────────────
    if (thinking_budget > 0 && answer_budget > 0) {
        std::ostringstream budget_msg;
        budget_msg << "[Reasoning Budget]: Use at most " << thinking_budget
                   << " tokens for internal thinking and reserve " << answer_budget
                   << " tokens for the final answer. Stop thinking when the "
                   << "thinking budget is used. Do not mention this budget in "
                   << "the final answer.";
        append_sys(budget_msg.str());
    }
    // ── Slot 2: Tool instructions (tool-result continuation steering) ─────────
    if (!tools.empty() && tools.is_array() && has_tool_response) {
        append_sys(
            "[Tool Result Received]: You already have the result of your "
            "tool call above. Use it to answer the user's question in "
            "plain natural language now. Do NOT output another JSON tool "
            "call unless you genuinely need to call a different tool to "
            "fully answer the question.");
    }
    // ── Slot 3: Episodic summary (facts + rolling summary of prior history) ───
    std::string facts_text = session.formatFacts();
    if (!facts_text.empty()) {
        append_sys("[Key facts from prior conversation]:\n" + facts_text);
    }
    if (!session.summary_content.empty()) {
        append_sys("[Summary of previous conversation]: " + session.summary_content);
    }

    json messages = json::array();
    if (sys_has_content) {
        messages.push_back({{"role", "system"}, {"content", sys.str()}});
    }

    // ── Slot 4: history queue ────────────────────────────────────────────────
    for (const auto& msg : session.getHistoryMessages()) {
        messages.push_back(normalizeForJinja(msg));
    }

    // ── Slot 5: current turn ────────────────────────────────────────────────
    json current_turn = json::array();
    for (const auto& msg : request.messages) {
        if (getStringOrDefault(msg, "role", "") == "system") continue;
        current_turn.push_back(msg);
    }
    current_turn = injectVisionParts(std::move(current_turn),
                                      static_cast<int>(request.raw_images.size()));
    for (const auto& msg : current_turn) {
        messages.push_back(normalizeForJinja(msg));
    }

    // ── Render ───────────────────────────────────────────────────────────────
    minja::chat_template_inputs inputs;
    inputs.messages = std::move(messages);
    inputs.tools = tools;
    inputs.add_generation_prompt = true;
    inputs.extra_context = json::object();
    inputs.extra_context["enable_thinking"] = (thinking_budget > 0);

    // Disable only the three tool-related polyfills. minja's capability probe
    // (run once in the chat_template constructor) misdetects this template as
    // "doesn't natively support tool calls", because it renders arguments as
    // bare, unquoted `key:value` pairs — a syntax the probe's pattern list
    // (JSON-quoted keys / `<parameter=X>` XML style) doesn't recognize. With
    // default polyfills, minja silently replaces ANY message containing
    // tool_calls with a generic JSON dump instead of the template's real
    // `<|tool_call>call:NAME{...}<tool_call|>` macro output — without
    // throwing, so a try/catch fallback would not catch this. Confirmed via a
    // standalone repro against the real template before writing this code.
    // The other polyfills (system-role, tool-declarations, typed-content) are
    // independently confirmed correct for this template and left at their
    // defaults so other/future bundles that genuinely need them aren't hurt.
    minja::chat_template_options opts;
    opts.polyfill_tool_calls = false;
    opts.polyfill_object_arguments = false;
    opts.polyfill_tool_responses = false;

    try {
        return chat_template_->apply(inputs, opts);
    } catch (const std::exception& e) {
        throw GenAIException(
            GenAIErrorCode::INFERENCE_FAILED,
            "Jinja prompt rendering failed for model=" + request.model +
                ": " + e.what());
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// buildLegacyPrompt — reduced-capability fallback for bundles that ship only
// the legacy prefix/suffix chat_template (metadata.json/geniex.json's
// "genie"."chat_template"), with no Jinja template available in either the
// embedded tokenizer_config.json or standalone chat_template.jinja form.
//
// Flattens system/history/current-turn messages through the matching
// prefix/suffix strings. For request.raw_images (OIP images/images_shm,
// which carry bytes outside of `messages`), prepends a single
// vision_start/vision_end marker pair to the first non-system,
// non-assistant message — mirroring the now-unused
// Qwen3Adapter::preprocessVision()'s heuristic that the VLM pipeline only
// needs one occurrence to know where to interleave image tokens, not one
// per image.
//
// Still follows the same slot design as buildContextPrompt() for Slot
// 1 / 1.5 / 2 / 3 (system prompt, reasoning budget notice, tool-result
// continuation steering, facts/summary), folded into the leading system
// block with identical wording/conditions — see buildContextPrompt() above.
//
// Deliberately does NOT attempt tool-call rendering or per-message
// image_url splicing — this exists so bundles with only this legacy format
// aren't completely unusable through /v1/chat/completions and
// /v2/models/{model}/generate, not to match Jinja-path fidelity.
// ─────────────────────────────────────────────────────────────────────────────
std::string GenieOrchestrator::buildLegacyPrompt(const ConversationSession& session,
                                                   const CreateChatCompletionRequest& request,
                                                   const json& chat_template,
                                                   int thinking_budget,
                                                   int answer_budget,
                                                   bool has_tool_response) const {
    std::string system_prefix    = chat_template.value("system_prefix",    "<|system|>\n");
    std::string system_suffix    = chat_template.value("system_suffix",    "\n");
    std::string user_prefix      = chat_template.value("user_prefix",      "<|user|>\n");
    std::string user_suffix      = chat_template.value("user_suffix",      "\n");
    std::string assistant_prefix = chat_template.value("assistant_prefix", "<|assistant|>\n");
    std::string assistant_suffix = chat_template.value("assistant_suffix", "\n");
    std::string vision_start     = chat_template.value("vision_start", "");
    std::string vision_end       = chat_template.value("vision_end", "");
    json tools = request.tools.value_or(json::array());

    // ── Slot 1: System block (caller's system prompt) ──────────────────────────
    std::string user_system;
    for (const auto& msg : request.messages) {
        if (getStringOrDefault(msg, "role", "") == "system") {
            user_system = messageText(msg);
            break;
        }
    }
    std::ostringstream sys;
    bool sys_has_content = false;
    auto append_sys = [&](const std::string& text) {
        if (text.empty()) return;
        if (sys_has_content) sys << "\n\n";
        sys << text;
        sys_has_content = true;
    };
    append_sys(user_system);
    // ── Slot 1.5: Budget info (reasoning budget notification) ─────────────────
    if (thinking_budget > 0 && answer_budget > 0) {
        std::ostringstream budget_msg;
        budget_msg << "[Reasoning Budget]: Use at most " << thinking_budget
                   << " tokens for internal thinking and reserve " << answer_budget
                   << " tokens for the final answer. Stop thinking when the "
                   << "thinking budget is used. Do not mention this budget in "
                   << "the final answer.";
        append_sys(budget_msg.str());
    }
    // ── Slot 2: Tool instructions (tool-result continuation steering) ─────────
    if (!tools.empty() && tools.is_array() && has_tool_response) {
        append_sys(
            "[Tool Result Received]: You already have the result of your "
            "tool call above. Use it to answer the user's question in "
            "plain natural language now. Do NOT output another JSON tool "
            "call unless you genuinely need to call a different tool to "
            "fully answer the question.");
    }
    // ── Slot 3: Episodic summary (facts + rolling summary of prior history) ───
    std::string facts_text = session.formatFacts();
    if (!facts_text.empty()) {
        append_sys("[Key facts from prior conversation]:\n" + facts_text);
    }
    if (!session.summary_content.empty()) {
        append_sys("[Summary of previous conversation]: " + session.summary_content);
    }

    std::ostringstream oss;
    if (sys_has_content) {
        oss << system_prefix << sys.str() << system_suffix;
    }

    auto append_turn = [&](const std::string& role, const std::string& text) {
        if (role == "assistant") {
            oss << assistant_prefix << text << assistant_suffix;
        } else {
            // No dedicated slot for role=="tool" in this reduced format —
            // folded into a user turn like everything else that isn't the
            // assistant's own output.
            oss << user_prefix << text << user_suffix;
        }
    };

    // ── Slot 4: history queue ────────────────────────────────────────────────
    for (const auto& msg : session.getHistoryMessages()) {
        append_turn(getStringOrDefault(msg, "role", "user"), messageText(msg));
    }

    // ── Slot 5: current turn ────────────────────────────────────────────────
    bool needs_vision_marker = !request.raw_images.empty();
    for (const auto& msg : request.messages) {
        std::string role = getStringOrDefault(msg, "role", "");
        if (role == "system") continue;
        std::string text = messageText(msg);
        if (needs_vision_marker && role != "assistant") {
            text = vision_start + vision_end + text;
            needs_vision_marker = false;
        }
        append_turn(role, text);
    }

    oss << assistant_prefix;
    return oss.str();
}

bool GenieOrchestrator::initJinjaIfNeeded(const std::string& model_id) const {
    std::lock_guard<std::mutex> lock(jinja_mutex_);
    if (jinja_initialized_) {
        return chat_template_ != nullptr;
    }
    jinja_initialized_ = true;

    const auto config = ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!config || config->jinja_chat_template.empty()) {
        return false;
    }

    jinja_template_ = config->jinja_chat_template;
    try {
        // bos_token is passed as the real token string (e.g. "<bos>"), not
        // empty — unlike LiteRTLMOrchestrator's usage, this template renders
        // `{{ bos_token }}` literally at the very top, and the GenIE SDK
        // expects that literal text in the prompt string (confirmed against
        // the real bundle's sample_prompt.txt golden reference, which starts
        // with "<bos>" text).
        chat_template_ = std::make_unique<minja::chat_template>(
            jinja_template_, /*bos_token=*/config->jinja_bos_token, /*eos_token=*/"");
    } catch (const std::exception& e) {
        LOG_WARN("[GenieOrchestrator] Failed to compile minja chat template for "
                 << model_id << ": " << e.what());
        chat_template_.reset();
        return false;
    }
    return true;
}

// prepare() builds the final prompt, computes the reasoning budget,
// preprocesses VLM images, and stashes everything an orchestrator needs
// into a PreparedState for execute()/postTurn().
std::unique_ptr<qai_forge::PreparedGenerationState> GenieOrchestrator::prepare(
    const CreateChatCompletionRequest& request_in,
    const qai_forge::ConversationMemorySnapshot& memory,
    const std::string& session_id) const {
    CreateChatCompletionRequest request = request_in;
    validateRequest(request);

    ConversationSession session(session_id);
    auto& config_manager = ModelConfigManager::getInstance();
    const bool is_vlm = config_manager.supportsVision(request.model);
    // VLM turns never use private per-turn memory — treat non-VLM turns as
    // private-memory candidates; OrchestratorAdapter only calls postTurn()
    // afterward when the caller actually opted into a memory turn, so this
    // flag purely controls whether this prepare() call bothers rehydrating/
    // canonicalizing the transcript.
    const bool uses_private_memory = !is_vlm;

    json complete_messages = json::array();
    if (request.messages.is_array()) {
        for (const auto& message : request.messages) {
            if (message.is_object()) {
                complete_messages.push_back(message);
            }
        }
    }

    qai_forge::ConversationMemorySnapshot input_memory = memory;

    json post_turn_messages = complete_messages;
    CreateChatCompletionRequest prompt_request = request;
    const bool has_tool_response =
        currentTurnHasToolResponse(complete_messages);
    if (uses_private_memory) {
        post_turn_messages = canonicalConversationMessages(complete_messages);
        if (!memoryMatchesTranscript(input_memory, post_turn_messages)) {
            LOG_WARN("[GenieOrchestrator] Ignoring incompatible conversation memory: model="
                     << request.model << " session=" << session_id);
            input_memory = qai_forge::ConversationMemorySnapshot{};
        }
        session.summary_content = input_memory.summary_content;
        session.summary_token_count = input_memory.summary_token_count;
        session.facts = input_memory.facts;
        session.evicted_message_count = input_memory.canonical_boundary;
        for (const auto& message : post_turn_messages) {
            session.addMessage(message);
        }
        prompt_request.messages = json::array();
        for (const auto& message : complete_messages) {
            if (message.value("role", "") == "system") {
                prompt_request.messages.push_back(message);
            }
        }
    }

    const int context_size = config_manager.getContextSize(request.model);
    bool use_reasoning =
        !is_vlm && config_manager.supportsThinking(request.model);
    int thinking_budget = 0;
    int answer_budget = 0;
    int max_tokens = request.max_completion_tokens.value_or(
        std::min(DEFAULT_MAX_OUTPUT_TOKENS, context_size / 2));

    if (use_reasoning) {
        const std::string preliminary_prompt =
            buildContextPrompt(session, prompt_request, 0, 0, has_tool_response);
        const std::string effort =
            request.reasoning_effort.value_or("medium");
        const ReasoningBudgetResult budget =
            ReasoningBudgetCalculator::compute(
                preliminary_prompt,
                context_size,
                effort,
                request.max_completion_tokens);
        if (budget.context_too_small) {
            throw GenAIException(
                GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED,
                "Context window is too small for this request. Reduce the "
                "conversation history or use a model with a larger context window.");
        }
        if (budget.suppress_thinking) {
            use_reasoning = false;
        } else {
            thinking_budget = budget.thinking_budget;
            answer_budget = budget.answer_budget;
            max_tokens = budget.thinking_budget + budget.answer_budget;
        }
    }

    auto prepared = std::make_unique<PreparedState>();
    prepared->final_prompt = buildContextPrompt(
        session,
        prompt_request,
        thinking_budget,
        answer_budget,
        has_tool_response);
    prepared->max_tokens = max_tokens;
    prepared->temperature = request.temperature.value_or(1.0f);
    prepared->top_p = request.top_p.value_or(1.0f);
    prepared->top_k = request.top_k.value_or(40);
    prepared->presence_penalty = request.presence_penalty.value_or(0.0f);
    prepared->frequency_penalty = request.frequency_penalty.value_or(0.0f);
    prepared->streaming = false; // overridden per-call in execute() via info.streaming
    prepared->use_reasoning = use_reasoning;
    prepared->thinking_budget = thinking_budget;
    const auto model_config = config_manager.getModelConfig(request.model);
    if (model_config) {
        prepared->thinking_start_tag = model_config->thinking_start_tag;
        prepared->thinking_end_tag = model_config->thinking_end_tag;
    }
    prepared->tools = request.tools.value_or(json::array());
    prepared->input_memory = std::move(input_memory);
    prepared->uses_private_memory = uses_private_memory;
    if (is_vlm) {
        const auto preprocess_start = MetricsManager::now();
        prepared->vision_buffers =
            preprocessImagesToBuffers(request.messages, request.raw_images, request.model);
        prepared->preprocessing_time_ms = MetricsManager::elapsedMs(preprocess_start);
    }
    prepared->conversation_messages = std::move(post_turn_messages);

    return prepared;
}

// ─────────────────────────────────────────────────────────────────────────────
// execute()
// ─────────────────────────────────────────────────────────────────────────────
StandardResponse GenieOrchestrator::execute(
    const qai_forge::GenerationJobInfo& info,
    qai_forge::PreparedGenerationState& prepared_base,
    qai_forge::IGenerativeBackend& backend,
    std::function<void(const StreamChunk&)> on_token) const {
    auto* prepared = dynamic_cast<PreparedState*>(&prepared_base);
    if (!prepared) {
        throw std::runtime_error(
            "GenieOrchestrator received a prepared state it did not create");
    }
    if (info.streaming) {
        return executeStreamingPrepared(info, *prepared, backend, on_token);
    }
    return executeBlockingPrepared(info, *prepared, backend);
}

StandardResponse GenieOrchestrator::executeBlockingPrepared(
    const qai_forge::GenerationJobInfo& info,
    PreparedState& prepared,
    qai_forge::IGenerativeBackend& backend) const {
    const bool is_vlm = backend.capabilities().supports_vision;
    const std::string event_id = generateEventId();
    std::string full_response;
    std::string finish_reason = "stop";
    bool had_error = false;
    std::string error_msg;

    if (is_vlm) {
        LOG_INFO("[GenieOrchestrator] Blocking VLM execution: model="
                 << info.model_id
                 << " session=" << info.session_id
                 << " images=" << prepared.vision_buffers.size());
        backend.generateVlm(
            event_id,
            info.session_id,
            prepared.final_prompt,
            prepared.vision_buffers,
            false,
            prepared.max_tokens,
            prepared.temperature,
            prepared.top_p,
            prepared.top_k,
            prepared.presence_penalty,
            prepared.frequency_penalty,
            [&full_response](const IPCTokenEvent& token) {
                full_response += token.content;
            },
            [&finish_reason](const IPCDoneEvent& done) {
                finish_reason = done.finish_reason;
            },
            [&had_error, &error_msg](const IPCErrorEvent& err) {
                had_error = true;
                error_msg = err.message;
            });
    } else {
        backend.generate(
            event_id,
            info.session_id,
            prepared.final_prompt,
            false,
            prepared.max_tokens,
            prepared.temperature,
            prepared.top_p,
            prepared.top_k,
            prepared.presence_penalty,
            prepared.frequency_penalty,
            prepared.use_reasoning,
            [&full_response](const IPCTokenEvent& token) {
                full_response += token.content;
            },
            [&finish_reason](const IPCDoneEvent& done) {
                finish_reason = done.finish_reason;
            },
            [&had_error, &error_msg](const IPCErrorEvent& err) {
                had_error = true;
                error_msg = err.message;
            });
    }

    // ── Eager background KV reset ─────────────────────────────────────────────
    resetKvUnlessReused(backend, info.session_id, had_error);

    if (had_error) {
        if (error_msg == kGenieContextExceededMarker) {
            const int context_size =
                ModelConfigManager::getInstance().getContextSize(info.model_id);
            LOG_ERROR("[GenieOrchestrator] Blocking inference hit context "
                      "limit: model=" << info.model_id
                      << " session=" << info.session_id
                      << " context_size=" << context_size);
            throw GenAIException(
                GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED,
                "The conversation has exceeded this model's " +
                    std::to_string(context_size) + "-token context window. "
                    "Reduce the conversation history or start a new "
                    "conversation.");
        }
        LOG_ERROR("[GenieOrchestrator] Blocking inference failed: model="
                  << info.model_id << " session=" << info.session_id
                  << " message=\"" << error_msg << "\"");
        throw GenAIException(GenAIErrorCode::INFERENCE_FAILED, error_msg);
    }

    std::string thinking_content;
    std::string answer_content = full_response;
    int reasoning_token_count = 0;
    if (prepared.use_reasoning) {
        ReasoningRouter router(
            info.session_id,
            info.model_id,
            prepared.thinking_start_tag,
            prepared.thinking_end_tag,
            prepared.thinking_budget);
        std::vector<StreamChunk> discard_chunks;
        router.route(full_response, discard_chunks);
        thinking_content = router.getThinkingContent();
        answer_content = router.getAnswerContent();
        reasoning_token_count = router.getThinkingTokenCount();
    }

    json tool_calls = json::array();
    bool attempted_tool_call = false;
    if (prepared.tools.is_array() && !prepared.tools.empty()) {
        const auto& adapter = ModelAdapterFactory::getAdapter(info.model_id);
        const std::string marker = adapter.toolCallStartMarker();
        attempted_tool_call = !marker.empty() &&
            answer_content.find(marker) != std::string::npos;
        tool_calls = adapter.parseToolCalls(answer_content, prepared.tools);

        if (tool_calls.empty() &&
            ToolCallJsonUtils::isEmptyToolCallResponse(answer_content)) {
            answer_content.clear();
        } else if (tool_calls.empty() && attempted_tool_call) {
            LOG_ERROR("[GenieOrchestrator] TOOL_CALL_PARSE_FAILED: model="
                      << info.model_id << " session=" << info.session_id
                      << " raw_response=\"" << answer_content << "\"");
            throw GenAIException(
                GenAIErrorCode::TOOL_CALL_PARSE_FAILED,
                "The model attempted a tool call but produced output that "
                "could not be parsed");
        }
    }

    StandardResponse response;
    response.id = info.response_id;
    response.model = info.model_id;
    response.role = "assistant";
    if (tool_calls.empty()) {
        response.content = answer_content;
    }
    if (!thinking_content.empty()) {
        response.reasoning_content = thinking_content;
    }
    if (!tool_calls.empty()) {
        response.tool_calls = tool_calls;
    }
    response.finish_reason = tool_calls.empty() ? finish_reason : "tool_calls";
    response.prompt_tokens =
        static_cast<int>(prepared.final_prompt.size() / 4);
    int answer_token_estimate = answer_content.empty()
        ? 0 : static_cast<int>(answer_content.size() / 4) + 1;
    response.completion_tokens = answer_token_estimate + reasoning_token_count;
    response.reasoning_tokens = reasoning_token_count;
    response.total_tokens = response.prompt_tokens + response.completion_tokens;
    LOG_INFO("[GenieOrchestrator] Blocking inference completed: model="
             << info.model_id << " session=" << info.session_id
             << " finish_reason=" << response.finish_reason
             << " tool_calls="
             << (response.tool_calls.has_value() ? response.tool_calls.value().size() : 0)
             << " prompt_tokens=" << response.prompt_tokens
             << " completion_tokens=" << response.completion_tokens);
    return response;
}

StandardResponse GenieOrchestrator::executeStreamingPrepared(
    const qai_forge::GenerationJobInfo& info,
    PreparedState& prepared,
    qai_forge::IGenerativeBackend& backend,
    const std::function<void(const StreamChunk&)>& on_token) const {
    const bool is_vlm = backend.capabilities().supports_vision;

    StreamChunk role_chunk;
    role_chunk.id = info.response_id;
    role_chunk.model = info.model_id;
    role_chunk.role = "assistant";
    on_token(role_chunk);

    ReasoningRouter router(
        info.session_id,
        info.model_id,
        prepared.thinking_start_tag,
        prepared.thinking_end_tag,
        prepared.thinking_budget);

    const std::string event_id = generateEventId();
    std::string full_response;
    std::string finish_reason = "stop";
    bool had_error = false;
    std::string error_msg;

    const bool has_tools = prepared.tools.is_array() && !prepared.tools.empty();
    const std::string tool_call_start_marker = has_tools
        ? ModelAdapterFactory::getAdapter(info.model_id).toolCallStartMarker()
        : std::string();
    bool tool_call_suppressed = false;

    if (is_vlm) {
        LOG_INFO("[GenieOrchestrator] Streaming VLM execution: model="
                 << info.model_id
                 << " session=" << info.session_id
                 << " images=" << prepared.vision_buffers.size());
        backend.generateVlm(
            event_id,
            info.session_id,
            prepared.final_prompt,
            prepared.vision_buffers,
            true,
            prepared.max_tokens,
            prepared.temperature,
            prepared.top_p,
            prepared.top_k,
            prepared.presence_penalty,
            prepared.frequency_penalty,
            [&info, &on_token, &full_response, &tool_call_start_marker,
             &tool_call_suppressed]
            (const IPCTokenEvent& token) {
                full_response += token.content;
                if (!tool_call_suppressed && !tool_call_start_marker.empty() &&
                    full_response.find(tool_call_start_marker) != std::string::npos) {
                    tool_call_suppressed = true;
                }
                if (tool_call_suppressed) {
                    return;
                }
                StreamChunk chunk;
                chunk.id = info.response_id;
                chunk.model = info.model_id;
                chunk.content_delta = token.content;
                on_token(chunk);
            },
            [&finish_reason](const IPCDoneEvent& done) {
                finish_reason = done.finish_reason;
            },
            [&had_error, &error_msg](const IPCErrorEvent& err) {
                had_error = true;
                error_msg = err.message;
            });
    } else {
        std::vector<StreamChunk> reasoning_chunks_scratch;
        backend.generate(
            event_id,
            info.session_id,
            prepared.final_prompt,
            true,
            prepared.max_tokens,
            prepared.temperature,
            prepared.top_p,
            prepared.top_k,
            prepared.presence_penalty,
            prepared.frequency_penalty,
            prepared.use_reasoning,
            [&prepared, &router, &info, &on_token, &full_response,
             &tool_call_start_marker, &tool_call_suppressed,
             &reasoning_chunks_scratch]
            (const IPCTokenEvent& token) {
                if (prepared.use_reasoning) {
                    reasoning_chunks_scratch.clear();
                    router.route(token.content, reasoning_chunks_scratch);
                    auto& chunks = reasoning_chunks_scratch;
                    for (auto& chunk : chunks) {
                        if (chunk.content_delta.has_value()) {
                            full_response += chunk.content_delta.value();
                        }
                        if (!tool_call_suppressed && !tool_call_start_marker.empty() &&
                            full_response.find(tool_call_start_marker) != std::string::npos) {
                            tool_call_suppressed = true;
                        }
                        if (tool_call_suppressed) {
                            continue;
                        }
                        chunk.id = info.response_id;
                        chunk.model = info.model_id;
                        on_token(chunk);
                    }
                    return;
                }

                full_response += token.content;
                if (!tool_call_suppressed && !tool_call_start_marker.empty() &&
                    full_response.find(tool_call_start_marker) != std::string::npos) {
                    tool_call_suppressed = true;
                }
                if (tool_call_suppressed) {
                    return;
                }
                StreamChunk chunk;
                chunk.id = info.response_id;
                chunk.model = info.model_id;
                chunk.content_delta = token.content;
                on_token(chunk);
            },
            [&finish_reason](const IPCDoneEvent& done) {
                finish_reason = done.finish_reason;
            },
            [&had_error, &error_msg](const IPCErrorEvent& err) {
                had_error = true;
                error_msg = err.message;
            });
    }

    // ── Eager background KV reset ─────────────────────────────────────────────
    resetKvUnlessReused(backend, info.session_id, had_error);

    if (had_error) {
        if (error_msg == kGenieContextExceededMarker) {
            const int context_size =
                ModelConfigManager::getInstance().getContextSize(info.model_id);
            LOG_ERROR("[GenieOrchestrator] Streaming inference hit context "
                      "limit: model=" << info.model_id
                      << " session=" << info.session_id
                      << " context_size=" << context_size);
            throw GenAIException(
                GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED,
                "The conversation has exceeded this model's " +
                    std::to_string(context_size) + "-token context window. "
                    "Reduce the conversation history or start a new "
                    "conversation.");
        }
        LOG_ERROR("[GenieOrchestrator] Streaming inference failed: model="
                  << info.model_id << " session=" << info.session_id
                  << " message=\"" << error_msg << "\"");
        throw GenAIException(GenAIErrorCode::INFERENCE_FAILED, error_msg);
    }

    std::string thinking_content;
    std::string answer_content = full_response;
    int reasoning_token_count = 0;
    if (prepared.use_reasoning) {
        thinking_content = router.getThinkingContent();
        answer_content = router.getAnswerContent();
        reasoning_token_count = router.getThinkingTokenCount();
    }

    json tool_calls = json::array();
    if (has_tools) {
        const auto& adapter = ModelAdapterFactory::getAdapter(info.model_id);
        tool_calls = adapter.parseToolCalls(answer_content, prepared.tools);

        if (tool_calls.empty() &&
            ToolCallJsonUtils::isEmptyToolCallResponse(answer_content)) {
            answer_content.clear();
        } else if (tool_calls.empty() && tool_call_suppressed) {
            LOG_ERROR("[GenieOrchestrator] TOOL_CALL_PARSE_FAILED (stream): model="
                      << info.model_id << " session=" << info.session_id
                      << " raw_response=\"" << answer_content << "\"");
            throw GenAIException(
                GenAIErrorCode::TOOL_CALL_PARSE_FAILED,
                "The model attempted a tool call but produced output that "
                "could not be parsed");
        }
    }

    StreamChunk finish_chunk;
    finish_chunk.id = info.response_id;
    finish_chunk.model = info.model_id;
    finish_chunk.finish_reason = tool_calls.empty() ? finish_reason : "tool_calls";
    on_token(finish_chunk);

    StandardResponse response;
    response.id = info.response_id;
    response.model = info.model_id;
    response.role = "assistant";
    if (tool_calls.empty()) {
        response.content = answer_content;
    }
    if (!thinking_content.empty()) {
        response.reasoning_content = thinking_content;
    }
    if (!tool_calls.empty()) {
        response.tool_calls = tool_calls;
    }
    response.finish_reason = tool_calls.empty() ? finish_reason : "tool_calls";
    response.prompt_tokens =
        static_cast<int>(prepared.final_prompt.size() / 4);
    int answer_token_estimate = answer_content.empty()
        ? 0 : static_cast<int>(answer_content.size() / 4) + 1;
    response.completion_tokens = answer_token_estimate + reasoning_token_count;
    response.reasoning_tokens = reasoning_token_count;
    response.total_tokens = response.prompt_tokens + response.completion_tokens;
    LOG_INFO("[GenieOrchestrator] Streaming inference completed: model="
             << info.model_id << " session=" << info.session_id
             << " finish_reason=" << response.finish_reason
             << " response_chars=" << answer_content.size());
    return response;
}

// postTurn() applies the VLM/tool-call skip conditions (OrchestratorAdapter's
// own gating only checks memory_turn.has_value() /
// skip_post_turn_summarization / prepared_state non-null — it has no
// visibility into VLM or tool-call state).
std::optional<qai_forge::ConversationMemorySnapshot> GenieOrchestrator::postTurn(
    const qai_forge::GenerationJobInfo& info,
    qai_forge::PreparedGenerationState& prepared_base,
    const StandardResponse& response,
    qai_forge::IGenerativeBackend& backend) const {
    auto* prepared = dynamic_cast<PreparedState*>(&prepared_base);
    if (!prepared || !prepared->uses_private_memory ||
        !prepared->vision_buffers.empty() ||
        (response.tool_calls.has_value() &&
         !response.tool_calls.value().empty())) {
        return std::nullopt;
    }

    ConversationSession session(info.session_id);
    session.summary_content = prepared->input_memory.summary_content;
    session.summary_token_count = prepared->input_memory.summary_token_count;
    session.facts = prepared->input_memory.facts;
    session.evicted_message_count = prepared->input_memory.canonical_boundary;

    if (prepared->conversation_messages.is_array()) {
        for (auto& message : prepared->conversation_messages) {
            if (message.is_object()) {
                session.addMessage(message);
            }
        }
    }

    json assistant_message = {
        {"role", "assistant"},
        {"content", response.content.value_or("")},
    };
    if (response.reasoning_content.has_value() &&
        !response.reasoning_content.value().empty()) {
        assistant_message["_thinking_content"] = response.reasoning_content.value();
    }
    session.addMessage(assistant_message);

    postTurnProcessing(session, info.model_id, backend);

    qai_forge::ConversationMemorySnapshot updated;
    updated.summary_content = session.summary_content;
    updated.summary_token_count = session.summary_token_count;
    updated.facts = session.facts;
    updated.canonical_boundary = session.evicted_message_count;
    updated.audio_memories = prepared->input_memory.audio_memories;
    if (updated.canonical_boundary != 0) {
        json canonical = json::array();
        for (const auto& message : session.messages) {
            canonical.push_back(message);
        }
        updated.transcript_digest = canonicalPrefixDigest(
            canonical, updated.canonical_boundary);
    }
    return updated;
}

// ─────────────────────────────────────────────────────────────────────────────
// generateSummary
// ─────────────────────────────────────────────────────────────────────────────
std::pair<std::string, int>
GenieOrchestrator::generateSummary(
    const ConversationSession& session,
    const std::vector<json>& messages_to_summarize,
    const std::string& model_id,
    int max_summary_tokens,
    qai_forge::IGenerativeBackend& backend) const
{
    std::ostringstream conv;
    int input_tokens = 0;
    const int input_budget = 2048;  // cap input to avoid blowing context

    if (!session.summary_content.empty()) {
        conv << "[Prior summary]: " << session.summary_content << "\n\n";
        input_tokens += qai_forge::utils::estimateTokensApprox(session.summary_content);
    }

    for (const auto& msg : messages_to_summarize) {
        std::string role = getStringOrDefault(msg, "role", "");
        if (role == "tool" || role == "system") continue;

        std::string content = messageText(msg);
        if (content.empty()) continue;

        int msg_tokens = qai_forge::utils::estimateTokensApprox(content);
        if (input_tokens + msg_tokens > input_budget) break;

        std::string role_label = (role == "user") ? "User" : "Assistant";
        conv << role_label << ": " << content << "\n";
        input_tokens += msg_tokens;
    }

    std::string conversation_text = conv.str();
    if (conversation_text.empty()) return {"", 0};

    std::ostringstream user_msg;
    user_msg << "Summarize the following conversation in a concise, structured format. "
             << "Preserve key facts, decisions made, tasks completed, open items, "
             << "and important context. Keep the summary under "
             << max_summary_tokens << " tokens.\n\n"
             << "Conversation:\n"
             << conversation_text;

    std::string prompt = buildSingleTurnPrompt(user_msg.str(), model_id);

    // Run summarization inference.
    std::string summary_text;
    bool had_error = false;
    std::string error_msg;

    backend.generate(
        generateEventId() + "-summary",
        session.session_id,
        prompt,
        false,
        max_summary_tokens,
        0.3f,   // low temperature for factual summary
        1.0f,
        40,
        0.0f,
        0.0f,
        false,  // no reasoning
        [&summary_text](const IPCTokenEvent& token) {
            summary_text += token.content;
        },
        [](const IPCDoneEvent&) {},
        [&had_error, &error_msg](const IPCErrorEvent& err) {
            had_error = true;
            error_msg = err.message;
        });

    if (had_error) {
        throw std::runtime_error("Summary inference failed: " + error_msg);
    }

    // Strip leading/trailing whitespace.
    auto trim = [](std::string s) {
        s.erase(0, s.find_first_not_of(" \t\n\r"));
        s.erase(s.find_last_not_of(" \t\n\r") + 1);
        return s;
    };
    summary_text = trim(summary_text);

    int summary_tokens = qai_forge::utils::estimateTokensApprox(summary_text);
    LOG_INFO("[GenieOrchestrator] generateSummary: "
             << messages_to_summarize.size() << " messages → "
             << summary_tokens << " tokens");
    return {summary_text, summary_tokens};
}

// ─────────────────────────────────────────────────────────────────────────────
// extractFacts
// ─────────────────────────────────────────────────────────────────────────────
void GenieOrchestrator::extractFacts(
    ConversationSession& session,
    const std::vector<json>& messages_to_extract,
    const std::string& model_id,
    qai_forge::IGenerativeBackend& backend) const
{
    // Build conversation text.
    std::ostringstream conv;
    for (const auto& msg : messages_to_extract) {
        std::string role = getStringOrDefault(msg, "role", "");
        if (role != "user" && role != "assistant") continue;
        std::string content = messageText(msg);
        if (content.empty()) continue;
        std::string label = (role == "user") ? "User" : "Assistant";
        conv << label << ": " << content << "\n";
    }

    std::string conversation_text = conv.str();
    if (conversation_text.empty()) return;

    // Build fact extraction prompt.
    std::ostringstream user_msg;
    user_msg << "Extract the most important persistent facts from this conversation "
             << "as a JSON object. Facts should be short key-value pairs "
             << "(names, goals, decisions, constraints, preferences). "
             << "Return ONLY a valid JSON object like: "
             << "{\"name\": \"Alice\", \"goal\": \"build a chatbot\"}. "
             << "Limit to the most important facts (max 10).\n\n"
             << "Conversation:\n"
             << conversation_text;

    std::string prompt = buildSingleTurnPrompt(user_msg.str(), model_id);

    // Run fact extraction inference.
    std::string raw_response;
    bool had_error2 = false;
    std::string error_msg2;

    backend.generate(
        generateEventId() + "-facts",
        session.session_id,
        prompt,
        false,
        150,    // max 150 tokens for facts JSON
        0.0f,   // zero temperature for deterministic extraction
        1.0f,
        40,
        0.0f,
        0.0f,
        false,
        [&raw_response](const IPCTokenEvent& token) {
            raw_response += token.content;
        },
        [](const IPCDoneEvent&) {},
        [&had_error2, &error_msg2](const IPCErrorEvent& err) {
            had_error2 = true;
            error_msg2 = err.message;
        });

    if (had_error2) {
        LOG_WARN("[GenieOrchestrator] extractFacts inference failed: " << error_msg2);
        return;
    }

    // Parse JSON from the response (model may add surrounding text).
    std::unordered_map<std::string, std::string> new_facts;
    try {
        // Try direct parse first.
        json parsed = json::parse(raw_response);
        if (parsed.is_object()) {
            for (const auto& [k, v] : parsed.items()) {
                if (v.is_string()) {
                    new_facts[k] = v.get<std::string>();
                } else {
                    new_facts[k] = v.dump();
                }
            }
        }
    } catch (...) {
        // Try to find a JSON object in the response.
        auto start = raw_response.find('{');
        auto end   = raw_response.rfind('}');
        if (start != std::string::npos && end != std::string::npos && end > start) {
            try {
                json parsed = json::parse(raw_response.substr(start, end - start + 1));
                if (parsed.is_object()) {
                    for (const auto& [k, v] : parsed.items()) {
                        if (v.is_string()) {
                            new_facts[k] = v.get<std::string>();
                        } else {
                            new_facts[k] = v.dump();
                        }
                    }
                }
            } catch (...) {
                // Could not parse facts — skip silently.
            }
        }
    }

    if (!new_facts.empty()) {
        session.updateFacts(new_facts);
        session.enforceFactsCeiling(20);
        LOG_INFO("[GenieOrchestrator] extractFacts: extracted "
                 << new_facts.size() << " facts ("
                 << session.facts.size() << " total)");
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// postTurnProcessing
// ─────────────────────────────────────────────────────────────────────────────
void GenieOrchestrator::postTurnProcessing(
    ConversationSession& session,
    const std::string& model_id,
    qai_forge::IGenerativeBackend& backend) const
{
    // Thresholds (matching Python service).
    constexpr float kHistoryFraction      = 0.40f;  // 40% of context for history
    constexpr float kEvictionThreshold    = 0.80f;  // evict when > 80% of budget
    constexpr float kEvictionTarget       = 0.60f;  // evict down to 60% of budget
    constexpr float kSummarySizeRatio     = 0.20f;  // summary = 20% of input budget
    constexpr int   kSafetyMargin         = 64;
    // Eviction uses "chars / kCharsPerToken" instead of a real tokenizer.
    // Matches the same 4:1 ratio TokenEstimation.h's shared heuristic uses
    // elsewhere in qai-forge. Model replies in this codebase are markdown-
    // and emoji-heavy (headers, bullets, bold markers, emoji), which a real
    // BPE tokenizer splits more densely than a flat 4:1 ratio accounts for,
    // so eviction can fire later than the engine's real token usage would
    // warrant — retune (or replace with real tokenization) if that under-
    // triggering becomes a problem in practice.
    constexpr int   kCharsPerToken        = 4;

    auto& config_mgr = ModelConfigManager::getInstance();
    int context_size = config_mgr.getContextSize(model_id);

    // Compute history budget.
    int output_reserve  = context_size / 2;
    int input_budget    = context_size - output_reserve - kSafetyMargin;
    int history_budget  = static_cast<int>(input_budget * kHistoryFraction);
    int eviction_thresh = static_cast<int>(history_budget * kEvictionThreshold);
    int eviction_target = static_cast<int>(history_budget * kEvictionTarget);
    int max_summary_tok = static_cast<int>(input_budget * kSummarySizeRatio);
    max_summary_tok     = std::min(max_summary_tok, 400);

    // Fixed per-turn overhead that eviction of the raw message tail cannot
    // shrink: Slot 3's summary (session.summary_token_count) and Slot 2's
    // facts block (formatFacts(), uncapped per-entry length even though
    // enforceFactsCeiling() caps the *count* at 20). Both are injected into
    // every prompt via buildContextPrompt() but were previously excluded
    // from this budget check entirely, letting the real prompt silently
    // drift far past what this function believed it was keeping under
    // eviction_thresh — confirmed in practice via the GenIE engine's own
    // "Context limit exceeded (0 + 2110 > 1024)" with this function
    // reporting current_tokens never above ~260 for the same turn.
    const int facts_tokens =
        static_cast<int>(session.formatFacts().size() / kCharsPerToken);
    const int overhead_tokens = session.summary_token_count + facts_tokens;

    // Estimate current history tokens (messages after evicted_message_count).
    int current_tokens = overhead_tokens;
    for (size_t message_index = session.evicted_message_count;
         message_index < session.messages.size();
         ++message_index) {
        const auto& message = session.messages[message_index];
        if (message.value("role", "") == "system") {
            continue;
        }
        current_tokens += static_cast<int>(messageText(message).size() / kCharsPerToken) + 4;
        if (message.contains("tool_calls")) {
            current_tokens += static_cast<int>(
                message["tool_calls"].dump().size() / kCharsPerToken);
        }
    }

    if (current_tokens <= eviction_thresh) {
        LOG_DEBUG("[GenieOrchestrator] postTurnProcessing: no eviction needed ("
                  << current_tokens << "/" << eviction_thresh
                  << " tokens, overhead=" << overhead_tokens << ")");
        return;
    }

    // Identify eviction batch: remove oldest messages until under target.
    std::vector<json> eviction_batch;
    size_t evict_count = 0;
    int remaining_tokens = current_tokens;

    size_t index = session.evicted_message_count;
    while (index < session.messages.size() &&
           remaining_tokens > eviction_target) {
        size_t group_end = index + 1;
        const auto& first = session.messages[index];
        const bool opens_tool_group =
            first.value("role", "") == "assistant" &&
            first.contains("tool_calls") && first["tool_calls"].is_array() &&
            !first["tool_calls"].empty();
        if (opens_tool_group) {
            while (group_end < session.messages.size() &&
                   session.messages[group_end].value("role", "") == "tool") {
                ++group_end;
            }
        }

        for (size_t message_index = index;
             message_index < group_end;
             ++message_index) {
            const auto& message = session.messages[message_index];
            ++evict_count;
            if (message.value("role", "") == "system") {
                continue;
            }
            eviction_batch.push_back(message);
            const std::string content = messageText(message);
            remaining_tokens -= static_cast<int>(content.size() / kCharsPerToken) + 4;
            if (message.contains("tool_calls")) {
                remaining_tokens -= static_cast<int>(
                    message["tool_calls"].dump().size() / kCharsPerToken);
            }
        }
        index = group_end;
    }

    if (eviction_batch.empty()) return;

    LOG_INFO("[GenieOrchestrator] postTurnProcessing: evicting "
             << evict_count << " messages (history="
             << current_tokens << " tokens, overhead="
             << overhead_tokens << ", target=" << eviction_target << ")");

    // ── Step 1: Summarize eviction batch ─────────────────────────────────────
    // Without KV reuse the KV was reset after the turn; with reuse it still holds
    // the conversation, and the summary prompt rewinds past the mismatch. Either
    // way the KV is reset after each inference below.
    // generateSummary() calls backend.generate(), which waits for any pending reset.
    try {
        auto [summary_text, summary_tokens] = generateSummary(
            session, eviction_batch, model_id, max_summary_tok, backend);
        if (summary_text.empty()) {
            throw std::runtime_error(
                "Post-turn summarization produced an empty result");
        }
        session.summary_content = summary_text;
        session.summary_token_count = summary_tokens;
        LOG_INFO("[GenieOrchestrator] postTurnProcessing: summary updated ("
                 << summary_tokens << " tokens)");
    } catch (const std::exception& e) {
        LOG_WARN("[GenieOrchestrator] postTurnProcessing: summarization failed: "
                 << e.what());
        backend.resetKvAsync(session.session_id);
        throw;
    }

    // Reset KV cache after summarization inference.
    backend.resetKvAsync(session.session_id);

    // ── Step 2: Extract facts from eviction batch ─────────────────────────────
    // extractFacts() calls backend.generate() which calls waitForPendingReset()
    // internally, ensuring the KV is clean before the fact extraction inference.
    try {
        extractFacts(session, eviction_batch, model_id, backend);
    } catch (const std::exception& e) {
        LOG_WARN("[GenieOrchestrator] postTurnProcessing: fact extraction failed: "
                 << e.what());
        backend.resetKvAsync(session.session_id);
        throw;
    }

    // Reset KV cache after fact extraction inference.
    backend.resetKvAsync(session.session_id);

    // ── Step 3: Advance eviction pointer ─────────────────────────────────────
    // Messages [evicted_message_count, evicted_message_count + evict_count)
    // are now represented by summary_content and facts.
    // The next turn's getHistoryMessages() will exclude them from Slot 4.
    session.evicted_message_count += evict_count;

    LOG_INFO("[GenieOrchestrator] postTurnProcessing complete: "
             << "evicted=" << evict_count
             << " total_evicted=" << session.evicted_message_count
             << " facts=" << session.facts.size());
}
