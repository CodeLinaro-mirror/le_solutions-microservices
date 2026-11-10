// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "modules/transform-linear-schedule.h"

#include <string>

namespace {

float paramFloat(const postproc_abi::RequestConfig& cfg, const char* key, float fallback) {
    auto it = cfg.extra.find(key);
    if (it == cfg.extra.end() || it->second.empty()) return fallback;
    try {
        return std::stof(it->second);
    } catch (...) {
        return fallback;
    }
}

} // namespace

postproc_abi::PluginDescription LinearScheduleTransform::pluginInfo() const {
    postproc_abi::PluginDescription info;
    info.name = "linear_schedule";
    info.description =
        "Produces a [1] FP32 tensor equal to start + step*index. No tensor "
        "inputs — `index` is normally supplied via a pipeline stage's "
        "param_edges (e.g. a repeat stage's index_binding), `start`/`step` "
        "are literal params.";
    info.parameters = {
        {"start", "float", "0.0", "Schedule value at index 0"},
        {"step",  "float", "0.0", "Per-index increment (negative to count down)"},
        {"index", "float", "0.0", "Iteration index — normally supplied via param_edges"},
    };
    return info;
}

std::vector<postproc_abi::OutputTensor> LinearScheduleTransform::transform(
    const std::vector<postproc_abi::OutputTensor>& /*inputs*/,
    const postproc_abi::RequestConfig& cfg) const {
    const float start = paramFloat(cfg, "start", 0.0f);
    const float step  = paramFloat(cfg, "step", 0.0f);
    const float index  = paramFloat(cfg, "index", 0.0f);

    // thread_local: the shared plugin instance must not let concurrent
    // pipeline runs race on the same backing storage for `data`.
    thread_local float value;
    value = start + step * index;

    postproc_abi::OutputTensor out;
    out.name = "value";
    out.shape = {1};
    out.dtype = postproc_abi::DataType::FLOAT32;
    out.data = reinterpret_cast<const uint8_t*>(&value);
    out.data_len = sizeof(value);

    return {out};
}

TRANSFORM_ABI_EXPORT(LinearScheduleTransform)
