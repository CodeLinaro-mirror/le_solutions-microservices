// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/decision/DecisionInference.h"

// Share request validation and media decoding across HTTP and C++ callers.
DecisionInferenceRequest normalizeDecisionRequest(
    qai_forge::DecisionRequest request);

