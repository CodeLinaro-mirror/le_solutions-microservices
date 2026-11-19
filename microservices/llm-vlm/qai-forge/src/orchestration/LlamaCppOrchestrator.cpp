// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifdef QAI_FORGE_BUILD_LLAMACPP

#include "qai_forge/orchestration/LlamaCppOrchestrator.h"
#include "qai_forge/adapters/ModelAdapterFactory.h"
#include "qai_forge/backend/LlamaCppBackend.h"
#include "qai_forge/decision/DecisionResultFormatter.h"
#include "qai_forge/managers/MetricsManager.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/reasoning/ReasoningRouter.h"
#include "qai_forge/utils/AudioUtils.h"
#include "qai_forge/utils/ImageUtils.h"
#include "qai_forge/utils/Logger.h"
#include "qai_forge/utils/MediaUtils.h"
#include "qai_forge/utils/TokenEstimation.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <iomanip>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace {
constexpr int kDefaultGenerationMaxTokens = 512;

std::string generateEventId() {
    static std::mt19937_64 rng(std::random_device{}());
    std::ostringstream oss;
    oss << "evt-" << std::hex << rng();
    return oss.str();
}

std::string trimCopy(std::string value) {
    const auto first = std::find_if_not(
        value.begin(), value.end(), [](unsigned char c) {
            return std::isspace(c) != 0;
        });
    const auto last = std::find_if_not(
        value.rbegin(), value.rend(), [](unsigned char c) {
            return std::isspace(c) != 0;
        }).base();
    if (first >= last) {
        return "";
    }
    return std::string(first, last);
}

std::uint64_t effectiveMaxAudioDurationMs(const ModelConfig& config) {
    int product_seconds = 30;
    if (const char* value = std::getenv("GENAI_MAX_AUDIO_SECONDS")) {
        try {
            product_seconds = std::clamp(std::stoi(value), 1, 30);
        } catch (...) {
            product_seconds = 30;
        }
    }
    return static_cast<std::uint64_t>(std::min(
        product_seconds * 1000,
        config.max_audio_duration_ms > 0
            ? config.max_audio_duration_ms
            : 30000));
}

std::string detectRawImageMimeType(const std::vector<uint8_t>& bytes) {
    const std::string detected = ImageUtils::detectImageFormat(bytes);
    return detected.empty() ? "application/octet-stream" : detected;
}

void addRawImagePlaceholders(json& messages,
                             const std::vector<std::vector<uint8_t>>& raw_images,
                             std::vector<qai_forge::media::MediaItem>& media) {
    if (raw_images.empty() || !messages.is_array() || messages.empty()) {
        return;
    }

    json prefix = json::array();
    for (const auto& raw_image : raw_images) {
        qai_forge::media::MediaItem item;
        item.kind = qai_forge::media::MediaKind::Image;
        item.mime_type = detectRawImageMimeType(raw_image);
        item.bytes = raw_image;
        const std::size_t index = media.size();
        media.push_back(std::move(item));
        prefix.push_back(qai_forge::media::MediaUtils::mediaRefPart(index));
    }

    json& last = messages.back();
    if (!last.is_object()) {
        return;
    }

    json combined = json::array();
    for (auto& part : prefix) {
        combined.push_back(std::move(part));
    }

    json& content = last["content"];
    if (content.is_string()) {
        const std::string text = content.get<std::string>();
        if (!text.empty()) {
            combined.push_back({{"type", "text"}, {"text", text}});
        }
    } else if (content.is_array()) {
        for (auto& part : content) {
            combined.push_back(std::move(part));
        }
    } else if (!content.is_null()) {
        combined.push_back(std::move(content));
    }

    content = std::move(combined);
}

struct MultimodalInputEstimate {
    int text_positions = 0;
    int image_positions = 0;
    int audio_positions = 0;

    int total() const {
        return text_positions + image_positions + audio_positions;
    }
};

MultimodalInputEstimate estimateMultimodalInput(
    const json& messages,
    const json& tools,
    const std::vector<qai_forge::media::MediaItem>& media,
    float audio_positions_per_second,
    int image_positions_per_item) {
    MultimodalInputEstimate result;
    result.text_positions = qai_forge::utils::estimateTokensApprox(messages, tools);

    if (!messages.is_array()) {
        return result;
    }
    for (const auto& message : messages) {
        if (!message.is_object() || !message.contains("content") ||
            !message["content"].is_array()) {
            continue;
        }
        for (const auto& part : message["content"]) {
            const auto index = qai_forge::media::MediaUtils::mediaRefIndex(part);
            if (!index.has_value() || index.value() >= media.size()) {
                continue;
            }
            const auto& item = media[index.value()];
            if (item.kind == qai_forge::media::MediaKind::Image) {
                result.image_positions += std::max(0, image_positions_per_item);
            } else {
                result.audio_positions += static_cast<int>(std::ceil(
                    (static_cast<double>(item.duration_ms) / 1000.0) *
                    std::max(0.0f, audio_positions_per_second)));
            }
        }
    }
    return result;
}

