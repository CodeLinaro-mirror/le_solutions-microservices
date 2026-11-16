// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/decision/DecisionResultFormatter.h"

#include "qai_forge/decision/DecisionScoring.h"

#include <stdexcept>
#include <utility>

namespace {

qai_forge::llamacpp_decision::DecisionQuestionKind scoringQuestionKind(
    qai_forge::DecisionQuestionType type) {
    using qai_forge::DecisionQuestionType;
    using qai_forge::llamacpp_decision::DecisionQuestionKind;
    switch (type) {
        case DecisionQuestionType::Choice: return DecisionQuestionKind::Choice;
        case DecisionQuestionType::Score: return DecisionQuestionKind::Score;
        case DecisionQuestionType::Noul: return DecisionQuestionKind::Noul;
    }
    throw std::invalid_argument("invalid decision question type");
}

qai_forge::DecisionAnswer toPublicAnswer(
    qai_forge::DecisionQuestionType type,
    const qai_forge::llamacpp_decision::DecisionAnswer& source) {
    qai_forge::DecisionAnswer result;
    result.type = type;
    if (source.has_choice) result.choice = source.choice;
    if (source.has_score) result.score = static_cast<float>(source.score);
    if (source.has_noul) result.noul = static_cast<float>(source.noul);
    for (const auto& [key, probability] : source.probabilities) {
        result.probabilities.emplace_back(key, static_cast<float>(probability));
    }
    result.legend = source.legend;
    if (source.has_confidence) {
        result.confidence = static_cast<float>(source.confidence);
    }
    return result;
}

}

DecisionWorkerResult parseDecisionWorkerResult(const std::string& raw_payload) {
    using namespace qai_forge::llamacpp_decision;

    const json raw = raw_payload.empty() ? json::object() : json::parse(raw_payload);
    if (!raw.is_object()) {
        throw std::invalid_argument("worker result must be an object");
    }

    DecisionWorkerResult result;
    result.model_type =
        decisionModelTypeFromName(raw.value("model_type", "other"));
    result.has_media = raw.value("has_media", false);

    const auto temperatures = raw.find("temperatures");
    if (temperatures != raw.end()) {
        if (!temperatures->is_object()) {
            throw std::invalid_argument("worker temperatures must be an object");
        }
        for (const auto& [key, value] : temperatures->items()) {
            result.temperatures[key] = value.get<float>();
        }
    }

    const auto score_bias = raw.find("score_bias");
    if (score_bias != raw.end()) {
        if (!score_bias->is_object()) {
            throw std::invalid_argument("worker score_bias must be an object");
        }
        for (const auto& [key, value] : score_bias->items()) {
            result.score_bias[static_cast<std::size_t>(std::stoul(key))] =
                value.get<std::vector<float>>();
        }
    }

    const auto questions = raw.find("questions");
    if (questions == raw.end()) {
        return result;
    }
    if (!questions->is_object()) {
        throw std::invalid_argument("worker questions must be an object");
    }
    for (const auto& [question_name, question_raw] : questions->items()) {
        if (!question_raw.is_object()) {
            throw std::invalid_argument("worker question result must be an object");
        }

        DecisionWorkerQuestionResult question;
        const auto options = question_raw.find("options");
        if (options != question_raw.end()) {
            if (!options->is_array()) {
                throw std::invalid_argument("worker question options must be an array");
            }
            question.options.reserve(options->size());
            for (const auto& option : *options) {
                if (!option.is_object()) {
                    throw std::invalid_argument("worker question option must be an object");
                }
                question.options.push_back(DecisionOption{
                    option.value("key", std::string()),
                    option.value("description_text", std::string())});
            }
        }

        const auto variants = question_raw.find("variant_scores");
        if (variants != question_raw.end()) {
            if (!variants->is_array()) {
                throw std::invalid_argument("worker variant_scores must be an array");
            }
            question.variant_scores.reserve(variants->size());
            for (const auto& row : *variants) {
                question.variant_scores.push_back(row.get<std::vector<float>>());
            }
        }
        result.questions.emplace(question_name, std::move(question));
    }
    return result;
}

DecisionInferenceResult formatDecisionResult(
    const DecisionWorkerResult& worker_result,
    const DecisionInferenceRequest& request,
    const std::string& model,
    int input_tokens) {
    using namespace qai_forge::llamacpp_decision;

    DecisionInferenceResult result;
    result.model = model;
    result.input_tokens = input_tokens;
    result.output_tokens = 0;
    result.answers.reserve(request.request.questions.size());
    const DecisionScoringContext scoring_context{
        worker_result.model_type,
        worker_result.has_media,
        worker_result.temperatures,
        worker_result.score_bias};

    for (const auto& question : request.request.questions) {
        DecisionScores scores;
        scores.question_type = scoringQuestionKind(question.type);

        const auto worker_question = worker_result.questions.find(question.name);
        // Preserve request order while omitting missing worker results.
        if (worker_question == worker_result.questions.end()) {
            continue;
        }
        scores.options = worker_question->second.options;
        scores.variant_scores = worker_question->second.variant_scores;

        const auto answer = formatDecisionAnswer(scores, scoring_context);
        result.answers.emplace_back(question.name,
                                    toPublicAnswer(question.type, answer));
    }
    return result;
}

