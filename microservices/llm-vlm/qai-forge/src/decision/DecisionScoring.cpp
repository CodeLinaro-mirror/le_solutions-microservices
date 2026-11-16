// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/decision/DecisionScoring.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace qai_forge::llamacpp_decision {

const char* decisionModelTypeName(DecisionModelType type) {
    switch (type) {
        case DecisionModelType::Other:      return "other";
        case DecisionModelType::Lev:        return "lev";
        case DecisionModelType::VllmD3:     return "vllm_d3";
        case DecisionModelType::Lfm2D1Omni: return "lfm2_d1_omni";
        case DecisionModelType::Lfm3D1:     return "lfm3_d1";
    }
    return "other";
}

DecisionModelType decisionModelTypeFromName(const std::string& name) {
    if (name == "lev")          return DecisionModelType::Lev;
    if (name == "vllm_d3")      return DecisionModelType::VllmD3;
    if (name == "lfm2_d1_omni") return DecisionModelType::Lfm2D1Omni;
    if (name == "lfm3_d1")      return DecisionModelType::Lfm3D1;
    return DecisionModelType::Other;
}

const char* decisionQuestionKindName(DecisionQuestionKind kind) {
    switch (kind) {
        case DecisionQuestionKind::Choice: return "choice";
        case DecisionQuestionKind::Score:  return "score";
        case DecisionQuestionKind::Noul:   return "noul";
    }
    return "";
}

std::size_t decisionNVariants(DecisionModelType type, DecisionQuestionKind qtype, std::size_t n_options) {
    if (type == DecisionModelType::Lev && qtype == DecisionQuestionKind::Choice && n_options > 1) {
        return 2;
    }
    return 1;
}

std::size_t decisionNOutputs(DecisionModelType type, DecisionQuestionKind qtype, std::size_t n_options) {
    if (type == DecisionModelType::Lev && qtype == DecisionQuestionKind::Noul) {
        return kDecisionLevNRatings;
    }
    return n_options;
}

float decisionTemperature(DecisionModelType type,
                           DecisionQuestionKind qtype,
                           std::size_t n_options,
                           const std::map<std::string, float>& temperatures) {
    const char* type_name = decisionQuestionKindName(qtype);
    (void)qtype; // bucket depends only on `type` + n_options, type_name only on qtype

    std::string bucket;
    if (type == DecisionModelType::Lev) {
        bucket = n_options <= 8 ? "small" : n_options <= 26 ? "mid" : "large";
    } else {
        bucket = n_options <= 2 ? "2" : n_options <= 5 ? "3_5" : n_options <= 10 ? "6_10" : "11";
    }

    const std::string name_dotted = std::string(type_name) + "." + bucket;
    auto it = temperatures.find(name_dotted);
    if (it != temperatures.end()) {
        return it->second;
    }
    it = temperatures.find(type_name);
    if (it != temperatures.end()) {
        return it->second;
    }
    return 1.0f;
}

// Confidence formulas match upstream TypeSafe decision scoring.

static double decisionConfidenceChoice(const std::vector<double>& probs) {
    if (probs.size() < 2) {
        return 1.0;
    }
    const double uniform = 1.0 / static_cast<double>(probs.size());
    const double p_max = *std::max_element(probs.begin(), probs.end());
    return std::max(0.0, (p_max - uniform) / (1.0 - uniform));
}

static double decisionConfidenceScore(const std::vector<double>& probs) {
    if (probs.size() < 2) {
        return 1.0;
    }
    const std::size_t n = probs.size();
    const std::size_t mode =
        static_cast<std::size_t>(std::max_element(probs.begin(), probs.end()) - probs.begin());

    double dist = 0.0;
    double dist_uniform = 0.0;
    for (std::size_t i = 0; i < n; i++) {
        dist += probs[i] * std::fabs(static_cast<double>(i) - static_cast<double>(mode));
        dist_uniform += std::fabs(static_cast<double>(i) - (static_cast<double>(n) - 1) / 2.0) /
                        static_cast<double>(n);
    }
    return std::max(0.0, 1.0 - dist / dist_uniform);
}

static double decisionConfidenceEntropy(const std::vector<double>& probs) {
    if (probs.size() < 2) {
        return 1.0;
    }
    double entropy = 0.0;
    for (const double p : probs) {
        if (p > 0.0) {
            entropy -= p * std::log(p);
        }
    }
    return std::max(0.0, std::min(1.0, 1.0 - entropy / std::log(static_cast<double>(probs.size()))));
}

