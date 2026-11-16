// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// Decision-model prefill, score reads, and result collection.
// Media handling lives here because it requires mtmd.

#include "DecisionPrompt.h"
#include "qai_forge/decision/DecisionScoring.h"

#include "llama.h"

#ifdef QAI_FORGE_LLAMACPP_MTMD
#include "mtmd.h"
#endif

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace qai_forge::llamacpp_decision {

using json = nlohmann::ordered_json;

// Session handles used during execution.
struct DecisionExecContext {
    llama_context*      ctx   = nullptr;
    const llama_model*   model = nullptr;
    const llama_vocab*   vocab = nullptr;
#ifdef QAI_FORGE_LLAMACPP_MTMD
    mtmd_context* mtmd_ctx = nullptr; // nullptr if no mmproj was loaded
#endif
};

// Runs each question and variant; media URLs must be validated by the caller.
// out_input_tokens counts all positions fed to the model. Throws on failure.
json executeDecisionRequest(DecisionExecContext& exec,
                             const DecisionTypeInfo& info,
                             const std::vector<DecisionQuestionSpec>& questions,
                             const json& state,
                             const json& decision,
                             const std::vector<DecisionMediaRef>& media_refs,
                             long long& out_input_tokens);

} // namespace qai_forge::llamacpp_decision