std::pair<std::size_t, std::size_t> oldestCompleteTurn(const json& messages) {
    if (!messages.is_array() || messages.size() <= 1) {
        return {0, 0};
    }
    const bool has_system = messages.front().is_object() &&
        messages.front().value("role", "") == "system";
    const std::size_t start = has_system ? 1 : 0;
    const std::size_t current = messages.size() - 1;
    if (start >= current) {
        return {0, 0};
    }

    std::size_t end = start + 1;
    for (std::size_t index = start; index < current; ++index) {
        end = index + 1;
        if (!messages[index].is_object() ||
            messages[index].value("role", "") != "assistant") {
            continue;
        }
        const bool has_tool_calls = messages[index].contains("tool_calls") &&
            messages[index]["tool_calls"].is_array() &&
            !messages[index]["tool_calls"].empty();
        if (!has_tool_calls) {
            break;
        }
    }
    return {start, std::min(end, current)};
}

int evictLlamaCppMultimodalHistory(
    json& messages,
    const json& tools,
    const std::vector<qai_forge::media::MediaItem>& media,
    int active_context,
    int requested_output_positions,
    float compaction_threshold,
    float compaction_target,
    float audio_positions_per_second,
    int image_positions_per_item) {
    if (active_context <= 0) {
        return 0;
    }

    const int history_target = static_cast<int>(
        active_context * std::max(0.0f, compaction_threshold));
    const int output_protected_target = std::max(
        0, active_context - std::max(0, requested_output_positions));
    const int planning_input_budget = std::min(
        history_target, output_protected_target);

    int evicted_messages = 0;
    MultimodalInputEstimate estimate = estimateMultimodalInput(
        messages, tools, media, audio_positions_per_second, image_positions_per_item);
    if (estimate.total() <= planning_input_budget) {
        return 0;
    }

    // Hysteresis: once the threshold is crossed, evict down to a lower target
    // so the next turns fit without evicting again. Evicting only to the
    // threshold would change the prompt prefix on almost every request and
    // defeat KV reuse.
    const int eviction_floor = std::min(
        planning_input_budget,
        static_cast<int>(active_context * std::max(0.0f, compaction_target)));
    while (estimate.total() > eviction_floor) {
        const auto range = oldestCompleteTurn(messages);
        if (range.first >= range.second) {
            break;
        }
        evicted_messages += static_cast<int>(range.second - range.first);
        messages.erase(
            messages.begin() + static_cast<std::ptrdiff_t>(range.first),
            messages.begin() + static_cast<std::ptrdiff_t>(range.second));
        estimate = estimateMultimodalInput(
            messages, tools, media,
            audio_positions_per_second, image_positions_per_item);
    }
    return evicted_messages;
}

} // namespace

// LlamaCppOrchestrator::PreparedState — concrete opaque prepared-state
// subclass. Holds the merged messages/tools, ordered media, and generation
// parameters needed by execute().
struct LlamaCppOrchestrator::PreparedState : qai_forge::PreparedGenerationState {
    json messages = json::array();
    json tools = json::array();
    std::vector<qai_forge::media::MediaItem> media;
    std::vector<std::size_t> new_audio_indices;
    qai_forge::ConversationMemorySnapshot input_memory;
    bool enable_thinking = true;
    std::string thinking_start_tag = "<think>";
    std::string thinking_end_tag = "</think>";

    int max_tokens = kDefaultGenerationMaxTokens;
    float temperature = 0.7f;
    float top_p = 0.9f;
    int top_k = 40;
    float presence_penalty = 0.0f;
    float frequency_penalty = 0.0f;
    float repetition_penalty = 1.1f;
};

