// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineExecutor.h"
#include "qai_forge/extensions/pipelines/PipelineGraphBuilder.h"
#include "qai_forge/extensions/pipelines/PipelineGraphExecutor.h"

namespace qai_forge::pipelines {

PipelineExecutor::PipelineExecutor(PipelineServices services) : services_(services) {}

PipelineResponse PipelineExecutor::run(const PipelineSpec& spec,
                                        const PipelineInputs& inputs,
                                        const PipelineRunOptions& options) {
    internal::PipelineGraph graph = internal::PipelineGraphBuilder::build(spec);

    internal::PipelineScope scope;
    for (const auto& [name, value] : inputs.json_values) {
        scope[name] = internal::PipelineValue::fromJson(value);
    }
    for (const auto& [name, value] : inputs.tensor_values) {
        scope[name] = internal::PipelineValue::fromTensor(value);
    }

    PipelineResponse response;
    internal::PipelineGraphExecutor executor(services_);
    executor.execute(graph, scope, options.trace ? &response.trace : nullptr, options);

    for (const auto& out_edge : spec.outputs) {
        auto it = scope.find(out_edge);
        if (it == scope.end()) {
            throw PipelineSpecError("pipeline '" + spec.name + "': output edge '" + out_edge +
                                     "' has no runtime value");
        }
        if (it->second.isJson()) {
            response.json_outputs[out_edge] = it->second.asJson();
        } else {
            response.tensor_outputs[out_edge] = it->second.asTensor();
        }
    }

    return response;
}

} // namespace qai_forge::pipelines
