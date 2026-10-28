// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/execution/ExecutionPlan.h"

// Internal placement mixin, mirroring the generative/predictive interfaces.
// ExecutionPlan and RuntimeId remain outside the public IEmbeddingBackend ABI.
// Launch/provider options translate a plan but cannot deliver it through the
// public loadModel(model_id) overload. This bridge lets the adapter forward
// the admitted plan without changing the public plugin vtable.
// The scheduler owns the resource lease; the backend only consumes its plan.
// Public-only plugins continue to use loadModel(model_id) through the adapter.
class IPlacementAwareEmbeddingBackend {
public:
    virtual ~IPlacementAwareEmbeddingBackend() = default;
    virtual void loadModel(
        const qai_forge::execution::RuntimeLaunchRequest& request) = 0;
};