// prepare() merges inline images extracted from message content, applies
// front eviction, and stashes generation parameters into a PreparedState.
std::unique_ptr<qai_forge::PreparedGenerationState> LlamaCppOrchestrator::prepare(
    const CreateChatCompletionRequest& request_in,
    const qai_forge::ConversationMemorySnapshot& memory,
    const std::string& /*session_id*/) const {
    json merged_messages = request_in.messages;
    if (!merged_messages.is_array()) {
        merged_messages = json::array();
    }
    const auto& adapter = ModelAdapterFactory::getAdapter(request_in.model);
    merged_messages = adapter.preprocessAudio(
        merged_messages,
        ModelConfigManager::getInstance().getChatTemplate(request_in.model));

    std::unordered_map<std::string, std::string> audio_transcripts;
    for (const auto& entry : memory.audio_memories) {
        if (!entry.second.transcript.empty()) {
            audio_transcripts.emplace(entry.first, entry.second.transcript);
        }
    }
    const auto model_config =
        ModelConfigManager::getInstance().getModelConfig(request_in.model);
    const ModelConfig fallback_config;
    const ModelConfig& config = model_config ? *model_config : fallback_config;
    qai_forge::media::MediaParseResult media_result =
        qai_forge::media::MediaUtils::parseMessages(
            merged_messages, audio_transcripts,
            effectiveMaxAudioDurationMs(config));
    merged_messages = std::move(media_result.runtime_messages);
    std::vector<qai_forge::media::MediaItem> media =
        std::move(media_result.media);
    addRawImagePlaceholders(merged_messages, request_in.raw_images, media);
    qai_forge::media::MediaUtils::applyMultimodalRuntimeOrder(
        merged_messages, media,
        adapter.multimodalRuntimeOrder("llamacpp"));

    json tools = request_in.tools.value_or(json::array());
    const int max_tokens = request_in.max_completion_tokens.value_or(
        kDefaultGenerationMaxTokens);
    const int active_context =
        ModelConfigManager::getInstance().getContextSize(request_in.model);
    const int evicted_messages = evictLlamaCppMultimodalHistory(
        merged_messages,
        tools,
        media,
        active_context,
        max_tokens,
        kCompactionThreshold,
        kCompactionTarget,
        config.audio_positions_per_second,
        config.image_positions_per_item);
    if (evicted_messages > 0) {
        LOG_INFO("[LlamaCppOrchestrator] Evicted " << evicted_messages
                 << " messages while preparing model=" << request_in.model);
    }
    qai_forge::media::MediaUtils::retainReferencedMedia(
        merged_messages, media);

    auto prepared = std::make_unique<PreparedState>();
    prepared->messages = std::move(merged_messages);
    prepared->tools = std::move(tools);
    prepared->media = std::move(media);
    prepared->input_memory = memory;
    // Chat Completions sets reasoning_effort="none". Thinking support is
    // ModelConfigManager-derived (same source GenieOrchestrator uses),
    // already resolved per-file at discovery time via the adapter's
    // candidate tags + GGUF vocab verification.
    const bool model_supports_thinking = config.supports_thinking;
    prepared->enable_thinking = model_supports_thinking &&
        request_in.reasoning_effort.value_or("") != "none";
    prepared->thinking_start_tag = config.thinking_start_tag;
    prepared->thinking_end_tag = config.thinking_end_tag;
    std::unordered_set<std::string> distinct_audio;
    for (std::size_t index = 0; index < prepared->media.size(); ++index) {
        const auto& item = prepared->media[index];
        if (item.kind == qai_forge::media::MediaKind::Audio &&
            distinct_audio.insert(item.fingerprint).second) {
            prepared->new_audio_indices.push_back(index);
        }
    }
    prepared->max_tokens = max_tokens;
    prepared->temperature = request_in.temperature.value_or(0.7f);
    prepared->top_p = request_in.top_p.value_or(0.9f);
    prepared->top_k = request_in.top_k.value_or(40);
    prepared->presence_penalty = request_in.presence_penalty.value_or(0.0f);
    prepared->frequency_penalty = request_in.frequency_penalty.value_or(0.0f);
    prepared->repetition_penalty = request_in.repetition_penalty.value_or(1.1f);

    return prepared;
}

