// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

// Decision request/response DTOs shared by QAIServe and qai-forge.

namespace qai_forge {

enum class DecisionQuestionType {
    Choice,
    Score,
    Noul,
};

struct DecisionQuestion {
    std::string name;
    DecisionQuestionType type;
    json instructions;                 // May contain spoken-audio input.
    std::vector<std::string> options;
    json option_descriptions;          // Choice descriptions.
};

struct DecisionRequest {
    std::string model;
    json state;
    std::vector<std::string> media_urls;
    std::vector<DecisionQuestion> questions;
    std::optional<std::string> user;
};

struct DecisionAnswer {
    DecisionQuestionType type;
    std::optional<std::string> choice;
    std::optional<float> score;
    std::optional<float> noul;
    std::vector<std::pair<std::string, float>> probabilities;
    std::vector<std::pair<std::string, std::string>> legend;
    std::optional<float> confidence;
};

struct DecisionResponse {
    std::string model;
    std::vector<std::pair<std::string, DecisionAnswer>> answers;
    int input_tokens = 0;
    int output_tokens = 0;
};

} // namespace qai_forge
