// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineGraphExecutor.h"
#include "qai_forge/extensions/pipelines/PipelineTransformResolver.h"
#include "qai_forge/InternalDTOs.h"

#include <chrono>
#include <stdexcept>

namespace qai_forge::pipelines::internal {

using qai_forge::pipelines::PipelineSpecError;
using qai_forge::pipelines::StageKind;

namespace {

double nowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const PipelineValue& requireEdge(const PipelineScope& scope, const std::string& edge,
                                  const std::string& stage_id) {
    auto it = scope.find(edge);
    if (it == scope.end()) {
        throw PipelineSpecError("stage '" + stage_id + "': edge '" + edge + "' has no value at runtime");
    }
    return it->second;
}

} // namespace

PipelineGraphExecutor::PipelineGraphExecutor(PipelineServices services) : services_(services) {}

void PipelineGraphExecutor::execute(const PipelineGraph& graph,
                                     PipelineScope& scope,
                                     std::vector<StageTrace>* trace,
                                     const PipelineRunOptions& options) {
    for (const GraphStage& stage : graph.stages) {
        executeStage(stage, scope, trace, options);
    }
}

void PipelineGraphExecutor::executeStage(const GraphStage& stage,
                                          PipelineScope& scope,
                                          std::vector<StageTrace>* trace,
                                          const PipelineRunOptions& options) {
    const double start = options.trace ? nowMs() : 0.0;
    StageTrace st;
    st.stage_id = stage.spec->id;

    try {
        switch (stage.spec->kind) {
            case StageKind::Model:
                executeModelStage(stage, scope);
                break;
            case StageKind::Transform:
                executeTransformStage(stage, scope);
                break;
            case StageKind::Map:
                executeMapStage(stage, scope, trace, options);
                break;
            case StageKind::Repeat:
                executeRepeatStage(stage, scope, trace, options);
                break;
            case StageKind::Const:
                executeConstStage(stage, scope);
                break;
        }
    } catch (const std::exception& e) {
        st.error = e.what();
        if (options.trace && trace) {
            st.latency_ms = nowMs() - start;
            trace->push_back(st);
        }
        throw;
    }

    if (options.trace && trace) {
        st.latency_ms = nowMs() - start;
        trace->push_back(st);
    }
}

void PipelineGraphExecutor::executeModelStage(const GraphStage& stage, PipelineScope& scope) {
    const ModelStageSpec& model = *stage.spec->model;

    if (!model.is_generative) {
        TensorInferenceRequest request;
        request.model = model.model;

        for (const auto& [tensor_name, edge] : model.inputs) {
            const PipelineValue& value = requireEdge(scope, edge, stage.spec->id);
            if (!value.isTensor()) {
                throw PipelineSpecError(
                    "stage '" + stage.spec->id + "': input '" + tensor_name +
                    "' expects a tensor value but edge '" + edge + "' is JSON");
            }
            const OutputTensor& src = value.asTensor();
            InputTensor tensor;
            tensor.name = tensor_name;
            tensor.dtype = src.dtype;
            tensor.shape = src.shape;
            tensor.data.assign(src.bytes(), src.bytes() + src.size());
            request.inputs.push_back(std::move(tensor));
        }

        TensorInferenceResponse response = services_.inference.infer(std::move(request));

        if (response.outputs.size() != stage.spec->outputs.size()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': model produced " +
                std::to_string(response.outputs.size()) + " output tensor(s) but stage declares " +
                std::to_string(stage.spec->outputs.size()));
        }
        for (size_t i = 0; i < stage.spec->outputs.size(); ++i) {
            scope[stage.spec->outputs[i]] = PipelineValue::fromTensor(std::move(response.outputs[i]));
        }
        return;
    }

    // Generative stage.
    CreateChatCompletionRequest request;
    request.model = model.model;
    request.stream = false;

