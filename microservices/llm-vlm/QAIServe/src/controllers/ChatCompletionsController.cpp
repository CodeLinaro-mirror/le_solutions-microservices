// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "controllers/ChatCompletionsController.h"
#include "ChatCompletionStore.h"
#include "ChatCompletionUtils.h"
#include "ResponsesUtils.h"
#include <qai_forge/QaiForge.h>
#include <qai_forge/InternalDTOs.h>
#include <qai_forge/errors/ErrorCodeMapping.h>
#include <qai_forge/managers/ModelConfigManager.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>
#include <trantor/net/EventLoop.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

using json = nlohmann::ordered_json;
using namespace qai_forge;

namespace {

constexpr const char* kChatMemoryNamespace = "qaiserve.chat";

std::string getStringOrDefault(const json& object,
                               const std::string& key,
                               const std::string& default_value = "") {
    if (!object.is_object() || !object.contains(key)
        || object[key].is_null() || !object[key].is_string()) {
        return default_value;
    }
    return object[key].get<std::string>();
}

GenerateOptions makeChatGenerateOptions(const BeginChatTurnResult& turn,
                                        const json& messages) {
    GenerateOptions options;
    options.response_id = turn.completion_id;
    options.session_id = turn.completion_id;

    ConversationReference reference;
    reference.namespace_id = kChatMemoryNamespace;
    reference.conversation_id = turn.completion_id;
    reference.turn_id = turn.turn_id;
    if (!turn.parent_turn_id.empty()) {
        reference.parent_policy = ConversationParentPolicy::Explicit;
        reference.parent_turn_id = turn.parent_turn_id;
    } else {
        reference.parent_policy = ConversationParentPolicy::Root;
    }
    options.conversation = std::move(reference);

    for (const auto& message : messages) {
        if (getStringOrDefault(message, "role") == "tool") {
            options.previous_response_id = turn.completion_id;
            options.tool_output_submission = true;
            options.allow_tool_chain_fallback = true;
            break;
        }
    }
    return options;
}

json buildUsage(int prompt_tokens, int completion_tokens, int total_tokens,
                int audio_tokens) {
    json usage = {{"prompt_tokens", prompt_tokens},
                  {"completion_tokens", completion_tokens},
                  {"total_tokens", total_tokens}};
    if (audio_tokens > 0) {
        usage["prompt_tokens_details"] = {
            {"audio_tokens", audio_tokens}, {"cached_tokens", 0}};
    }
    return usage;
}

HttpResponsePtr buildReplayResponse(const BeginChatTurnResult& turn,
                                    const json& replay_result) {
    json assistant_message = {
        {"role", "assistant"},
        {"content", getStringOrDefault(replay_result, "content")}
    };
    if (replay_result.contains("tool_calls")
        && replay_result["tool_calls"].is_array()
        && !replay_result["tool_calls"].empty()) {
        assistant_message["tool_calls"] = replay_result["tool_calls"];
    }

    json response_json = {
        {"id", turn.completion_id},
        {"object", "chat.completion"},
        {"created", std::time(nullptr)},
        {"model", turn.model},
        {"choices", json::array({{
            {"index", 0},
            {"message", assistant_message},
            {"finish_reason", replay_result.value("finish_reason", "stop")}
        }})},
        {"usage", buildUsage(replay_result.value("prompt_tokens", 0),
                             replay_result.value("completion_tokens", 0),
                             replay_result.value("total_tokens", 0),
                             replay_result.value("audio_tokens", 0))}
    };
    auto response = HttpResponse::newHttpResponse();
    response->setBody(response_json.dump());
    response->setContentTypeCode(CT_APPLICATION_JSON);
    response->addHeader("Access-Control-Allow-Origin", "*");
    return response;
}

// A retry-matched turn with replay_result skips real generation entirely
// (see beginTurn()'s early return), so the stream/non-stream branch below
// never runs for it — but the retried request can still ask for stream:true.
// Without this, buildReplayResponse() above (a single application/json
// object) was always returned regardless of the current request's `stream`
// flag, breaking any client expecting an SSE text/event-stream reply.
// Synthesizes the same two-chunk-plus-[DONE] shape handleStreamingRequest's
// real streaming path produces, just emitted instantly from the cached
// content instead of token-by-token.
HttpResponsePtr buildReplayStreamResponse(const BeginChatTurnResult& turn,
                                           const json& replay_result) {
    auto stream_resp = HttpResponse::newAsyncStreamResponse(
        [turn, replay_result](drogon::ResponseStreamPtr stream_ptr) {
            auto stream = std::shared_ptr<drogon::ResponseStream>(
                std::move(stream_ptr));

            const bool has_tool_calls = replay_result.contains("tool_calls")
                && replay_result["tool_calls"].is_array()
                && !replay_result["tool_calls"].empty();

            json content_delta = {
                {"role", "assistant"},
                {"content", getStringOrDefault(replay_result, "content")}
            };
            json content_chunk = {
                {"id", turn.completion_id},
                {"object", "chat.completion.chunk"},
                {"created", std::time(nullptr)},
                {"model", turn.model},
                {"choices", json::array({
                    {
                        {"index", 0},
                        {"delta", content_delta},
                        {"finish_reason", nullptr}
                    }
                })}
            };
            stream->send("data: " + content_chunk.dump() + "\n\n");

            json final_delta = json::object();
            if (has_tool_calls) {
                final_delta["tool_calls"] = replay_result["tool_calls"];
            }
            json final_chunk = {
                {"id", turn.completion_id},
                {"object", "chat.completion.chunk"},
                {"created", std::time(nullptr)},
                {"model", turn.model},
                {"choices", json::array({
                    {
                        {"index", 0},
                        {"delta", final_delta},
                        {"finish_reason", replay_result.value(
                            "finish_reason", has_tool_calls ? "tool_calls" : "stop")}
                    }
                })}
            };
            stream->send("data: " + final_chunk.dump() + "\n\n");
            stream->send("data: [DONE]\n\n");
            stream->close();
        });
    stream_resp->setStatusCode(k200OK);
    stream_resp->setContentTypeString("text/event-stream");
    stream_resp->addHeader("Cache-Control", "no-cache");
    stream_resp->addHeader("Connection", "keep-alive");
    stream_resp->addHeader("Access-Control-Allow-Origin", "*");
    return stream_resp;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Constructor / Destructor
// ─────────────────────────────────────────────────────────────────────────────

namespace {

// GENAI_SESSION_IDLE_TIMEOUT_SECONDS: how long a chat session may sit idle
// before its backend KV cache and checkpoints are released. 0 disables the
// sweep. Unset or invalid values fall back to 600 s.
std::chrono::seconds sessionIdleTimeout() {
    constexpr long kDefaultSeconds = 600;
    const char* env = std::getenv("GENAI_SESSION_IDLE_TIMEOUT_SECONDS");
    if (!env || env[0] == '\0') {
        return std::chrono::seconds(kDefaultSeconds);
    }
    try {
        size_t pos = 0;
        const long value = std::stol(env, &pos, 10);
        if (pos == std::string(env).size() && value >= 0) {
            return std::chrono::seconds(value);
        }
    } catch (...) {
    }
    LOG_WARN << "GENAI_SESSION_IDLE_TIMEOUT_SECONDS='" << env
             << "' is not a non-negative integer; using "
             << kDefaultSeconds << "s";
    return std::chrono::seconds(kDefaultSeconds);
}

}  // namespace

ChatCompletionsController::ChatCompletionsController()
    : store_(std::make_unique<ChatCompletionStore>()) {
    if (sessionIdleTimeout().count() > 0) {
        sweep_thread_ = std::thread([this] { sweepExpiredSessions(); });
    }
    LOG_INFO << "ChatCompletionsController initialized";
}

void ChatCompletionsController::sweepExpiredSessions() {
    const std::chrono::seconds max_age = sessionIdleTimeout();
    // Check often enough that a session is freed shortly after its deadline.
    const std::chrono::seconds interval =
        std::max(std::chrono::seconds(5), std::min(max_age / 4, std::chrono::seconds(60)));
    std::unique_lock<std::mutex> lock(sweep_mutex_);
    while (!sweep_stop_) {
        if (sweep_cv_.wait_for(lock, interval, [this] { return sweep_stop_; })) {
            break;
        }
        lock.unlock();
        try {
            // Sessions with an active turn are skipped by the store. Each
            // expired session's backend state is released via clearSession().
            for (const std::string& completion_id :
                 store_->cleanupExpiredSessions(max_age)) {
                QaiForge::getInstance().releaseConversation(
                    kChatMemoryNamespace, completion_id);
                LOG_INFO << "Chat session expired after "
                         << max_age.count() << "s idle: " << completion_id;
            }
        } catch (const std::exception& e) {
            LOG_WARN << "Chat session sweep failed: " << e.what();
        }
        lock.lock();
    }
}

ChatCompletionsController::~ChatCompletionsController() {
    {
        std::lock_guard<std::mutex> lock(sweep_mutex_);
        sweep_stop_ = true;
    }
    sweep_cv_.notify_all();
    if (sweep_thread_.joinable()) sweep_thread_.join();

    for (const std::string& completion_id : store_->getAllSessionIds()) {
        QaiForge::getInstance().releaseConversation(
            kChatMemoryNamespace, completion_id);
    }
    LOG_INFO << "ChatCompletionsController destroyed";
}

// ─────────────────────────────────────────────────────────────────────────────
// Error Response Formatting
// ─────────────────────────────────────────────────────────────────────────────

HttpResponsePtr ChatCompletionsController::formatErrorResponse(
    const std::string& message,
    const std::string& type,
    HttpStatusCode status,
    const std::string& code
) {
    json error_body = {
        {"error", {
            {"message", message},
            {"type", type},
            {"code", code.empty() ? json(nullptr) : json(code)}
        }}
    };

    auto resp = HttpResponse::newHttpResponse();
    resp->setBody(error_body.dump());
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setStatusCode(status);
    resp->addHeader("Access-Control-Allow-Origin", "*");
    return resp;
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/chat/completions
// ─────────────────────────────────────────────────────────────────────────────

void ChatCompletionsController::createChatCompletion(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback
) {
    // Handle CORS preflight
    if (req->method() == Options) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k204NoContent);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        resp->addHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
        resp->addHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
        callback(resp);
        return;
    }

    std::optional<BeginChatTurnResult> active_turn;
    try {
        // Parse request body
        std::string body_str(req->body().data(), req->body().length());
        json body = json::parse(body_str);

        const auto validation = ChatCompletionUtils::validateChatCompletionRequest(body);
        if (!validation.ok) {
            callback(formatErrorResponse(
                validation.error_message,
                "invalid_request_error",
                k400BadRequest
            ));
            return;
        }

        const json& messages = body["messages"];

        std::string model = body["model"].get<std::string>();
        bool stream = body.value("stream", false);

        // Validate model exists
        auto& config_mgr = ModelConfigManager::getInstance();
        if (!config_mgr.validateModel(model)) {
            callback(formatErrorResponse(
                "Model '" + model + "' not found. Check /v1/models for available models.",
                "invalid_request_error",
                k404NotFound
            ));
            return;
        }

        if (ResponsesUtils::contains_input_audio(messages) &&
            !config_mgr.supportsAudio(model)) {
            callback(formatErrorResponse(
                "Model '" + model + "' does not support audio input.",
                "invalid_request_error", k400BadRequest, "unsupported_modality"));
            return;
        }

        // Extract optional user hint ID
        std::string user_hint_id;
        if (body.contains("id") && !body["id"].is_null()) {
            user_hint_id = body["id"].get<std::string>();
        }

        BeginChatTurnResult turn =
            store_->beginTurn(messages, body, model, user_hint_id);
        if (!turn.ok) {
            callback(formatErrorResponse(
                turn.error_message.empty()
                    ? "Failed to create or find session"
                    : turn.error_message,
                "invalid_request_error",
                k409Conflict
            ));
            return;
        }
        if (turn.replay_result.has_value()) {
            callback(stream
                ? buildReplayStreamResponse(turn, turn.replay_result.value())
                : buildReplayResponse(turn, turn.replay_result.value()));
            return;
        }
        active_turn = turn;

        LOG_INFO << "Chat completion request: session=" << turn.completion_id
                 << " model=" << model << " stream=" << stream
                 << " is_new=" << turn.is_new;

        // The client-supplied complete conversation remains authoritative.
        CreateChatCompletionRequest forge_request;
        forge_request.model = model;
        forge_request.messages = messages;  // Full conversation from client
        forge_request.stream = stream;

        // Copy optional parameters
        if (body.contains("temperature") && !body["temperature"].is_null()) {
            forge_request.temperature = body["temperature"].get<float>();
        }
        if (body.contains("max_tokens") && !body["max_tokens"].is_null()) {
            forge_request.max_completion_tokens = body["max_tokens"].get<int>();
        }
        if (body.contains("top_p") && !body["top_p"].is_null()) {
            forge_request.top_p = body["top_p"].get<float>();
        }
        if (body.contains("top_k") && !body["top_k"].is_null()) {
            forge_request.top_k = body["top_k"].get<int>();
        }
        if (body.contains("frequency_penalty") && !body["frequency_penalty"].is_null()) {
            forge_request.frequency_penalty = body["frequency_penalty"].get<float>();
        }
        if (body.contains("presence_penalty") && !body["presence_penalty"].is_null()) {
            forge_request.presence_penalty = body["presence_penalty"].get<float>();
        }
        if (body.contains("repetition_penalty") && !body["repetition_penalty"].is_null()) {
            forge_request.repetition_penalty = body["repetition_penalty"].get<float>();
        }
        if (body.contains("reasoning_effort") && !body["reasoning_effort"].is_null()) {
            forge_request.reasoning_effort = body["reasoning_effort"].get<std::string>();
        }
        if (body.contains("tools") && !body["tools"].is_null()) {
            forge_request.tools = body["tools"];
        }
        if (body.contains("user") && !body["user"].is_null()) {
            forge_request.user = body["user"].get<std::string>();
        }
        if (body.contains("priority") && !body["priority"].is_null() && body["priority"].is_string()) {
            forge_request.priority = qai_forge::runtimePriorityFromString(body["priority"].get<std::string>());
        }

        // Keep backend execution sessions isolated from other Chat sessions.
        forge_request.user = turn.completion_id;

        // Route to streaming or non-streaming handler
        if (stream) {
            handleStreamingRequest(
                turn, forge_request, body, std::move(callback));
        } else {
            handleNonStreamingRequest(
                turn, forge_request, body, std::move(callback));
        }

    } catch (const json::exception& e) {
        if (active_turn.has_value()) {
            store_->abortTurn(
                active_turn->completion_id, active_turn->turn_id);
        }
        LOG_ERROR << "JSON parse error in createChatCompletion: " << e.what();
        callback(formatErrorResponse(
            std::string("Invalid JSON: ") + e.what(),
            "invalid_request_error",
            k400BadRequest
        ));
    } catch (const std::exception& e) {
        if (active_turn.has_value()) {
            store_->abortTurn(
                active_turn->completion_id, active_turn->turn_id);
        }
        LOG_ERROR << "Exception in createChatCompletion: " << e.what();
        callback(formatErrorResponse(
            std::string("Internal error: ") + e.what(),
            "internal_error",
            k500InternalServerError
        ));
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Streaming Handler
// ─────────────────────────────────────────────────────────────────────────────

void ChatCompletionsController::handleStreamingRequest(
    const BeginChatTurnResult& turn,
    const CreateChatCompletionRequest& request,
    const json& request_body,
    std::function<void(const HttpResponsePtr&)>&& callback
) {
    auto stream_resp = HttpResponse::newAsyncStreamResponse(
        [turn, request, request_body, this](drogon::ResponseStreamPtr stream_ptr) {
            // Convert to shared_ptr for lambda capture
            auto stream = std::shared_ptr<drogon::ResponseStream>(std::move(stream_ptr));

            // Setup qai-forge callbacks
            StreamCallbacks callbacks;

            // Accumulated content for session update
            auto accumulated_content = std::make_shared<std::string>();
            auto accumulated_tool_calls = std::make_shared<json>();
            auto has_tool_calls = std::make_shared<bool>(false);

            // send() only reports a closed connection once the IO loop has
            // processed the close event, so this is best-effort; once it
            // fires, stop sending and cancel the job.
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            auto trySend = [stream, cancelled,
                             completion_id = turn.completion_id](
                                const std::string& data) {
                if (cancelled->load()) return;
                if (!stream->send(data) && !cancelled->exchange(true)) {
                    qai_forge::QaiForge::getInstance().cancel(completion_id);
                }
            };

            callbacks.onToken = [stream, turn, accumulated_content,
                                 accumulated_tool_calls,
                                 has_tool_calls, trySend](const StreamChunk& chunk) {
                // Accumulate content
                if (chunk.content_delta) {
                    *accumulated_content += *chunk.content_delta;
                }

                // Build delta object
                json delta_obj = json::object();
                if (chunk.role.has_value()) {
                    delta_obj["role"] = *chunk.role;
                }
                if (chunk.content_delta.has_value()) {
                    delta_obj["content"] = *chunk.content_delta;
                }
                if (chunk.tool_calls.has_value() && chunk.tool_calls->is_array()
                        && !chunk.tool_calls->empty()) {
                    delta_obj["tool_calls"] = *chunk.tool_calls;
                    *has_tool_calls = true;
                }

                // Skip empty deltas (nothing to send to client)
                if (delta_obj.empty()) {
                    return;
                }

                // Format as OpenAI chat completion chunk
                json chunk_json = {
                    {"id", turn.completion_id},
                    {"object", "chat.completion.chunk"},
                    {"created", std::time(nullptr)},
                    {"model", turn.model},
                    {"choices", json::array({
                        {
                            {"index", 0},
                            {"delta", delta_obj},
                            {"finish_reason", nullptr}
                        }
                    })}
                };

                // Send as SSE
                std::string sse = "data: " + chunk_json.dump() + "\n\n";
                trySend(sse);
            };

            callbacks.onComplete = [stream, turn, request_body, accumulated_content,
                                    accumulated_tool_calls, has_tool_calls,
                                    trySend, this](
                const StandardResponse& final_response
            ) {
                // Use final response content if available
                if (final_response.content) {
                    *accumulated_content = *final_response.content;
                }

                // Build assistant message
                json assistant_msg = {
                    {"role", "assistant"},
                    {"content", *accumulated_content}
                };

                // Handle tool calls
                if (final_response.tool_calls && !final_response.tool_calls->empty()) {
                    assistant_msg["tool_calls"] = *final_response.tool_calls;
                    *has_tool_calls = true;
                }

                json replay_result = {
                    {"content", *accumulated_content},
                    {"finish_reason", final_response.finish_reason},
                    {"prompt_tokens", final_response.prompt_tokens},
                    {"completion_tokens", final_response.completion_tokens},
                    {"total_tokens", final_response.total_tokens}
                };
                if (final_response.prompt_audio_tokens > 0) {
                    replay_result["audio_tokens"] = final_response.prompt_audio_tokens;
                }
                if (*has_tool_calls && final_response.tool_calls.has_value()) {
                    replay_result["tool_calls"] = *final_response.tool_calls;
                }

                if (!store_->completeTurn(
                        turn.completion_id, turn.turn_id, assistant_msg,
                        request_body, replay_result)) {
                    LOG_WARN << "Discarding late streaming completion for session "
                             << turn.completion_id;
                    stream->close();
                    return;
                }

                // Send final chunk with finish_reason
                json final_delta = json::object();
                if (*has_tool_calls && final_response.tool_calls.has_value()) {
                    json tool_calls_delta = json::array();
                    int tool_index = 0;
                    for (const auto& tool_call : *final_response.tool_calls) {
                        const json function = tool_call.value(
                            "function", json::object());
                        tool_calls_delta.push_back({
                            {"index", tool_index++},
                            {"id", tool_call.value("id", "")},
                            {"type", tool_call.value("type", "function")},
                            {"function", {
                                {"name", function.value("name", "")},
                                {"arguments", function.value("arguments", "")}
                            }}
                        });
                    }
                    final_delta["tool_calls"] = std::move(tool_calls_delta);
                }

                json final_chunk = {
                    {"id", turn.completion_id},
                    {"object", "chat.completion.chunk"},
                    {"created", std::time(nullptr)},
                    {"model", turn.model},
                    {"choices", json::array({
                        {
                            {"index", 0},
                            {"delta", final_delta},
                            {"finish_reason", final_response.finish_reason}
                        }
                    })}
                };

                std::string final_sse = "data: " + final_chunk.dump() + "\n\n";
                trySend(final_sse);

                std::string done_sse = "data: [DONE]\n\n";
                trySend(done_sse);
                stream->close();

                LOG_INFO << "Streaming completed for session "
                         << turn.completion_id;
            };

            callbacks.onError = [stream, turn, trySend, this](const GenAIException& error) {
                store_->abortTurn(turn.completion_id, turn.turn_id);
                LOG_ERROR << "Streaming error for session " << turn.completion_id
                          << ": " << error.message;

                json error_chunk = {
                    {"error", {
                        {"message", error.message},
                        {"type", qai_forge::errors::httpStatusFor(error.code) >= 500
                            ? "server_error"
                            : "invalid_request_error"},
                        {"code", qai_forge::errors::wireCodeFor(error.code)}
                    }}
                };

                std::string error_sse = "data: " + error_chunk.dump() + "\n\n";
                trySend(error_sse);
                stream->close();
            };

            callbacks.onCancelled = [stream, turn, this]() {
                store_->abortTurn(turn.completion_id, turn.turn_id);
                LOG_INFO << "Streaming cancelled for session "
                         << turn.completion_id;
                stream->close();
            };

            // Start generation
            try {
                GenerateOptions options =
                    makeChatGenerateOptions(turn, request.messages);

                qai_forge::QaiForge::getInstance().generateStream(
                    request,
                    callbacks,
                    options
                );

            } catch (const GenAIException& e) {
                callbacks.onError(e);
            } catch (const std::exception& e) {
                GenAIException error(
                    GenAIErrorCode::INTERNAL_ERROR,
                    e.what()
                );
                callbacks.onError(error);
            }
        }
    );

    // Set headers
    stream_resp->setStatusCode(k200OK);
    stream_resp->setContentTypeString("text/event-stream");
    stream_resp->addHeader("Cache-Control", "no-cache");
    stream_resp->addHeader("Connection", "keep-alive");
    stream_resp->addHeader("Access-Control-Allow-Origin", "*");

    callback(stream_resp);
}

// ─────────────────────────────────────────────────────────────────────────────
// Non-Streaming Handler
// ─────────────────────────────────────────────────────────────────────────────

void ChatCompletionsController::handleNonStreamingRequest(
    const BeginChatTurnResult& turn,
    const CreateChatCompletionRequest& request,
    const json& request_body,
    std::function<void(const HttpResponsePtr&)>&& callback
) {
    // Run generate() on a background thread: it blocks for the full
    // duration of inference, which would otherwise pin a Drogon IO thread.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([this, turn, request, request_body, loop,
                 callback]() mutable {
        HttpResponsePtr response;
        try {
            // Prepare options
            GenerateOptions options =
                makeChatGenerateOptions(turn, request.messages);

            // Synchronous generation
            auto gen_response = qai_forge::QaiForge::getInstance().generate(request, options);

            // Build assistant message
            json assistant_msg = {
                {"role", "assistant"}
            };

            if (gen_response.content) {
                assistant_msg["content"] = *gen_response.content;
            } else {
                assistant_msg["content"] = "";
            }

            // Handle tool calls
            bool has_tool_calls = false;
            if (gen_response.tool_calls && !gen_response.tool_calls->empty()) {
                assistant_msg["tool_calls"] = *gen_response.tool_calls;
                has_tool_calls = true;
            }

            json replay_result = {
                {"content", getStringOrDefault(assistant_msg, "content")},
                {"finish_reason", gen_response.finish_reason},
                {"prompt_tokens", gen_response.prompt_tokens},
                {"completion_tokens", gen_response.completion_tokens},
                {"total_tokens", gen_response.total_tokens}
            };
            if (gen_response.prompt_audio_tokens > 0) {
                replay_result["audio_tokens"] = gen_response.prompt_audio_tokens;
            }
            if (has_tool_calls) {
                replay_result["tool_calls"] = *gen_response.tool_calls;
            }

            if (!store_->completeTurn(
                    turn.completion_id, turn.turn_id, assistant_msg,
                    request_body, replay_result)) {
                response = formatErrorResponse(
                    "Chat completion was cancelled or deleted",
                    "invalid_request_error",
                    k409Conflict);
            } else {
                // Build usage object separately to avoid nested initializer issues
                json usage_obj = buildUsage(gen_response.prompt_tokens,
                                           gen_response.completion_tokens,
                                           gen_response.total_tokens,
                                           gen_response.prompt_audio_tokens);

                // Format OpenAI-compatible response
                json response_json = {
                    {"id", turn.completion_id},
                    {"object", "chat.completion"},
                    {"created", std::time(nullptr)},
                    {"model", turn.model},
                    {"choices", json::array({
                        {
                            {"index", 0},
                            {"message", assistant_msg},
                            {"finish_reason", gen_response.finish_reason}
                        }
                    })},
                    {"usage", usage_obj}
                };

                response = HttpResponse::newHttpResponse();
                response->setBody(response_json.dump());
                response->setContentTypeCode(CT_APPLICATION_JSON);
                response->addHeader("Access-Control-Allow-Origin", "*");

                LOG_INFO << "Non-streaming completed for session "
                         << turn.completion_id;
            }

        } catch (const GenAIException& e) {
            store_->abortTurn(turn.completion_id, turn.turn_id);
            LOG_ERROR << "Generation error for session " << turn.completion_id
                      << ": " << e.message;

            response = formatErrorResponse(
                e.message,
                qai_forge::errors::httpStatusFor(e.code) >= 500
                    ? "server_error" : "invalid_request_error",
                static_cast<HttpStatusCode>(qai_forge::errors::httpStatusFor(e.code)),
                qai_forge::errors::wireCodeFor(e.code)
            );

        } catch (const std::exception& e) {
            store_->abortTurn(turn.completion_id, turn.turn_id);
            LOG_ERROR << "Exception in handleNonStreamingRequest: " << e.what();

            response = formatErrorResponse(
                std::string("Internal error: ") + e.what(),
                "internal_error",
                k500InternalServerError
            );
        }
        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

// ─────────────────────────────────────────────────────────────────────────────
// DELETE /v1/chat/completions/{id}
// ─────────────────────────────────────────────────────────────────────────────

void ChatCompletionsController::deleteChatCompletion(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& completion_id
) {
    // Handle CORS preflight
    if (req->method() == Options) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k204NoContent);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        resp->addHeader("Access-Control-Allow-Methods", "DELETE, OPTIONS");
        resp->addHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
        callback(resp);
        return;
    }

    try {
        // Find session
        std::optional<ChatSession> session = store_->getSession(completion_id);
        if (!session.has_value()) {
            callback(formatErrorResponse(
                "Session not found",
                "not_found_error",
                k404NotFound
            ));
            return;
        }

        // Cancel active job if any
        if (!session->active_turn_id.empty()) {
            qai_forge::QaiForge::getInstance().cancel(completion_id);
        }

        // Delete session
        store_->deleteSession(completion_id);
        QaiForge::getInstance().releaseConversation(
            kChatMemoryNamespace, completion_id);

        // Return success
        json response_json = {
            {"id", completion_id},
            {"object", "chat.completion"},
            {"deleted", true}
        };

        auto resp = HttpResponse::newHttpResponse();
        resp->setBody(response_json.dump());
        resp->setContentTypeCode(CT_APPLICATION_JSON);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        callback(resp);

        LOG_INFO << "Deleted session " << completion_id;

    } catch (const std::exception& e) {
        LOG_ERROR << "Exception in deleteChatCompletion: " << e.what();

        callback(formatErrorResponse(
            std::string("Internal error: ") + e.what(),
            "internal_error",
            k500InternalServerError
        ));
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/cancel/{id}
// ─────────────────────────────────────────────────────────────────────────────

void ChatCompletionsController::cancelChatCompletion(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& completion_id
) {
    // Handle CORS preflight
    if (req->method() == Options) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k204NoContent);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        resp->addHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
        resp->addHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
        callback(resp);
        return;
    }

    try {
        // Find session
        std::optional<ChatSession> session = store_->getSession(completion_id);
        if (!session.has_value()) {
            callback(formatErrorResponse(
                "Session not found",
                "not_found_error",
                k404NotFound
            ));
            return;
        }

        // Cancel active job
        bool cancelled = false;
        if (!session->active_turn_id.empty()) {
            cancelled = qai_forge::QaiForge::getInstance().cancel(completion_id);
            if (cancelled) {
                store_->abortTurn(
                    completion_id, session->active_turn_id);
            }
        }

        // Return result
        json response_json = {
            {"id", completion_id},
            {"object", "chat.completion"},
            {"cancelled", cancelled}
        };

        auto resp = HttpResponse::newHttpResponse();
        resp->setBody(response_json.dump());
        resp->setContentTypeCode(CT_APPLICATION_JSON);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        callback(resp);

        LOG_INFO << "Cancel request for session " << completion_id
                 << ": " << (cancelled ? "success" : "no active job");

    } catch (const std::exception& e) {
        LOG_ERROR << "Exception in cancelChatCompletion: " << e.what();

        callback(formatErrorResponse(
            std::string("Internal error: ") + e.what(),
            "internal_error",
            k500InternalServerError
        ));
    }
}