// execute() drives one generation call against the backend and parses any
// tool-call payload out of the accumulated response text.
StandardResponse LlamaCppOrchestrator::execute(
    const qai_forge::GenerationJobInfo& info,
    qai_forge::PreparedGenerationState& prepared_base,
    qai_forge::IGenerativeBackend& backend,
    std::function<void(const StreamChunk&)> on_token) const {
    auto* llama_backend = dynamic_cast<LlamaCppBackend*>(&backend);
    if (!llama_backend) {
        throw std::runtime_error(
            "LlamaCppOrchestrator requires LlamaCppBackend");
    }

    auto* prepared = dynamic_cast<PreparedState*>(&prepared_base);
    if (!prepared) {
        throw std::runtime_error(
            "LlamaCppOrchestrator received a prepared state it did not create");
    }

    const bool streaming = info.streaming;

    // Tool-call parsing is delegated to the model-family ModelAdapter —
    // matches LiteRTLMOrchestrator's pattern.
    //
    // Thinking support is NOT re-queried from the adapter here —
    // prepared->enable_thinking already reflects ModelConfigManager's
    // per-file-verified value (see prepare()).
    const auto& adapter = ModelAdapterFactory::getAdapter(info.model_id);
    const std::string tool_call_start_marker = adapter.toolCallStartMarker();
    const bool has_thinking = prepared->enable_thinking;

    std::string accumulated_text;
    std::string finish_reason = "stop";
    int completion_tokens = 0;
    int prompt_tokens = 0;
    int prompt_text_tokens = 0;
    int prompt_image_tokens = 0;
    int prompt_audio_tokens = 0;
    bool inference_error = false;
    std::string error_message;

    std::optional<std::chrono::steady_clock::time_point> first_token_time;
    std::chrono::steady_clock::time_point last_token_time{};
    int decode_token_count = 0;
    std::string error_code;

    // ReasoningRouter's find()-based state machine treats an empty tag as
    // matching at every position, which would infinite-loop on a non-empty
    // buffer — only construct/use it when thinking is actually active for
    // this request (mirrors LiteRTLMOrchestrator's identical guard).
    std::optional<ReasoningRouter> router;
    if (has_thinking) {
        router.emplace(info.session_id, info.model_id,
                        prepared->thinking_start_tag,
                        prepared->thinking_end_tag, -1);
    }
    std::vector<StreamChunk> reasoning_chunks_scratch;

    if (streaming && on_token) {
        StreamChunk role_chunk;
        role_chunk.id = info.session_id;
        role_chunk.model = info.model_id;
        role_chunk.role = "assistant";
        on_token(role_chunk);
    }

    llama_backend->generateStructured(
        info.response_id,
        info.session_id,
        prepared->messages,
        prepared->tools,
        streaming,
        prepared->max_tokens,
        prepared->temperature,
        prepared->top_p,
        prepared->top_k,
        prepared->presence_penalty,
        prepared->frequency_penalty,
        prepared->repetition_penalty,
        [&](const IPCTokenEvent& token) {
            const auto now = MetricsManager::now();
            if (!first_token_time.has_value()) {
                first_token_time = now;
            }
            last_token_time = now;
            ++decode_token_count;
            accumulated_text += token.content;
            ++completion_tokens;

            // Always feed the router (streaming or not) so
            // getThinkingContent()/getAnswerContent() reflect the complete
            // response afterward.
            reasoning_chunks_scratch.clear();
            if (has_thinking) {
                router->route(token.content, reasoning_chunks_scratch);
            }

            if (!streaming || !on_token) {
                return;
            }
            // Suppress raw per-token streaming once the adapter's
            // tool-call start marker has appeared in the accumulated
            // response text — the payload can only be safely parsed once
            // complete.
            if (!tool_call_start_marker.empty() &&
                accumulated_text.find(tool_call_start_marker) !=
                    std::string::npos) {
                return;
            }

            if (has_thinking) {
                for (auto& chunk : reasoning_chunks_scratch) {
                    if (chunk.reasoning_content.has_value()) {
                        continue;  // reasoning content never reaches the client
                    }
                    if (!chunk.content_delta.has_value()) continue;
                    chunk.id = info.session_id;
                    chunk.model = info.model_id;
                    on_token(chunk);
                }
                return;
            }

            StreamChunk chunk;
            chunk.id = info.session_id;
            chunk.model = info.model_id;
            chunk.content_delta = token.content;
            on_token(chunk);
        },
        [&](const IPCDoneEvent& done) {
            finish_reason = done.finish_reason.empty()
                ? "stop" : done.finish_reason;
            prompt_tokens = done.prompt_positions;
            prompt_text_tokens = done.text_positions;
            prompt_image_tokens = done.image_positions;
            prompt_audio_tokens = done.audio_positions;
            completion_tokens = done.completion_tokens;
        },
        [&](const IPCErrorEvent& error) {
            inference_error = true;
            error_message = error.message;
            error_code = error.code;
        },
        prepared->media,
        prepared->enable_thinking);

    // With KV reuse the session keeps its KV for the next turn; the worker
    // verifies the cached tokens against the next prompt. After an error the
    // worker already dropped what it could not trust, but reset to be safe.
    if (!llama_backend->kvReuseEnabled() || inference_error) {
        backend.resetKvAsync();
    }
    if (inference_error) {
        GenAIErrorCode code = GenAIErrorCode::INFERENCE_FAILED;
        if (error_code == "unsupported_modality") {
            code = GenAIErrorCode::UNSUPPORTED_MODALITY;
        } else if (error_code == "media_too_large") {
            code = GenAIErrorCode::MEDIA_TOO_LARGE;
        } else if (error_code == "invalid_media") {
            code = GenAIErrorCode::INVALID_MEDIA;
        } else if (error_code == "context_length_exceeded") {
            code = GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED;
        } else if (error_code == "invalid_request") {
            code = GenAIErrorCode::INVALID_REQUEST;
        }
        throw GenAIException(
            code,
            "llama.cpp inference failed: " + error_message);
    }

    // Extract thinking/answer content — via ReasoningRouter when thinking
    // is active for this request, otherwise the full accumulated text is
    // the answer content handed to tool-call parsing below.
    std::string content_text = accumulated_text;
    std::string reasoning_text;
    int reasoning_token_count = 0;
    if (has_thinking) {
        reasoning_text = router->getThinkingContent();
        content_text = router->getAnswerContent();
        const std::size_t first = content_text.find_first_not_of("\n\r \t");
        content_text = (first != std::string::npos)
            ? content_text.substr(first) : std::string();
        reasoning_token_count = router->getThinkingTokenCount();
    }

    StandardResponse response;
    response.id = info.session_id;
    response.model = info.model_id;
    response.role = "assistant";
    response.finish_reason = finish_reason;
    response.prompt_tokens = prompt_tokens > 0
        ? prompt_tokens
        : qai_forge::utils::estimateTokensApprox(
            prepared->messages, prepared->tools);
    response.completion_tokens = completion_tokens;
    response.total_tokens = response.prompt_tokens + completion_tokens;
    response.prompt_text_tokens = prompt_text_tokens;
    response.prompt_image_tokens = prompt_image_tokens;
    response.prompt_audio_tokens = prompt_audio_tokens;
    response.first_token_time = first_token_time;
    response.last_token_time = decode_token_count > 0
        ? std::optional(last_token_time) : std::nullopt;
    response.decode_token_count = decode_token_count;
    if (!reasoning_text.empty()) {
        response.reasoning_content = reasoning_text;
        response.reasoning_tokens = reasoning_token_count;
    }

    const bool has_tools = prepared->tools.is_array() && !prepared->tools.empty();
    json tool_calls = adapter.parseToolCalls(content_text, prepared->tools);
    if (tool_calls.is_array() && !tool_calls.empty()) {
        response.tool_calls = std::move(tool_calls);
        response.finish_reason = "tool_calls";
        // content left unset when tool_calls is populated — avoids leaking
        // raw tool-call syntax into message.content (mirrors
        // LiteRTLMOrchestrator/GenieOrchestrator).
    } else if (has_tools && !tool_call_start_marker.empty() &&
               content_text.find(tool_call_start_marker) != std::string::npos) {
        // The model's tool-call start marker was observed but nothing
        // could be parsed out of the full response — surface loudly
        // instead of silently downgrading to a plain-text answer that
        // would actually contain raw tool-call syntax.
        LOG_ERROR("[LlamaCppOrchestrator] TOOL_CALL_PARSE_FAILED: model="
                  << info.model_id << " session=" << info.session_id
                  << " raw_response=\"" << content_text << "\"");
        throw GenAIException(
            GenAIErrorCode::TOOL_CALL_PARSE_FAILED,
            "The model attempted a tool call but produced output that "
            "could not be parsed");
    } else {
        response.content = content_text;
    }

    if (streaming && on_token) {
        StreamChunk finish_chunk;
        finish_chunk.id = info.session_id;
        finish_chunk.model = info.model_id;
        finish_chunk.finish_reason = response.finish_reason;
        on_token(finish_chunk);
    }

    return response;
}

