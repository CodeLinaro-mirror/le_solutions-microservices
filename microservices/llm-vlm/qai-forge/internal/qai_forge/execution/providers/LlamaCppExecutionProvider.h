// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// LlamaCppExecutionProvider - IExecutionProvider for llama.cpp Hexagon.
// defaultPlan() enumerates every HTP in the topology (static per-platform
// tables or the real QnnTopologyProbe hardware probe) into one combined
// LogicalEndpoint target, since llama.cpp's ggml-hexagon backend addresses
// multiple HTPs in a single process via a comma-joined GGML_HEXAGON_DEVICES
// selector (unlike qnn's one-model-per-physical-HTP model). Falls back to
// BackendAutomatic when the topology has no known HTPs, in which case
// InferenceWorkerManager's raw /dev/fastrpc-cdsp* probe is the last resort.

#pragma once

#include "qai_forge/execution/IExecutionProvider.h"

namespace qai_forge {
namespace execution {

class LlamaCppExecutionProvider : public IExecutionProvider {
public:
    std::string id() const override { return "llamacpp"; }

    ProviderCapabilities capabilities() const override;

    ExecutionPlan defaultPlan(
        const std::string& model_id,
        const resources::TopologyRegistry& topology) const override;

    nlohmann::ordered_json toInitOptions(
        const ExecutionPlan& plan) const override;
};

}  // namespace execution
}  // namespace qai_forge
