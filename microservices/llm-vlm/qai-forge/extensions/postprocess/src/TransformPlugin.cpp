// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/postprocess/TransformPlugin.h"
#include "PostprocessAbiConvert.h"

TransformPlugin::TransformPlugin(postproc_abi::ITransform* instance, DestroyFn destroy)
    : instance_(instance), destroy_(destroy) {}

TransformPlugin::~TransformPlugin() {
    if (instance_ && destroy_) destroy_(instance_);
}

std::vector<postproc_abi::OutputTensor> TransformPlugin::transform(
    const std::vector<OutputTensor>& inputs,
    const PostprocessConfig&         cfg) {

    std::vector<postproc_abi::OutputTensor> abi_inputs;
    abi_inputs.reserve(inputs.size());
    for (const auto& t : inputs) abi_inputs.push_back(postproc_convert::toAbi(t));

    const postproc_abi::RequestConfig abi_cfg = postproc_convert::toAbi(cfg);

    // Returned value is a non-owning view into a buffer the underlying
    // plugin instance owns and keeps alive until its next call — passed
    // through as-is, per the ITransform contract (see PostprocAbi.h).
    return instance_->transform(abi_inputs, abi_cfg);
}
