// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PostprocessTransformResolver — production TransformResolver adapter over
// qai_forge::extensions::postprocess's PostprocessRegistry.
//
// This is the "glue" concrete class that lets a real pipeline execution use
// the real reusable postprocess/transform extension — it is the only
// public header in extensions/pipelines that includes
// qai_forge/extensions/postprocess/* headers, keeping that coupling
// localized and explicit (callers that don't need real transforms, e.g.
// unit tests, construct a fake TransformResolver instead and never compile
// this file's .cpp). Public (not internal/) because a consumer wiring up
// PipelineServices (QAIServe's main.cpp for /v2/pipelines/* routes; a
// direct C++ application) needs to construct this concrete class by name.
//
// Ownership/lifetime: PostprocessRegistry is a Meyer's singleton that is
// never destroyed and whose plugin instances live for the process lifetime
// (see PostprocessRegistry.h) — this adapter holds no state of its own
// besides a reference to that singleton, obtained lazily via getInstance()
// on each call so construction order relative to the registry's first use
// never matters.
//
// Tensor ownership: runTransform() copies the ABI-borrowed OutputTensor
// returned by TransformPlugin::transform() into an owned OutputTensor
// before returning, so pipeline edges never hold a dangling/overwritable
// view — callers (PipelineGraphExecutor) therefore never need to perform
// this copy themselves.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineTransformResolver.h"
#include "qai_forge/extensions/postprocess/PostprocessConfig.h"

namespace qai_forge::pipelines {

class PostprocessTransformResolver : public TransformResolver {
public:
    bool hasTransform(const std::string& name) const override;
    bool hasPostprocess(const std::string& name) const override;

    std::vector<OutputTensor> runTransform(
        const std::string& name,
        const std::vector<OutputTensor>& inputs,
        const std::map<std::string, std::string>& params) override;

    nlohmann::json runPostprocess(
        const std::string& name,
        const std::vector<OutputTensor>& inputs,
        const std::map<std::string, std::string>& params) override;

private:
    // Builds a minimal PostprocessConfig from a flat pipeline stage params
    // map — pipeline stages do not carry ModelTensorSpec input/output_specs
    // the way QAIServe's InferController does (there is no "model config"
    // for a transform stage), so layout_index/input_specs/output_specs are
    // left at their defaults; a transform/postprocess that strictly requires
    // those fields is not yet usable from a pipeline stage.
    static PostprocessConfig buildConfig(const std::map<std::string, std::string>& params);
};

} // namespace qai_forge::pipelines