// Scores decision requests in one pass; results arrive in the DONE event.
DecisionInferenceResult
LlamaCppOrchestrator::executeDecision(
    const DecisionExecutionInfo& info,
    const DecisionInferenceRequest& request,
    qai_forge::IGenerativeBackend& backend) const {
    auto* llama_backend = dynamic_cast<LlamaCppBackend*>(&backend);
    if (!llama_backend) {
        throw std::runtime_error(
            "LlamaCppOrchestrator requires LlamaCppBackend");
    }

    bool inference_error = false;
    std::string error_message;
    std::string error_code;
    IPCDoneEvent done_event;

    llama_backend->decide(
        info.response_id,
        info.session_id,
        request,
        [&](const IPCDoneEvent& done) {
            done_event = done;
        },
        [&](const IPCErrorEvent& error) {
            inference_error = true;
            error_message = error.message;
            error_code = error.code;
        });

    backend.resetKvAsync();
    if (inference_error) {
        GenAIErrorCode code = GenAIErrorCode::INFERENCE_FAILED;
        if (error_code == "invalid_request") {
            code = GenAIErrorCode::INVALID_REQUEST;
        } else if (error_code == "not_implemented") {
            code = GenAIErrorCode::NOT_IMPLEMENTED;
        }
        throw GenAIException(
            code, "llama.cpp decision inference failed: " + error_message);
    }

    try {
        const auto worker_result =
            parseDecisionWorkerResult(
                done_event.decision_payload);
        return formatDecisionResult(
            worker_result,
            request,
            info.model_id,
            done_event.prompt_positions);
    } catch (const std::exception& e) {
        throw GenAIException(
            GenAIErrorCode::INFERENCE_FAILED,
            std::string("llama.cpp decision inference failed: ") + e.what());
    }
}

