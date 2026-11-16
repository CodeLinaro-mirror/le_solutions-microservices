// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// Keep host scoring independent of llama.cpp.

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace qai_forge::llamacpp_decision {

// Shared by host and worker validation.

inline constexpr std::size_t kDecisionMaxImages = 8;

// LFM3_D1 variants share scoring formulas.

enum class DecisionModelType {
    Other,
    Lev,
    VllmD3,
    Lfm2D1Omni,
    Lfm3D1,
};

// Serialized across worker IPC so the host can select the same scoring formula.
const char* decisionModelTypeName(DecisionModelType type);
DecisionModelType decisionModelTypeFromName(const std::string& name);

// LAYA indexes score columns by this enum value.
enum class DecisionQuestionKind : int {
    Choice = 0,
    Score  = 1,
    Noul   = 2,
};
static_assert(static_cast<int>(DecisionQuestionKind::Choice) == 0 &&
                  static_cast<int>(DecisionQuestionKind::Score) == 1 &&
                  static_cast<int>(DecisionQuestionKind::Noul) == 2,
              "DecisionQuestionKind order is load-bearing for LAYA's column read; do not reorder");

// LEV reads noul from a 9-level 0-8 rating scale (DECISION_LEV_N_RATINGS).
constexpr std::size_t kDecisionLevNRatings = 9;

const char* decisionQuestionKindName(DecisionQuestionKind kind);

// LEV choice questions with multiple options use a second, reversed variant.
std::size_t decisionNVariants(DecisionModelType type, DecisionQuestionKind qtype, std::size_t n_options);

// LEV noul uses nine rating levels; other questions use their option count.
std::size_t decisionNOutputs(DecisionModelType type, DecisionQuestionKind qtype, std::size_t n_options);

// LEV noul has zero options, which selects the small temperature bucket.
float decisionTemperature(DecisionModelType type,
                           DecisionQuestionKind qtype,
                           std::size_t n_options,
                           const std::map<std::string, float>& temperatures);

// Preserve model-output order for labels and legend text.
struct DecisionOption {
    std::string key;
    std::string description_text;
};

// Share calibration maps by reference across per-question scoring.
struct DecisionScoringContext {
    DecisionModelType model_type        = DecisionModelType::Other;
    bool has_media                      = false;
    const std::map<std::string, float>& temperatures;
    const std::map<std::size_t, std::vector<float>>& score_bias;
};

struct DecisionScores {
    DecisionQuestionKind question_type  = DecisionQuestionKind::Choice;
    // In model-output order. Empty for LEV noul -- see decisionNOutputs().
    std::vector<DecisionOption> options;

    // Row and column counts must match decisionNVariants() and decisionNOutputs().
    std::vector<std::vector<float>> variant_scores;
};

// One result field is set, according to type.
struct DecisionAnswer {
    std::string type;
    bool has_choice = false;
    std::string choice;
    bool has_score = false;
    double score = 0.0;
    bool has_noul = false;
    double noul = 0.0;
    std::vector<std::pair<std::string, double>> probabilities;
    std::vector<std::pair<std::string, std::string>> legend;
    bool has_confidence = false; // Absent for noul answers.
    double confidence = 0.0;
};

// Throws on mismatched dimensions, non-finite logits, or unsupported confidence.
DecisionAnswer formatDecisionAnswer(
    const DecisionScores& in,
    const DecisionScoringContext& context);

} // namespace qai_forge::llamacpp_decision
