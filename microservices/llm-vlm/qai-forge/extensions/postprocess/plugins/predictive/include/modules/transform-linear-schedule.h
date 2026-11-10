// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"

// Produces a scalar FP32 tensor = start + step * index, from
// RequestConfig::extra params (e.g. pi0.5's denoise time_step schedule).
class LinearScheduleTransform : public postproc_abi::ITransform {
public:
    postproc_abi::PluginDescription pluginInfo() const override;

    std::vector<postproc_abi::OutputTensor> transform(
        const std::vector<postproc_abi::OutputTensor>& inputs,
        const postproc_abi::RequestConfig& cfg) const override;
};
