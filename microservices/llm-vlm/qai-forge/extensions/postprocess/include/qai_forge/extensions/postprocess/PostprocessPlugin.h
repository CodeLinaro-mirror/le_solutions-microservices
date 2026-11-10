// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/PostprocessConfig.h"
#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
#include "qai_forge/dto/TensorDTOs.h"

#include <nlohmann/json.hpp>

#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// PostprocessPlugin — a single postprocess loaded from a plugin .so.
//
// Owns one loaded postproc_abi::IPostprocess instance plus its destroy
// function, and bridges process() calls across the ABI boundary by
// converting to/from the postproc_abi types (see PostprocessAbiConvert.h).
// Constructed only by PostprocessRegistry, which owns the dlopen/scanning
// mechanics and holds each instance for the process lifetime.
//
// Thread-safety: process() may be invoked concurrently across detached
// threads (e.g. QAIServe's per-request /infer_postprocess handler threads),
// so it must stay stateless — no mutable member state beyond the plugin
// handle set up once at load time.
// ─────────────────────────────────────────────────────────────────────────────
class PostprocessPlugin {
public:
    PostprocessPlugin(const PostprocessPlugin&) = delete;
    PostprocessPlugin& operator=(const PostprocessPlugin&) = delete;

    ~PostprocessPlugin();

    nlohmann::json process(
        const TensorInferenceResponse& raw,
        const PostprocessConfig&       cfg);

private:
    friend class PostprocessRegistry;

    using DestroyFn = void (*)(postproc_abi::IPostprocess*);

    PostprocessPlugin(postproc_abi::IPostprocess* instance, DestroyFn destroy);

    postproc_abi::IPostprocess* instance_;
    DestroyFn                     destroy_;
};
