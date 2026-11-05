// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/execution/ExecutionPlan.h"

#include <nlohmann/json.hpp>

namespace qai_forge {
namespace execution {

// Translates a LiteRT accelerator-class execution plan into provider-native
// worker INIT options. No LiteRT SDK dependency.
//
// Native bit values match LiteRT's public HwAcceleratorSet: CPU=1, GPU=2,
// NPU=4.
class LiteRtLaunchOptions {
public:
    // Returns the LiteRT hardware-accelerator bitmask. Automatic/backend-
    // managed plans return the legacy default NPU|CPU mask. Throws for
    // malformed, conflicting, or non-LiteRT plans.
    static int hwAccelerators(const ExecutionPlan& plan);

    // "litert_priority" is always included (maps RuntimePriority ->
    // LrtQualcommOptionsGraphPriority int value); "hw_accelerators" only
    // when the plan specifies an explicit accelerator class set.
    static nlohmann::ordered_json toInitOptions(const ExecutionPlan& plan);

    // RuntimePriority -> LrtQualcommOptionsGraphPriority integer value.
    static int litertPriorityValue(RuntimePriority priority);
};

}  // namespace execution
}  // namespace qai_forge