std::optional<qai_forge::ConversationMemorySnapshot>
LlamaCppOrchestrator::postTurn(
    const qai_forge::GenerationJobInfo& info,
    qai_forge::PreparedGenerationState& prepared_base,
    const StandardResponse& response,
    qai_forge::IGenerativeBackend& backend) const {
    (void)response;
    auto* prepared = dynamic_cast<PreparedState*>(&prepared_base);
    auto* llama_backend = dynamic_cast<LlamaCppBackend*>(&backend);
    if (!prepared || !llama_backend || prepared->new_audio_indices.empty()) {
        return std::nullopt;
    }

    qai_forge::ConversationMemorySnapshot updated = prepared->input_memory;
    bool changed = false;
    for (const std::size_t index : prepared->new_audio_indices) {
        if (index >= prepared->media.size()) {
            continue;
        }
        const auto& audio = prepared->media[index];
        if (audio.kind != qai_forge::media::MediaKind::Audio ||
            audio.bytes.empty() || audio.fingerprint.empty()) {
            continue;
        }

        json messages = json::array({{
            {"role", "user"},
            {"content", json::array({
                {{"type", "text"},
                 {"text", "Transcribe the audio. Return only the spoken words. Do not explain."}},
                qai_forge::media::MediaUtils::mediaRefPart(0)
            })}
        }});
        std::vector<qai_forge::media::MediaItem> one_audio{audio};
        std::string transcript_output;
        bool failed = false;

        llama_backend->generateStructured(
            generateEventId(),
            info.session_id,
            messages,
            json::array(),
            false,
            kDefaultGenerationMaxTokens,
            0.0f,
            1.0f,
            1,
            0.0f,
            0.0f,
            1.0f,
            [&](const IPCTokenEvent& token) {
                transcript_output += token.content;
            },
            [](const IPCDoneEvent&) {},
            [&](const IPCErrorEvent& error) {
                failed = true;
                LOG_WARN("[LlamaCppOrchestrator] Audio transcription failed: model="
                         << info.model_id << " code=" << error.code
                         << " message=\"" << error.message << "\"");
            },
            one_audio,
            false);

        if (failed) {
            continue;
        }
        const std::string transcript = trimCopy(std::move(transcript_output));
        if (transcript.empty()) {
            continue;
        }

        qai_forge::AudioMemoryEntry memory_entry;
        memory_entry.transcript = transcript;
        memory_entry.duration_ms = audio.duration_ms;
        memory_entry.transcriber_model = info.model_id;
        memory_entry.prompt_version = "audio-transcript-v1";
        memory_entry.source_turn_id = info.job_id;
        updated.audio_memories[
            qai_forge::media::MediaUtils::audioMemoryKey(audio.fingerprint)] =
                std::move(memory_entry);
        changed = true;
    }

    prepared->media.clear();
    prepared->new_audio_indices.clear();
    return changed
        ? std::optional<qai_forge::ConversationMemorySnapshot>(std::move(updated))
        : std::nullopt;
}

#endif // QAI_FORGE_BUILD_LLAMACPP