static double decisionGetConfidence(DecisionModelType type, DecisionQuestionKind qtype,
                                     const std::vector<double>& probs) {
    if (type == DecisionModelType::VllmD3) {
        return decisionConfidenceEntropy(probs);
    }
    // LFM3_D1 confidence is the selected answer probability.
    if (type == DecisionModelType::Lfm3D1) {
        return *std::max_element(probs.begin(), probs.end());
    }
    switch (qtype) {
        case DecisionQuestionKind::Choice: return decisionConfidenceChoice(probs);
        case DecisionQuestionKind::Score:  return decisionConfidenceScore(probs);
        case DecisionQuestionKind::Noul:   break;
    }
    throw std::runtime_error("no confidence for this question type");
}

DecisionAnswer formatDecisionAnswer(
    const DecisionScores& in,
    const DecisionScoringContext& context) {
    const std::size_t n_options = in.options.size();
    const std::size_t n = decisionNOutputs(context.model_type, in.question_type, n_options);
    const std::size_t n_variants = decisionNVariants(context.model_type, in.question_type, n_options);

    if (in.variant_scores.size() != n_variants) {
        throw std::runtime_error("decision result does not match the number of variants");
    }

    // lfm2-d1-omni: image and audio answers are not calibrated
    float temperature = (context.has_media && context.model_type == DecisionModelType::Lfm2D1Omni)
                             ? 1.0f
                             : decisionTemperature(context.model_type, in.question_type, n_options, context.temperatures);
    // a model can have its own temperature for requests with media
    auto it_image = context.temperatures.find("image");
    if (context.has_media && it_image != context.temperatures.end()) {
        temperature = it_image->second;
    }

    std::vector<double> probs(n, 0.0);
    for (std::size_t v = 0; v < in.variant_scores.size(); v++) {
        const auto& s = in.variant_scores[v];
        if (s.size() != n) {
            throw std::runtime_error("decision result does not match the number of options");
        }
        if (std::any_of(s.begin(), s.end(),
                         [](float x) { return std::isnan(x) || x == INFINITY; })) {
            throw std::runtime_error("the model could not evaluate the decision");
        }

        std::vector<double> logits(s.begin(), s.end());
        if (in.question_type == DecisionQuestionKind::Score) {
            auto bias_it = context.score_bias.find(n);
            if (bias_it != context.score_bias.end()) {
                for (std::size_t i = 0; i < n; i++) {
                    logits[i] += bias_it->second[i];
                }
            }
        }

        const double logit_max = *std::max_element(logits.begin(), logits.end());
        std::vector<double> p(n);
        double sum = 0.0;
        for (std::size_t i = 0; i < n; i++) {
            p[i] = std::exp((logits[i] - logit_max) / temperature);
            sum += p[i];
        }
        for (std::size_t i = 0; i < n; i++) {
            // The reversed variant corrects positional bias.
            probs[v == 0 ? i : n - 1 - i] += p[i] / sum / static_cast<double>(in.variant_scores.size());
        }
    }

    DecisionAnswer answer;
    answer.type = decisionQuestionKindName(in.question_type);

    if (in.question_type == DecisionQuestionKind::Noul) {
        if (context.model_type == DecisionModelType::Lev) {
            double expected = 0.0;
            for (std::size_t i = 0; i < n; i++) {
                expected += probs[i] * static_cast<double>(i) / static_cast<double>(n - 1);
            }
            answer.has_noul = true;
            answer.noul = expected;
            return answer;
        }
        for (std::size_t i = 0; i < n; i++) {
            if (in.options[i].key == "true") {
                answer.has_noul = true;
                answer.noul = probs[i];
            }
        }
        return answer;
    }

    answer.probabilities.reserve(n);
    for (std::size_t i = 0; i < n; i++) {
        answer.probabilities.emplace_back(in.options[i].key, probs[i]);
    }

    if (in.question_type == DecisionQuestionKind::Choice) {
        const std::size_t best =
            static_cast<std::size_t>(std::max_element(probs.begin(), probs.end()) - probs.begin());
        answer.has_choice = true;
        answer.choice = in.options[best].key;
        answer.has_confidence = true;
        answer.confidence = decisionGetConfidence(context.model_type, in.question_type, probs);
    } else {
        double expected = 0.0;
        answer.legend.reserve(n);
        for (std::size_t i = 0; i < n; i++) {
            expected += static_cast<double>(i) * probs[i];
            answer.legend.emplace_back(in.options[i].key, in.options[i].description_text);
        }
        // LFM3_D1 reports the median level rather than the expected score.
        if (context.model_type == DecisionModelType::Lfm3D1) {
            double mass = 0.0;
            std::size_t level = n - 1;
            for (std::size_t i = 0; i < n && mass < 0.5; i++) {
                mass += probs[i];
                level = i;
            }
            expected = static_cast<double>(level);
        }
        answer.has_score = true;
        answer.score = expected;
        answer.has_confidence = true;
        answer.confidence = decisionGetConfidence(context.model_type, in.question_type, probs);
    }
    return answer;
}

} // namespace qai_forge::llamacpp_decision
