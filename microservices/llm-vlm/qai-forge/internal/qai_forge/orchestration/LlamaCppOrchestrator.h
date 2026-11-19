// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#ifdef QAI_FORGE_BUILD_LLAMACPP

#include "qai_forge/orchestration/IGenerativeOrchestrator.h"
#include "qai_forge/orchestration/IDecisionOrchestrator.h"
#include "qai_forge/InternalDTOs.h"
#include <nlohmann/json.hpp>
#include "qai_forge/utils/MediaUtils.h"
#include <cstdint>
#include <string>
#include <vector>

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// LlamaCppOrchestrator — concrete qai_forge::IGenerativeOrchestrator
// implementation for the direct-libllama LlamaCppBackend. Structurally
// similar to LiteRTLMOrchestrator: merges response history into messages,
// applies context eviction, delegates generation to
// LlamaCppBackend::generateStructured().
//
// Tool-call parsing is delegated to the model-family ModelAdapter via
// ModelAdapterFactory::getAdapter(model_id). Thinking/reasoning support is
// read from ModelConfigManager (ModelConfig::supports_thinking/
// thinking_start_tag/thinking_end_tag), resolved per-file at discovery
// time — see ModelConfigManager::scanModelBundles()'s .gguf block.
// ─────────────────────────────────────────────────────────────────────────────
class LlamaCppOrchestrator : public qai_forge::IGenerativeOrchestrator,
                             public IDecisionOrchestrator {
public:
    LlamaCppOrchestrator() = default;
    ~LlamaCppOrchestrator() override = default;

    qai_forge::OrchestratorCapabilities capabilities() const override {
        return {true, true};
    }

    std::unique_ptr<qai_forge::PreparedGenerationState> prepare(
        const CreateChatCompletionRequest& request,
        const qai_forge::ConversationMemorySnapshot& memory,
        const std::string& session_id) const override;

    StandardResponse execute(
        const qai_forge::GenerationJobInfo& info,
        qai_forge::PreparedGenerationState& prepared,
        qai_forge::IGenerativeBackend& backend,
        std::function<void(const StreamChunk&)> on_token) const override;

    DecisionInferenceResult executeDecision(
        const DecisionExecutionInfo& info,
        const DecisionInferenceRequest& request,
        qai_forge::IGenerativeBackend& backend) const override;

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

    // prepare() drops the oldest turns when the prompt estimate exceeds the
    // threshold, and keeps dropping until it is at or below the target. The
    // gap keeps the prompt prefix stable between compactions (KV reuse).
    static constexpr float kCompactionThreshold = 0.70f;
    static constexpr float kCompactionTarget = 0.50f;
};

#endif // QAI_FORGE_BUILD_LLAMACPP
