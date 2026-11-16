// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// Decision-model type resolution, request validation, prompt rendering, and
// token/read-plan construction.
// Supports the in-scope upstream decision types.
// Media tokenization stays in DecisionExec so this module avoids an mtmd link.

#include "qai_forge/decision/DecisionScoring.h"

#include "llama.h"
#include "common/chat.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace qai_forge::llamacpp_decision {

using json = nlohmann::ordered_json;

// Identifies decision types this worker recognizes but does not implement.
struct DecisionNotImplemented : std::runtime_error {
    explicit DecisionNotImplemented(const std::string& msg) : std::runtime_error(msg) {}
};

// Model metadata initialized once per worker session.
struct DecisionTypeInfo {
    common_decision_type type = COMMON_DECISION_TYPE_NONE;
    std::shared_ptr<const common_chat_template> tmpl; // the "systemone" template

    std::map<std::string, float> temperatures;             // "<type>" or "<type>.<bucket>" or "image"
    std::map<std::size_t, std::vector<float>> score_bias;   // by number of levels (n_outputs)

    std::size_t n_options_max   = 0;
    bool        noul_true_first = false; // noul options are [true, false] instead of [false, true]
    bool        choice_sorted   = false; // choice options are sorted by key (none of the in-scope types set this)
    bool        canonical_legend = false; // non-string score descriptions are dumped as canonical JSON text

    // OPENJEV, LEV, PPLX_DECIDER, VLLM_D3, GRANITE_SWITCH
    std::vector<llama_token> labels;
    std::vector<std::string> label_texts; // Text labels exposed in the prompt

    // LAYA, KEV, LFM2_D1_OMNI
    llama_token token_marker    = LLAMA_TOKEN_NULL;
    llama_token token_sep       = LLAMA_TOKEN_NULL; // LAYA only
    std::string text_marker;                        // LAYA marker text, removed from input
    std::size_t max_head_tokens   = 0;               // LAYA only
    std::size_t max_option_tokens = 48;              // LAYA only

    // LFM3_D1 token spellings, longest first, escaped in rendered text.
    std::vector<std::string> quoted_spellings;
    std::string              quoted_first; // Leading bytes used to find spellings

    bool canUseImages() const;
    bool nullStateAllowed() const;
    bool isLfm3D1() const { return type == COMMON_DECISION_TYPE_LFM3_D1 || type == COMMON_DECISION_TYPE_LFM3_D1_OMNI; }

    // Selects model-specific scoring formulas.
    DecisionModelType scoringType() const;
};

// True when instructions contain spoken audio; supported by LFM3_D1_OMNI.
bool decisionIsSpoken(const json& instructions);

// Initializes supported types; throws for unsupported types or invalid metadata.
DecisionTypeInfo initDecisionType(const llama_model* model, const llama_vocab* vocab);

// One option in model-output order.
struct DecisionOptionSpec {
    std::string key;
    json description; // null if not provided
};

struct DecisionQuestionSpec {
    std::string name; // Caller-supplied question key.
    DecisionQuestionKind type;
    json instructions;
    std::vector<DecisionOptionSpec> options; // in model-output order
};

struct DecisionMediaRef {
    std::size_t index = 0;
    std::string kind;
    const std::uint8_t* data = nullptr;
    std::size_t len = 0;
};

// Parses questions and throws std::invalid_argument on invalid request data.
std::vector<DecisionQuestionSpec> parseDecisionQuestions(const DecisionTypeInfo& info, const json& body);

// Applies the null-state check and returns state unchanged.
json parseDecisionState(const DecisionTypeInfo& info, const json& body);

// Validate IPC references before accessing shared memory.
void validateDecisionMedia(const DecisionTypeInfo& info,
                           const json& decision,
                           const std::vector<DecisionMediaRef>& media_refs);

// Escapes special-token spellings in caller-provided text.
std::string decisionEscapeSpecialTokens(const std::string& text);

std::size_t decisionNVariants(const DecisionTypeInfo& info, const DecisionQuestionSpec& question);

// Requested model outputs: label logits or marker embeddings.
struct DecisionReadPlan {
    std::vector<llama_token> labels;        // Read at the final batch position.
    std::vector<std::size_t> label_groups;  // Tokens per option for grouped labels.
    std::vector<std::size_t> markers;       // Positions read via embeddings.
    int  column  = -1; // LAYA embedding column.
    long pointer = -1; // KEV dot-product position.

    bool needsEmbd() const   { return !markers.empty(); }
    bool needsLogits() const { return !labels.empty(); }
};

// Media facts for prompt construction; Omni fields come from DecisionExec.
struct DecisionMediaInfo {
    std::size_t n_files        = 0;
    std::size_t n_media_tokens = 0;
    bool        is_audio       = false;
    std::string marker;
};

// Media prompts use prompt_text so DecisionExec can tokenize text and media
// together; otherwise tokens are ready to decode.
struct DecisionTokenPlan {
    std::vector<llama_token> tokens;
    std::string prompt_text; // used when mtmd tokenizes text and media together
    bool needs_mtmd_tokenize = false;
    DecisionReadPlan plan;
};

// Builds prompt tokens and read positions; throws on invalid layout or budget overflow.
DecisionTokenPlan buildDecisionTokenPlan(
    const DecisionTypeInfo& info,
    const llama_vocab* vocab,
    const json& state,
    const std::vector<DecisionQuestionSpec>& questions,
    const DecisionQuestionSpec& question,
    std::size_t variant,
    const DecisionMediaInfo& media);

} // namespace qai_forge::llamacpp_decision
