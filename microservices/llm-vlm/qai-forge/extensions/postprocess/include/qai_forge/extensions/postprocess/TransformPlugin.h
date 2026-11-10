// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/PostprocessConfig.h"
#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
#include "qai_forge/dto/TensorDTOs.h"

#include <string>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// TransformPlugin — a single pipeline transform loaded from a plugin .so.
//
// Mirrors PostprocessPlugin exactly, but wraps a postproc_abi::ITransform
// instance instead of a postproc_abi::IPostprocess instance — see
// qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h for the
// ITransform contract (notably: the returned OutputTensor's `data` is a
// non-owning view into a buffer the underlying plugin instance owns and
// keeps alive until its next call).
//
// Constructed only by PostprocessRegistry, which owns the dlopen/scanning
// mechanics and holds each instance for the process lifetime.
//
// Thread-safety: transform() may be invoked concurrently across independent
// execution contexts — see postproc_abi::ITransform's own thread-safety
// note; this wrapper adds no additional synchronization.
// ─────────────────────────────────────────────────────────────────────────────
class TransformPlugin {
public:
    TransformPlugin(const TransformPlugin&) = delete;
    TransformPlugin& operator=(const TransformPlugin&) = delete;

    ~TransformPlugin();

    // Converts `inputs`/`cfg` to the postproc_abi wire types, invokes the
    // underlying plugin's transform(), and returns its OutputTensor results
    // as-is (still non-owning views into the plugin's own buffer — callers
    // must copy/borrow before the next call on this same TransformPlugin).
    std::vector<postproc_abi::OutputTensor> transform(
        const std::vector<OutputTensor>& inputs,
        const PostprocessConfig&         cfg);

private:
    friend class PostprocessRegistry;

    using DestroyFn = void (*)(postproc_abi::ITransform*);

    TransformPlugin(postproc_abi::ITransform* instance, DestroyFn destroy);

    postproc_abi::ITransform* instance_;
    DestroyFn                  destroy_;
};
