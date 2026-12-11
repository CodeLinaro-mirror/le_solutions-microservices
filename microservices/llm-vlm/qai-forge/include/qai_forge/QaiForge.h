// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/DecisionDTOs.h"
#include "qai_forge/dto/EmbeddingDTOs.h"
#include "qai_forge/dto/TensorDTOs.h"
#include <functional>
#include <memory>
#include <optional>
#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// QaiForge — Unified inference facade
//
// The single public entry point for all inference in qai-forge.
//
// Routing:
//   generate() / generateStream()  → generative models (LLM, VLM)
//                                    via internal scheduler pipeline
//   infer()                        → predictive models (classification,
//                                    detection, segmentation)
//                                    via the internal inference scheduler
//   decide()                       → decision models ("System One") — scores
//                                    caller-supplied options in one forward
//                                    pass, via the same generative scheduler
//                                    path as generate()
//
//   embed()                        → text/image embedding models
//                                    via dedicated scheduler lanes
//
// Future modalities (stubs — not yet implemented):
//   transcribe()   → audio-to-text (ASR)
//   synthesize()   → text-to-audio (TTS)
//
// Thread safety: all methods are thread-safe. Multiple callers may call
// generate() concurrently; the internal scheduler serializes per-model.
// ─────────────────────────────────────────────────────────────────────────────

namespace qai_forge {

enum class ConversationTurnOperation {
    Begin,
    Resume,
};

enum class ConversationParentPolicy {
    Latest,
    Explicit,
    Root,
};

/**
 * @brief Identifies one turn in an adapter-scoped conversation lineage.
 *
 * Callers must explicitly provide this reference to opt into QaiForge-owned
 * runtime memory. The namespace prevents identifiers from different protocol
 * adapters from sharing a lineage.
 */
struct ConversationReference {
    std::string namespace_id;
    std::string conversation_id;
    std::string turn_id;
    std::string parent_turn_id;
    ConversationTurnOperation operation = ConversationTurnOperation::Begin;
    ConversationParentPolicy parent_policy = ConversationParentPolicy::Latest;
};

// ─────────────────────────────────────────────────────────────────────────────
// GenerateOptions — Options for generative AI inference
//
// Passed to generate() and generateStream(). Most fields have sensible
// defaults; callers only need to set what they care about.
//
// Internal scheduler fields (kind, priority, skip_summarization_middleware)
// are set automatically by QaiForge based on which method is called.
// ─────────────────────────────────────────────────────────────────────────────
struct GenerateOptions {
    // Response identity (used by Responses API for tool-chain continuity)
    std::string response_id;
    std::string previous_response_id;
    std::string session_id;

    // Tool-call continuation flags (Responses API only)
    bool tool_output_submission = false;
    bool allow_tool_chain_fallback = false;

    // Explicit QaiForge-owned conversation lineage. An omitted reference keeps
    // the request stateless.
    std::optional<ConversationReference> conversation;

    // Internal MCP rounds reuse one logical conversation turn while each call
    // receives an independent scheduler job identity.
    bool internal_mcp_round = false;

};

// ─────────────────────────────────────────────────────────────────────────────
// StreamCallbacks — Callbacks for async streaming inference
//
// All callbacks are invoked from a background thread (ModelRuntime's executor).
// Callers are responsible for marshaling to their event loop if needed.
// ─────────────────────────────────────────────────────────────────────────────
struct StreamCallbacks {
    // Called for each token/chunk as it arrives (from background thread)
    std::function<void(const StreamChunk&)> onToken;

    // Called when generation completes successfully (from background thread)
    std::function<void(const StandardResponse&)> onComplete;

    // Called if generation fails (from background thread)
    std::function<void(const GenAIException&)> onError;

    // Called if generation is cancelled (from background thread)
    std::function<void()> onCancelled;
};

// ─────────────────────────────────────────────────────────────────────────────
// QaiForge — Unified inference facade
// ─────────────────────────────────────────────────────────────────────────────
class QaiForge {
public:
    static QaiForge& getInstance();

    // ── Generative AI (LLM / VLM) ─────────────────────────────────────────────

    /**
     * Run a blocking generative inference request.
     *
     * Submits the request to the internal scheduler, which manages model
     * residency, queuing, and per-model serialization. Blocks until the
     * response is complete.
     *
     * @param request  Chat completion request (model, messages, params).
     * @param options  Optional: response identity, session, tool-chain flags.
     * @return         Complete StandardResponse with content, tool_calls, usage.
     * @throws GenAIException on model-not-found, queue-full, or inference error.
     */
    StandardResponse generate(
        const CreateChatCompletionRequest& request,
        const GenerateOptions& options = {});

    /**
     * Run an async streaming generative inference request.
     *
     * This method returns immediately after submitting the request to the
     * scheduler. Tokens are delivered via callbacks as they arrive from a
     * background thread. Callers are responsible for marshaling callbacks
     * to their event loop if needed (e.g., using Drogon's queueInLoop).
     *
     * @param request    Chat completion request (stream field set automatically).
     * @param callbacks  Callbacks invoked from background thread as generation proceeds.
     * @param options    Optional: response identity, session, tool-chain flags.
     * @throws GenAIException on model-not-found or queue-full (before async execution).
     *
     * Note: Errors during generation are reported via callbacks.onError, not thrown.
     */
    void generateStream(
        const CreateChatCompletionRequest& request,
        StreamCallbacks callbacks,
        const GenerateOptions& options = {});

