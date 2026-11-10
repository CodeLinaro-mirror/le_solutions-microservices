// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/managers/ModelConfigManager.h"

#include <map>
#include <string>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// PostprocessConfig — per-request context passed to PostprocessPlugin::process()
// (and TransformPlugin::transform())
//
// Built by the caller (e.g. QAIServe's InferController, or a future
// PipelineOrchestrator for a transform stage) from HTTP query parameters /
// pipeline stage params plus the model's tensor specs, and passed into
// every process()/transform() call — this is the only argument a
// postprocess/transform needs (besides the raw tensors), so neither takes a
// separate ModelConfig parameter. Common fields are typed and parsed
// centrally. layout_index carries which layouts[] entry matched during
// compatibility checking — the plugin branches on it to select the correct
// decode path. Model-specific thresholds travel in `extra` as raw strings.
//
// This extension package links core qai_forge (qai_forge::ModelTensorSpec
// is a core DTO) — unlike postproc_abi::PostprocAbi.h, this header is NOT
// part of the dependency-free plugin ABI boundary. It is consumed by this
// package's own PostprocessRegistry/PostprocessPlugin/TransformPlugin and
// by their callers (e.g. QAIServe), not by plugin .so files themselves.
// ─────────────────────────────────────────────────────────────────────────────
struct PostprocessConfig {
    // Parsed centrally by the caller from HTTP query params / stage params
    int  image_width  = 0;      // 0 = not provided; fall back to model-space coords
    int  image_height = 0;
    bool include_raw  = false;  // if true, raw OIP outputs[] appended to response
    int  layout_index = 0;      // which layouts[] entry matched — plugin branches on this

    // Model tensor specs from metadata.json (ModelConfig::input_specs/output_specs) —
    // output_specs carries quant_scale/quant_zero_point per tensor, needed to
    // dequantize UINT8/INT8 outputs. Copied in by the caller so a plugin
    // never needs direct access to ModelConfig or ModelConfigManager.
    std::vector<ModelTensorSpec> input_specs;
    std::vector<ModelTensorSpec> output_specs;

    // Absolute path to the labels file, resolved by the caller from
    // ModelConfig::config_file's directory — empty if config_file is empty.
    // A plugin that needs class names reads this file via
    // PostprocessUtils::loadLabelsFile(); the file may be plain
    // text (one name per line) or another format a given plugin
    // chooses to parse.
    std::string labels_path;

    // Model-specific / stage-specific query params — each plugin reads what it needs
    std::map<std::string, std::string> extra;
    // e.g. { "conf_threshold": "0.6", "iou_threshold": "0.45" }
};
