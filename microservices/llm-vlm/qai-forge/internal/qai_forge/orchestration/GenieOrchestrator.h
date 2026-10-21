// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#ifdef QAI_FORGE_BUILD_GENIE

#include "qai_forge/orchestration/IGenerativeOrchestrator.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/backend/IGenerativeBackend.h"

#include "minja/chat-template.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class ConversationSession;

// ─────────────────────────────────────────────────────────────────────────────
// GenieOrchestrator — Genie-specific generative orchestrator implementation
//
// Internal, qai-forge-owned implementation of the public
// qai_forge::IGenerativeOrchestrator interface for the Qualcomm GenIE SDK
// backend. This header stays internal — a third party implementing a new
// orchestrator only needs qai_forge/orchestration/IGenerativeOrchestrator.h
// (public) and never needs to see this class, exactly as Qwen25Adapter.h /
// GemmaAdapter.h (internal, concrete) relate to ModelAdapter.h (public,
// interface) in the adapters plugin pattern.
//
// Genie-specific responsibilities:
//   1. Universal post-inference KV reset via backend.resetKvAsync() — called
//      immediately after every generate() / generateVlm() so the reset runs
//      concurrently with returning the response to the HTTP layer.
//   2. Slot-based prompt assembly — system / summary / history slots with
//      proportional token ceilings scaled to the model's context window.
//   3. Genie-specific reasoning budget calculation via ReasoningBudgetCalculator.
//
// The request flows through a clean pipeline:
//   prepare()  — Step 1: extract/validate request
//               Step 2: rehydrate a transient ConversationSession from the
//                       public ConversationMemorySnapshot (summary/facts)
//               Step 3: prompt construction, reasoning budget, vision
//                       preprocessing — all stashed in PreparedState
//   execute()  — Step 4: run inference → ReasoningRouter → yield DTOs
//   postTurn() — Step 5: summarization / fact extraction / eviction
// ─────────────────────────────────────────────────────────────────────────────
class GenieOrchestrator : public qai_forge::IGenerativeOrchestrator {
public:
    GenieOrchestrator();

    std::unique_ptr<qai_forge::PreparedGenerationState> prepare(
        const CreateChatCompletionRequest& request,
        const qai_forge::ConversationMemorySnapshot& memory,
        const std::string& session_id) const override;

    StandardResponse execute(
        const qai_forge::GenerationJobInfo& info,
        qai_forge::PreparedGenerationState& prepared,
        qai_forge::IGenerativeBackend& backend,
        std::function<void(const StreamChunk&)> on_token) const override;

    std::optional<qai_forge::ConversationMemorySnapshot> postTurn(
        const qai_forge::GenerationJobInfo& info,
        qai_forge::PreparedGenerationState& prepared,
        const StandardResponse& response,
        qai_forge::IGenerativeBackend& backend) const override;

private:
    // Concrete prepared-state subclass — opaque to all scheduler and
    // OrchestratorAdapter code, which only ever hold a
    // unique_ptr<qai_forge::PreparedGenerationState>.
    struct PreparedState;

    GenieOrchestrator(const GenieOrchestrator&) = delete;
    GenieOrchestrator& operator=(const GenieOrchestrator&) = delete;

    void validateRequest(const CreateChatCompletionRequest& request) const;

    /**
     * Build the compacted context prompt for the inference worker by
     * rendering the model's own Jinja chat template (via minja) from an
     * assembled OpenAI-style `messages` array. See the .cpp for the
     * message-assembly and polyfill-override rationale.
     *
     * Falls back to buildLegacyPrompt() when the bundle has no usable Jinja
     * chat_template but does have the legacy prefix/suffix
     * metadata.json/geniex.json "genie"."chat_template" config — throws
     * GenAIException only if neither is available, or if rendering itself
     * throws.
     *
     * @param has_tool_response Whether the submitted round contains tool output.
     */
    std::string buildContextPrompt(const ConversationSession& session,
                                   const CreateChatCompletionRequest& request,
                                   int thinking_budget = 0,
                                   int answer_budget = 0,
                                   bool has_tool_response = false) const;

    /**
     * Reduced-capability fallback prompt builder for bundles that ship only
     * the legacy prefix/suffix chat_template config (no Jinja template at
     * all, in either the embedded tokenizer_config.json or standalone
     * chat_template.jinja form). Flattens system/history/current-turn
     * messages through the config's prefix/suffix strings.
     *
     * Still follows the same slot design as buildContextPrompt() for Slot
     * 1 / 1.5 / 2 / 3 (system prompt, reasoning budget notice, tool-result
     * continuation steering, facts/summary) folded into the leading system
     * block — see buildContextPrompt() for the exact wording/conditions,
     * mirrored here verbatim.
     *
     * Deliberately does NOT replicate Jinja-path semantics beyond that: no
     * tool-call rendering, no per-message image placement beyond prepending
     * vision_start/vision_end markers for request.raw_images on the first
     * current-turn user message. This exists so bundles with only the
     * legacy format aren't unusable, not to match full Jinja fidelity.
     */
    std::string buildLegacyPrompt(const ConversationSession& session,
                                   const CreateChatCompletionRequest& request,
                                   const json& chat_template,
                                   int thinking_budget = 0,
                                   int answer_budget = 0,
                                   bool has_tool_response = false) const;

    /**
     * Lazily compiles the model's Jinja chat template (if any) into
     * chat_template_, caching the result for the lifetime of this
     * orchestrator instance (one instance per resident model — see
     * BackendFactory::createRuntimePair()).
     *
     * @return true if a template is available and compiled successfully —
     *         false means buildContextPrompt() falls back to
     *         buildLegacyPrompt() if available, else throws.
     */
    bool initJinjaIfNeeded(const std::string& model_id) const;

    StandardResponse executeBlockingPrepared(
        const qai_forge::GenerationJobInfo& info,
        PreparedState& prepared,
        qai_forge::IGenerativeBackend& backend) const;

    StandardResponse executeStreamingPrepared(
        const qai_forge::GenerationJobInfo& info,
        PreparedState& prepared,
        qai_forge::IGenerativeBackend& backend,
        const std::function<void(const StreamChunk&)>& on_token) const;

    std::pair<std::string, int> generateSummary(
        const ConversationSession& session,
        const std::vector<json>& messages_to_summarize,
        const std::string& model_id,
        int max_summary_tokens,
        qai_forge::IGenerativeBackend& backend) const;

    void extractFacts(ConversationSession& session,
                      const std::vector<json>& messages_to_extract,
                      const std::string& model_id,
                      qai_forge::IGenerativeBackend& backend) const;

    void postTurnProcessing(ConversationSession& session,
                            const std::string& model_id,
                            qai_forge::IGenerativeBackend& backend) const;

    // ── Jinja template state (lazily initialized, cached for this instance's
    // lifetime — one GenieOrchestrator instance per resident model) ──────────
    mutable std::string jinja_template_;
    mutable std::unique_ptr<minja::chat_template> chat_template_;
    mutable bool jinja_initialized_ = false;
    mutable std::mutex jinja_mutex_;
};

#endif // QAI_FORGE_BUILD_GENIE