    // ── Predictive AI (classification / detection / segmentation) ─────────────

    /**
     * Run a predictive AI tensor inference request.
     *
     * Routes to the correct backend (QNN, SNPE, LiteRT) based on the model's
     * "runtime" field in metadata.json. Stateless — no session, no queuing.
     *
     * @param request  Input tensors (raw bytes) + model ID + output names.
     *                 Input tensors may borrow transport buffers (see
     *                 InputTensor::setView); infer() blocks until the backend
     *                 has finished reading them.
     * @return         Output tensors (raw bytes) + inference stats.
     * @throws GenAIException on model-not-found or inference failure.
     *
     * The request is consumed (moved into the job), so pass it with
     * std::move; to keep using a request afterwards, copy it explicitly.
     */
    TensorInferenceResponse infer(TensorInferenceRequest&& request);

    // ── Decision models ("System One") ─────────────────────────────────────────

    /** Scores fixed options in one pass and returns ordered answers.
     * Throws GenAIException for unsupported models or inference errors.
     */
    DecisionResponse decide(DecisionRequest request);

    // ── Embeddings ────────────────────────────────────────────────────────────

    /**
     * Produce one embedding vector per batched text/image input.
     *
     * This is a blocking, stateless operation. The embedding scheduler manages
     * warm model residency, bounded per-model queues, and backend isolation.
     */
    EmbeddingResponse embed(const EmbeddingRequest& request);

    // ── Future modalities (not yet implemented) ───────────────────────────────
    //
    // AudioResponse transcribe(const AudioRequest& request);
    //     → ASR: audio bytes → text transcript
    //
    // AudioResponse synthesize(const TextToSpeechRequest& request);
    //     → TTS: text → audio bytes
    //

    // ── Lifecycle ─────────────────────────────────────────────────────────────

    /**
     * Start the internal scheduler (must be called once at startup).
     * Safe to call multiple times — subsequent calls are no-ops.
     */
    void start();

    /**
     * Shut down the internal scheduler gracefully.
     * @param force  If true, abort in-flight requests immediately.
     */
    void shutdown(bool force = false);

    /**
     * Cancel an in-flight generative request by response_id.
     * @return true if the request was found and cancelled.
     */
    bool cancel(const std::string& response_id);

    // Non-mutating cancel check, e.g. between MCP tool-call rounds.
    bool isCancelled(const std::string& response_id) const;

    /** @brief Release one turn and all of its descendants. */
    bool releaseConversationSubtree(const ConversationReference& reference);

    /** @brief Release all private runtime memory for a scoped conversation. */
    bool releaseConversation(const std::string& namespace_id,
                             const std::string& conversation_id);

    /**
     * Release per-session Conversation API state for one model's backend
     * (e.g. LiteRT-LM's persistent KV cache session). Called when a chat
     * session ends (DELETE /v1/chat/completions/{id}, DELETE
     * /v1/responses/{id}, or a WebSocket/gRPC-equivalent teardown).
     *
     * Scoped to model_id — looks up only that model's resident ModelRuntime
     * rather than broadcasting to every loaded model, since a session's
     * per-request backend state (if any) only ever lives on the one model
     * that session actually used. No-op if model_id has no resident runtime,
     * or if that model's backend does not support per-session state.
     *
     * @param model_id    The model the session was using (ChatSession::model /
     *                    StoredResponse::model). If empty, this is a no-op.
     * @param session_id  The session/completion/response ID to release.
     */
    void clearSession(const std::string& model_id, const std::string& session_id);

    /**
     * Report which generative and predictive runtimes this specific build of
     * libqai_forge.so actually supports, computed at compile time from the
     * QAI_FORGE_BUILD_* flags this .so was built with.
     *
     * Intended for capability introspection by any consumer — in-repo or a
     * future standalone process sharing a rootfs with a libqai_forge.so
     * built by a different Docker stage with different flags — without
     * requiring build-time knowledge of which flags were used. Complements
     * the reactive GenAIException(INVALID_REQUEST) thrown by generate()/
     * infer() for unsupported runtimes with a proactive query.
     *
     * @return JSON string of the form:
     *   {"generative":["genie","litert_lm"],"predictive":["qnn","snpe"]}
     */
    std::string supportedRuntimes() const;

    /**
     * Return a JSON snapshot of live system resource usage and per-model
     * inference metrics (TTFT, tokens/sec, inter-token/stream latency,
     * VLM preprocessing time, total pipeline latency — each a moving
     * average over the last 100 requests for that model). Mirrors
     * chatcompletions' GET /v1/metrics shape:
     *   {"system": {...}, "models": {"<model_id>": {...}, ...}}
     *
     * @return JSON string; a field is omitted for a model until at least
     *         one request has supplied a value for it (e.g. ttft_ms/
     *         tokens_per_second stay absent for a model that has only
     *         served non-streaming requests so far).
     */
    std::string metricsSnapshot() const;

    QaiForge(const QaiForge&) = delete;
    QaiForge& operator=(const QaiForge&) = delete;

private:
    QaiForge();
    ~QaiForge();

    // Internal request orchestration and scheduler integration.
    // Forward-declared to keep scheduler headers out of the public API.
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace qai_forge