    if (model.prompt_edge.has_value()) {
        const PipelineValue& value = requireEdge(scope, *model.prompt_edge, stage.spec->id);
        if (!value.isJson() || !value.asJson().is_string()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': prompt_edge '" + *model.prompt_edge +
                "' must be a JSON string");
        }
        request.raw_prompt = value.asJson().get<std::string>();
        request.messages = nlohmann::json::array({
            {{"role", "user"}, {"content", *request.raw_prompt}}
        });
    } else if (model.messages_edge.has_value()) {
        const PipelineValue& value = requireEdge(scope, *model.messages_edge, stage.spec->id);
        if (!value.isJson() || !value.asJson().is_array()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': messages_edge '" + *model.messages_edge +
                "' must be a JSON array");
        }
        request.messages = value.asJson();
    } else {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': generative model stage missing prompt_edge/messages_edge");
    }

    // Stateless by default — no GenerateOptions::conversation set.
    qai_forge::GenerateOptions options;
    StandardResponse response = services_.inference.generate(request, options);

    if (stage.spec->outputs.empty()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': generative model stage must declare at least one output");
    }
    scope[stage.spec->outputs[0]] =
        PipelineValue::fromJson(nlohmann::json(response.content.value_or("")));
}

void PipelineGraphExecutor::executeTransformStage(const GraphStage& stage, PipelineScope& scope) {
    const TransformStageSpec& xf = *stage.spec->transform;

    std::vector<OutputTensor> inputs;
    inputs.reserve(xf.inputs.size());
    for (const auto& [alias, edge] : xf.inputs) {
        (void)alias;
        const PipelineValue& value = requireEdge(scope, edge, stage.spec->id);
        if (!value.isTensor()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': transform input edge '" + edge +
                "' must be a tensor value");
        }
        inputs.push_back(value.asTensor());
    }

    if (stage.spec->outputs.empty()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': transform stage must declare at least one output");
    }

    // Runtime param_edges override/extend the literal `params` map — each
    // resolved edge's JSON scalar is stringified into `params[alias]`,
    // letting a caller supply e.g. guidance_scale per-request rather than
    // baking it into the spec. Edge values take precedence over a literal
    // with the same key.
    std::map<std::string, std::string> params = xf.params;
    for (const auto& [alias, edge] : xf.param_edges) {
        const PipelineValue& value = requireEdge(scope, edge, stage.spec->id);
        if (!value.isJson()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': param_edges edge '" + edge +
                "' must be a JSON scalar");
        }
        const nlohmann::json& j = value.asJson();
        params[alias] = j.is_string() ? j.get<std::string>() : j.dump();
    }

    std::vector<OutputTensor> results;
    if (services_.transforms.hasTransform(xf.transform)) {
        results = services_.transforms.runTransform(xf.transform, inputs, params);
    } else if (services_.transforms.hasPostprocess(xf.transform)) {
        nlohmann::json result = services_.transforms.runPostprocess(xf.transform, inputs, params);
        scope[stage.spec->outputs[0]] = PipelineValue::fromJson(std::move(result));
        return;
    } else {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': unknown transform/postprocess '" + xf.transform + "'");
    }

    if (results.size() != stage.spec->outputs.size()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': transform '" + xf.transform + "' produced " +
            std::to_string(results.size()) + " output tensor(s) but stage declares " +
            std::to_string(stage.spec->outputs.size()));
    }
    for (size_t i = 0; i < stage.spec->outputs.size(); ++i) {
        scope[stage.spec->outputs[i]] = PipelineValue::fromTensor(std::move(results[i]));
    }
}

