// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/decision/DecisionInference.h"

// Convert IPC JSON once so scoring consumes typed data.
DecisionWorkerResult parseDecisionWorkerResult(const std::string& raw_payload);

// Preserve request order when mapping scores to public answers.
DecisionInferenceResult formatDecisionResult(
    const DecisionWorkerResult& worker_result,
    const DecisionInferenceRequest& request,
    const std::string& model,
    int input_tokens);

