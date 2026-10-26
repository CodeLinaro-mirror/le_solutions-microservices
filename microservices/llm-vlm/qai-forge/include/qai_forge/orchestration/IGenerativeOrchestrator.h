// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/backend/IGenerativeBackend.h"

#include <functional>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

// ─────────────────────────────────────────────────────────────────────────────
// qai_forge::IGenerativeOrchestrator — public, out-of-tree ("Level B")
// orchestrator ABI.
//
// This is the contract a third party implements to plug a new generative
// model-family orchestrator into qai-forge without access to qai-forge's
// source tree or internal scheduler plumbing.
//
// NOTE on naming: qai-forge also has an internal, scheduler-facing
// ::IGenerativeOrchestrator (global namespace, declared in
// internal/qai_forge/orchestration/IGenerativeOrchestrator.h) — that type
// carries MemoryTurnCommitToken/ConversationMemoryCoordinator capability
// tokens and a closed std::variant of prepared-request types that cannot be
// safely or practically exposed to a third-party .so. This public interface
// (qai_forge::IGenerativeOrchestrator, namespaced) is intentionally a
// different type with the same preferred name — disambiguated by namespace,
// not spelling. internal/qai_forge/orchestration/OrchestratorAdapter.{h,cpp}
// wraps any registered qai_forge::IGenerativeOrchestrator and implements the
// private ::IGenerativeOrchestrator on top of it, translating opaque
// PreparedGenerationState/ConversationMemorySnapshot values to/from the
// private scheduler types. A third-party implementation of this public
// interface never sees any of that.
//
// Backend registration (registerGenerative/registerPredictive on
// PluginRegistry) remains internal-only for now — this interface only
// covers the orchestrator half of a generative runtime plugin. Promoting
// backend registration itself to a public ABI is a follow-up phase.
// ─────────────────────────────────────────────────────────────────────────────

namespace qai_forge {

struct AudioMemoryEntry {
    std::string transcript;
    std::string language;
    std::uint64_t duration_ms = 0;
    std::string transcriber_model;
    std::string prompt_version;
    std::string source_turn_id;

    bool operator==(const AudioMemoryEntry& other) const {
        return transcript == other.transcript &&
               language == other.language &&
               duration_ms == other.duration_ms &&
               transcriber_model == other.transcriber_model &&
               prompt_version == other.prompt_version &&
               source_turn_id == other.source_turn_id;
    }
};

// ─────────────────────────────────────────────────────────────────────────────
// ConversationMemorySnapshot — public, renamed replacement for the internal
// GenieMemoryState DTO. Fields are 100% model-agnostic (rolling summary,
// extracted facts, eviction boundary, transcript integrity digest) — this is
// the full state an orchestrator may persist privately across turns of a
// QaiForge-owned conversation lineage (see qai_forge::ConversationReference).
//
// An orchestrator with no private per-turn memory (e.g. a stateless backend
// that always resends full context) simply never populates
// canonical_boundary/summary_content/facts and returns std::nullopt from
// postTurn() — see IGenerativeOrchestrator::postTurn()'s default.
// ─────────────────────────────────────────────────────────────────────────────
struct ConversationMemorySnapshot {
    std::string summary_content;
    int summary_token_count = 0;
    std::unordered_map<std::string, std::string> facts;
    std::size_t canonical_boundary = 0;
    std::string transcript_digest;
    std::unordered_map<std::string, AudioMemoryEntry> audio_memories;
};

// ─────────────────────────────────────────────────────────────────────────────
// PreparedGenerationState — opaque polymorphic base.
//
// Replaces the old closed std::variant<GeniePreparedRequest,
// LlamaCppPreparedRequest, LiteRTLMPreparedRequest> that lived directly on
// the internal GenerativeJob — that variant could never grow a 4th backend
// type without editing qai-forge's own header.
//
// Each orchestrator implementation defines its own private concrete
// subclass (e.g. GenieOrchestrator declares a private nested PreparedState
// struct) holding whatever fields it needs between prepare() and execute()/
// postTurn() — the final rendered prompt, generation sampling parameters,
// vision buffers, tool list, anything. Scheduler/runtime code (and the
// OrchestratorAdapter) only ever holds a unique_ptr<PreparedGenerationState>
// and passes it back to the same orchestrator instance opaquely; it never
// inspects the concrete type.
// ─────────────────────────────────────────────────────────────────────────────
struct PreparedGenerationState {
    virtual ~PreparedGenerationState() = default;

