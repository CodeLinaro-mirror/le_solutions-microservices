// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PostprocessTransformResolver.h"
#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"

#include <stdexcept>

namespace qai_forge::pipelines {

PostprocessConfig PostprocessTransformResolver::buildConfig(
    const std::map<std::string, std::string>& params) {
    PostprocessConfig cfg;
    for (const auto& [k, v] : params) cfg.extra[k] = v;
    return cfg;
}

bool PostprocessTransformResolver::hasTransform(const std::string& name) const {
    return PostprocessRegistry::getInstance().findTransform(name) != nullptr;
}

bool PostprocessTransformResolver::hasPostprocess(const std::string& name) const {
    return PostprocessRegistry::getInstance().find(name) != nullptr;
}

namespace {

// Local ABI-DataType -> core TensorDataType mapping. Deliberately
// independent from postproc_convert::fromAbi() (internal to
// extensions/postprocess/src/, not a public/installed header) — this
// adapter is the one place in extensions/pipelines allowed to depend on
// postproc_abi types directly (see this file's header comment), so a small
// local table here is preferable to exposing postprocess's internal
// conversion helper as new public API solely for this one call site.
TensorDataType fromAbiDataType(postproc_abi::DataType dt) {
    switch (dt) {
        case postproc_abi::DataType::FLOAT32: return TensorDataType::FLOAT32;
        case postproc_abi::DataType::FLOAT16: return TensorDataType::FLOAT16;
        case postproc_abi::DataType::INT32:   return TensorDataType::INT32;
        case postproc_abi::DataType::INT16:   return TensorDataType::INT16;
        case postproc_abi::DataType::INT8:    return TensorDataType::INT8;
        case postproc_abi::DataType::UINT8:   return TensorDataType::UINT8;
        case postproc_abi::DataType::UINT16:  return TensorDataType::UINT16;
        case postproc_abi::DataType::BOOL:    return TensorDataType::BOOL;
        case postproc_abi::DataType::BYTES:   return TensorDataType::BYTES;
    }
    return TensorDataType::FLOAT32;
}

} // namespace

std::vector<OutputTensor> PostprocessTransformResolver::runTransform(
    const std::string& name,
    const std::vector<OutputTensor>& inputs,
    const std::map<std::string, std::string>& params) {
    const auto* info = PostprocessRegistry::getInstance().findTransform(name);
    if (!info) {
        throw std::runtime_error("PostprocessTransformResolver: unknown transform '" + name + "'");
    }

    PostprocessConfig cfg = buildConfig(params);
    std::vector<postproc_abi::OutputTensor> abi_results = info->instance->transform(inputs, cfg);

    // Each returned OutputTensor is a non-owning view into the plugin's own
    // buffer (see TransformPlugin.h / postproc_abi::ITransform's contract)
    // — copy every one into owned storage before handing them back to the
    // pipeline executor.
    std::vector<OutputTensor> owned;
    owned.reserve(abi_results.size());
    for (const auto& abi_result : abi_results) {
        OutputTensor t;
        t.name = abi_result.name;
        t.shape = abi_result.shape;
        t.dtype = fromAbiDataType(abi_result.dtype);
        if (abi_result.data != nullptr && abi_result.data_len > 0) {
            t.data.assign(abi_result.data, abi_result.data + abi_result.data_len);
        }
        owned.push_back(std::move(t));
    }
    return owned;
}

nlohmann::json PostprocessTransformResolver::runPostprocess(
    const std::string& name,
    const std::vector<OutputTensor>& inputs,
    const std::map<std::string, std::string>& params) {
    const auto* info = PostprocessRegistry::getInstance().find(name);
    if (!info) {
        throw std::runtime_error("PostprocessTransformResolver: unknown postprocess '" + name + "'");
    }

    PostprocessConfig cfg = buildConfig(params);

    TensorInferenceResponse response;
    response.outputs = inputs;

    nlohmann::json result = info->instance->process(response, cfg);
    return result;
}

} // namespace qai_forge::pipelines
