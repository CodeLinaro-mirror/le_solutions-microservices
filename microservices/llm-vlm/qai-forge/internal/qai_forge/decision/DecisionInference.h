// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/DecisionDTOs.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/decision/DecisionScoring.h"
#include "qai_forge/utils/MediaUtils.h"

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Keep decoded media with the scheduled request for worker dispatch.
struct DecisionInferenceRequest {
    qai_forge::DecisionRequest request;
    std::vector<qai_forge::media::MediaItem> media;
    std::vector<std::size_t> media_indices;
};

struct DecisionInferenceResult {
    std::string model;
    std::vector<std::pair<std::string, qai_forge::DecisionAnswer>> answers;
    int input_tokens = 0;
    int output_tokens = 0;
};

struct DecisionExecutionInfo {
    std::string model_id;
    std::string session_id;
    std::string response_id;
};

// Parse IPC JSON once so host scoring is independent of its wire format.
struct DecisionWorkerQuestionResult {
    std::vector<qai_forge::llamacpp_decision::DecisionOption> options;
    std::vector<std::vector<float>> variant_scores;
};

struct DecisionWorkerResult {
    qai_forge::llamacpp_decision::DecisionModelType model_type =
        qai_forge::llamacpp_decision::DecisionModelType::Other;
    bool has_media = false;
    std::map<std::string, float> temperatures;
    std::map<std::size_t, std::vector<float>> score_bias;
    std::map<std::string, DecisionWorkerQuestionResult> questions;
};

using InferenceRequest =
    std::variant<CreateChatCompletionRequest, DecisionInferenceRequest>;
using InferenceResult = std::variant<StandardResponse, DecisionInferenceResult>;

