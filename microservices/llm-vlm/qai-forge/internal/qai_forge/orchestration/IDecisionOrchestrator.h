// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/decision/DecisionInference.h"
#include "qai_forge/orchestration/IGenerativeOrchestrator.h"

// Keep decision dispatch out of the plugin-facing generative interface.
class IDecisionOrchestrator {
public:
    virtual ~IDecisionOrchestrator() = default;

    virtual DecisionInferenceResult executeDecision(
        const DecisionExecutionInfo& info,
        const DecisionInferenceRequest& request,
        qai_forge::IGenerativeBackend& backend) const = 0;
};