    // Time spent in prepare() on backend-specific preprocessing (e.g. VLM
    // image decode/resize), in milliseconds — std::nullopt if this
    // orchestrator does no such preprocessing. Read by the scheduler after
    // execute() returns to fold preprocessing time into per-model metrics
    // (see MetricsManager) alongside TTFT/tokens-per-second, which the
    // scheduler already times itself.
    virtual std::optional<float> preprocessingTimeMs() const { return std::nullopt; }
};

// ─────────────────────────────────────────────────────────────────────────────
// OrchestratorCapabilities — declared by each qai_forge::IGenerativeOrchestrator
// implementation.
//
// Mirrors qai_forge::BackendCapabilities' role on the backend side: a
// declarative, queryable set of flags rather than ad-hoc virtual methods,
// so callers (and future scheduler logic) can branch on capability instead
// of concrete orchestrator type. All three in-tree orchestrators
// (GenieOrchestrator, LiteRTLMOrchestrator, LlamaCppOrchestrator) are
// conversation-memory-aware and support postTurn(), so the defaults below
// match their behavior exactly — no orchestrator currently needs to
// override capabilities().
//
// These flags are load-bearing, not purely advisory: internal/qai_forge/
// orchestration/OrchestratorAdapter.{h,cpp} — the one piece of code that
// wraps every registered orchestrator before the scheduler ever touches
// it — reads capabilities() to decide whether to begin a conversation-
// memory turn in createJob() (requires_conversation_memory) and whether
// to dispatch postTurn() work at all in createPostTurnTask()
// (supports_post_turn). An orchestrator that overrides either flag to
// false will see the corresponding behavior actually skipped, not merely
// documented as skippable.
// ─────────────────────────────────────────────────────────────────────────────
struct OrchestratorCapabilities {
    // true  → this orchestrator may return a non-nullopt
    //          ConversationMemorySnapshot from postTurn() (summarization,
    //          fact extraction, context eviction, etc.) and the scheduler
    //          should schedule post-turn work for it.
    // false → postTurn() always returns std::nullopt; OrchestratorAdapter::
    //          createPostTurnTask() short-circuits to its no-op path
    //          (completeStructural/markAwaitingTool) and never calls
    //          postTurn() or dispatches work to PostTurnWorker for this
    //          orchestrator.
    bool supports_post_turn = true;

    // true  → prepare() meaningfully consumes the ConversationMemorySnapshot
    //          argument (i.e. this orchestrator participates in
    //          QaiForge-owned conversation memory). false → OrchestratorAdapter::
    //          createJob() never calls ConversationMemoryCoordinator::beginTurn()
    //          for this orchestrator, even if the caller supplied a
    //          ConversationReference — prepare() always receives a
    //          default-constructed (empty) ConversationMemorySnapshot.
    bool requires_conversation_memory = true;
};

// ─────────────────────────────────────────────────────────────────────────────
// GenerationJobInfo — identity/context fields an orchestrator needs during
// execute()/postTurn(), without exposing the internal scheduler's
// GenerativeJob type (which carries MemoryTurnCommitToken, JobKind/
// JobPriority, cancellation atomics, etc.).
// ─────────────────────────────────────────────────────────────────────────────
struct GenerationJobInfo {
    std::string job_id;
    std::string model_id;
    std::string session_id;
    std::string response_id;
    bool streaming = false;
};

// ─────────────────────────────────────────────────────────────────────────────
// IGenerativeOrchestrator — implement this to add a new generative
// model-family orchestrator.
// ─────────────────────────────────────────────────────────────────────────────
class IGenerativeOrchestrator {
public:
    virtual ~IGenerativeOrchestrator() = default;

    /**
     * Declare this orchestrator's capabilities. Default matches every
     * in-tree orchestrator's actual behavior (post-turn-capable,
     * conversation-memory-aware) — override only if a new orchestrator
     * genuinely differs (e.g. a stateless orchestrator with no private
     * per-turn memory at all).
     */
    virtual OrchestratorCapabilities capabilities() const {
        return {};
    }

    /**
     * Build the backend-specific prepared request from the raw caller
     * request and the rehydrated conversation memory (empty/default if the
     * caller did not opt into QaiForge-owned conversation memory for this
     * turn — see qai_forge::ConversationReference).
     *
     * This is where prompt assembly, reasoning-budget calculation, context
     * eviction, inline-image extraction, etc. happen — anything the
     * orchestrator needs to decide once per turn, before execute() runs.
     *
     * @param request    The raw chat completion request.
     * @param memory     Rehydrated private conversation memory for this
     *                   session (default-constructed/empty if the caller
     *                   did not opt into private memory for this request).
     * @param session_id Stable session identifier for this execution.
     * @return           Opaque prepared state passed back into execute()
     *                   and (optionally) postTurn() for the same job.
     */
    virtual std::unique_ptr<PreparedGenerationState> prepare(
        const CreateChatCompletionRequest& request,
        const ConversationMemorySnapshot& memory,
        const std::string& session_id) const = 0;

    /**
     * Run inference against the backend using the prepared state from
     * prepare(). on_token is non-null iff this is a streaming request —
     * call it zero or more times with partial StreamChunk deltas before
     * returning the final StandardResponse.
     */
    virtual StandardResponse execute(
        const GenerationJobInfo& info,
        PreparedGenerationState& prepared,
        qai_forge::IGenerativeBackend& backend,
        std::function<void(const StreamChunk&)> on_token) const = 0;

    /**
     * Optional post-turn bookkeeping — summarization, fact extraction,
     * context eviction, or any other work the orchestrator wants to run
     * AFTER execute() has returned and the response has already been
     * delivered to the caller. Called on a dedicated worker thread, never
     * blocking the response path.
     *
     * Return the updated ConversationMemorySnapshot to persist it for the
     * next turn in this conversation lineage, or std::nullopt if nothing
     * changed (or this orchestrator has no private per-turn memory at all —
     * the default implementation below covers that case; most backends
     * never need to override this).
     */
    virtual std::optional<ConversationMemorySnapshot> postTurn(
        const GenerationJobInfo& info,
        PreparedGenerationState& prepared,
        const StandardResponse& response,
        qai_forge::IGenerativeBackend& backend) const {
        (void)info;
        (void)prepared;
        (void)response;
        (void)backend;
        return std::nullopt;
    }
};

} // namespace qai_forge
