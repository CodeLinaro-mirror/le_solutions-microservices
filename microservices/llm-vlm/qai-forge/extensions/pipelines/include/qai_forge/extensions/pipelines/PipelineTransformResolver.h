// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// TransformResolver — dependency-injection seam between the pipeline
// executor and the reusable postprocess/transform extension.
//
// Public (not internal/) — a caller constructing a PipelineServices
// (QAIServe's main.cpp wiring up /v2/pipelines/* routes; a direct C++
// application; a test) needs to reference this interface type by name
// without reaching into the pipeline package's internal/ tree. The
// *implementation* that talks to qai_forge::postprocess_extensions
// (PostprocessTransformResolver) is a separate, still-public class — see
// PostprocessTransformResolver.h in this same directory.
//
// The pipeline package must NOT directly depend on
// qai_forge::PostprocessRegistry::getInstance() (a global singleton) —
// doing so would make unit testing the executor impossible without a real
// registry and real plugin .so files loaded. Instead, the executor is
// handed a `TransformResolver&` through PipelineServices (see
// PipelineExecutor.h), and production code constructs
// PostprocessTransformResolver; tests construct a fake.
//
// This interface intentionally works in terms of core DTOs
// (OutputTensor/ModelTensorSpec-free) plus a loosely-typed param map rather
// than postproc_abi types directly — the adapter implementation is
// responsible for ABI conversion (mirroring TransformPlugin/PostprocessPlugin
// in extensions/postprocess), keeping this header free of any ABI coupling.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/dto/TensorDTOs.h"

#include <nlohmann/json.hpp>

#include <map>
#include <string>
#include <vector>

namespace qai_forge::pipelines {

// Mirrors qai_forge::extensions::postprocess's split between IPostprocess
// (tensor[] -> terminal JSON) and ITransform (tensor[] -> tensor) — a
// pipeline transform stage may resolve to either kind, so the executor asks
// for one or the other explicitly depending on what the next edge consumer
// expects.
class TransformResolver {
public:
    virtual ~TransformResolver() = default;

    // True if `name` resolves to a registered tensor->tensor transform.
    virtual bool hasTransform(const std::string& name) const = 0;

    // True if `name` resolves to a registered tensor->JSON postprocess.
    virtual bool hasPostprocess(const std::string& name) const = 0;

    // Invokes a tensor->tensor transform. Returns one or more OWNED
    // OutputTensors — implementations must copy any ABI-borrowed view
    // before returning (see extensions/postprocess/TransformPlugin.h's
    // lifetime contract), so pipeline edges never hold a dangling/
    // overwritable view. Multiple outputs let one transform populate
    // several named stage output edges in a single call.
    virtual std::vector<OutputTensor> runTransform(
        const std::string& name,
        const std::vector<OutputTensor>& inputs,
        const std::map<std::string, std::string>& params) = 0;

    // Invokes a tensor->JSON postprocess.
    virtual nlohmann::json runPostprocess(
        const std::string& name,
        const std::vector<OutputTensor>& inputs,
        const std::map<std::string, std::string>& params) = 0;
};

} // namespace qai_forge::pipelines