void PipelineGraphExecutor::executeMapStage(const GraphStage& stage,
                                             PipelineScope& scope,
                                             std::vector<StageTrace>* trace,
                                             const PipelineRunOptions& options) {
    const MapStageSpec& map_spec = *stage.spec->map_spec;

    const PipelineValue& over_value = requireEdge(scope, map_spec.over, stage.spec->id);
    if (!over_value.isJson() || !over_value.asJson().is_array()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': map.over edge '" + map_spec.over +
            "' must be a JSON array");
    }
    const nlohmann::json& items = over_value.asJson();

    nlohmann::json collected = nlohmann::json::array();

    for (const auto& item : items) {
        PipelineScope child;
        for (const auto& [alias, edge] : map_spec.inputs) {
            child[alias] = requireEdge(scope, edge, stage.spec->id);
        }
        child[map_spec.item_binding] = PipelineValue::fromJson(item);

        try {
            execute(*stage.nested_body, child, trace, options);
        } catch (const std::exception& e) {
            if (map_spec.on_error == "skip") {
                continue;
            }
            throw;
        }

        auto it = child.find(map_spec.collect);
        if (it == child.end()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': collect edge '" + map_spec.collect +
                "' was not produced for one map iteration");
        }
        if (!it->second.isJson()) {
            throw PipelineSpecError(
                "stage '" + stage.spec->id + "': map collect currently supports only JSON-valued "
                "edges (tensor collection is not yet implemented)");
        }
        collected.push_back(it->second.asJson());
    }

    if (stage.spec->outputs.empty()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': map stage must declare at least one output");
    }
    scope[stage.spec->outputs[0]] = PipelineValue::fromJson(std::move(collected));
}

void PipelineGraphExecutor::executeRepeatStage(const GraphStage& stage,
                                                PipelineScope& scope,
                                                std::vector<StageTrace>* trace,
                                                const PipelineRunOptions& options) {
    const RepeatStageSpec& repeat_spec = *stage.spec->repeat_spec;

    // Seed every alias (carry ports and any other read-only aliases) from
    // the parent scope once.
    PipelineScope seeds;
    for (const auto& [alias, edge] : repeat_spec.inputs) {
        seeds[alias] = requireEdge(scope, edge, stage.spec->id);
    }

    PipelineScope carry_state = seeds;

    for (int iteration = 0; iteration < repeat_spec.count; ++iteration) {
        PipelineScope child = seeds;
        // Carry ports reflect the previous iteration's body output, not the
        // original seed, from iteration 1 onward.
        if (iteration > 0) {
            for (const auto& carry : repeat_spec.carry_names) {
                child[carry] = carry_state.at(carry);
            }
        }
        if (repeat_spec.index_binding.has_value()) {
            child[*repeat_spec.index_binding] = PipelineValue::fromJson(nlohmann::json(iteration));
        }

        execute(*stage.nested_body, child, trace, options);

        for (const auto& carry : repeat_spec.carry_names) {
            auto it = child.find(carry);
            if (it == child.end()) {
                throw PipelineSpecError(
                    "stage '" + stage.spec->id + "': carry port '" + carry +
                    "' was not produced during repeat iteration " + std::to_string(iteration));
            }
            carry_state[carry] = it->second;
        }
    }

    // Expose final carry values positionally (validated 1:1 with
    // stage.spec->outputs by PipelineGraphBuilder::validateRepeatWiring).
    for (size_t i = 0; i < repeat_spec.carry_names.size(); ++i) {
        scope[stage.spec->outputs[i]] = carry_state.at(repeat_spec.carry_names[i]);
    }
}

void PipelineGraphExecutor::executeConstStage(const GraphStage& stage, PipelineScope& scope) {
    const ConstStageSpec& c = *stage.spec->const_spec;

    if (stage.spec->outputs.empty()) {
        throw PipelineSpecError(
            "stage '" + stage.spec->id + "': const stage must declare exactly one output");
    }

    if (c.tensor_value.has_value()) {
        scope[stage.spec->outputs[0]] = PipelineValue::fromTensor(*c.tensor_value);
    } else {
        scope[stage.spec->outputs[0]] = PipelineValue::fromJson(c.json_value);
    }
}

} // namespace qai_forge::pipelines::internal
