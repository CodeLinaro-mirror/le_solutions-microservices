// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/PostprocessPlugin.h"
#include "qai_forge/extensions/postprocess/TransformPlugin.h"
#include "qai_forge/dto/TensorDTOs.h"
#include "qai_forge/managers/ModelConfigManager.h"

#include <memory>
#include <string>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// TensorExpectation — what one output tensor must look like for a
// postprocess/transform plugin to be compatible with a model. Shape match and
// a set of acceptable dtypes. One TensorExpectation per output tensor
// in one PostprocessInfo::layouts[] (or TransformInfo::layouts[]) entry. Each
// shape dimension is either an exact size or -1 (open wildcard, matches any
// size).
// ─────────────────────────────────────────────────────────────────────────────
struct TensorExpectation {
    std::vector<int64_t>        shape;           // per-dim: exact or -1 wildcard
    std::vector<TensorDataType> accepted_dtypes;  // {UINT8, FP16, FP32} covers all precision variants
};

// ─────────────────────────────────────────────────────────────────────────────
// ParameterSchema — a single query parameter a postprocess/transform accepts.
// Serialised into discovery endpoints so clients know what to pass without
// hardcoding anything.
// ─────────────────────────────────────────────────────────────────────────────
struct ParameterSchema {
    std::string name;         // e.g. "conf_threshold"
    std::string type;         // "float" | "int" | "bool"
    std::string default_val;  // e.g. "0.5"
    std::string description;
};

// ─────────────────────────────────────────────────────────────────────────────
// PostprocessInfo — one entry in the registry per postprocess.
//
// `layouts` is a list of tensor layout variants — each layout is a positional
// list of TensorExpectation. The compatibility check tries each layout in
// order and returns the first match along with its index. This allows one
// postprocess to handle architecturally equivalent models that differ only
// in tensor arrangement (e.g. grid vs flat output).
//
// unique_ptr is move-only, so PostprocessInfo is also move-only. The
// registry stores entries in a std::vector and inserts via
// emplace_back(std::move(info)).
// ─────────────────────────────────────────────────────────────────────────────
struct PostprocessInfo {
    std::string                                  name;        // registry key
    std::string                                  description; // info
    std::vector<std::vector<TensorExpectation>>  layouts;     // each entry is one supported tensor layout
    std::vector<ParameterSchema>                 parameters;  // surfaced in discovery endpoints
    std::unique_ptr<PostprocessPlugin>           instance;    // created once at startup, lives forever
};

// ─────────────────────────────────────────────────────────────────────────────
// TransformInfo — one entry in the registry per pipeline transform.
//
// Mirrors PostprocessInfo exactly, but wraps a TransformPlugin
// (postproc_abi::ITransform) instead of a PostprocessPlugin
// (postproc_abi::IPostprocess) — see qai_forge/extensions/postprocess/
// postproc_abi/PostprocAbi.h for why these are two distinct interfaces
// sharing one ABI header, loader, and version string.
// ─────────────────────────────────────────────────────────────────────────────
struct TransformInfo {
    std::string                                  name;
    std::string                                  description;
    std::vector<std::vector<TensorExpectation>>  layouts;
    std::vector<ParameterSchema>                 parameters;
    std::unique_ptr<TransformPlugin>             instance;
};

// ─────────────────────────────────────────────────────────────────────────────
// PostprocessRegistry — Meyer's singleton, single source of truth for every
// postprocess AND transform plugin this extension package knows about.
//
// Reusable registry — QAIServe, pipeline execution, or any other consumer
// can load and query the same catalog of postprocess/transform plugins.
// ─────────────────────────────────────────────────────────────────────────────
class PostprocessRegistry {
public:
    static PostprocessRegistry& getInstance();  // Meyer's singleton

    // Scans `dir` for *.so files (non-recursive) and attempts to load each as
    // a postprocess and/or transform plugin (a single .so may export either
    // ABI trio, or both — see loadOne()). A missing or empty directory is
    // logged and skipped, not fatal. Each successfully-loaded plugin is
    // registered under its own name() — if that name is already registered
    // (by an earlier directory scan or an earlier .so in this same scan,
    // within its own registry — postprocess and transform names are tracked
    // independently), the new one is logged as skipped and the earlier
    // registration wins, so a client-supplied plugin can never shadow a
    // built-in.
    //
    // Call once per directory. Never hot-reloaded — adding/updating
    // a plugin requires a process restart. A successfully-loaded plugin's
    // .so is never dlclose()'d: the instance and the code backing its vtable
    // live for the process lifetime, matching PostprocessInfo::instance's /
    // TransformInfo::instance's "created once, lives forever" contract.
    void loadDirectory(const std::string& dir);

    // Scans `dir` for IMSDK libml-postprocess-*.so modules (IModule ABI,
    // see src/imsdk_bridge/) and bridges each into this same registry under
    // the PostprocessPlugin role. No-op if `dir` is missing/empty — lets
    // the feature stay dormant when IMSDK isn't installed/mounted. Same
    // built-in-wins-on-name-collision rule as loadDirectory().
    void loadImsdkDirectory(const std::string& dir);

    // Called once per postprocess at startup via static initializer in each .cpp
    void registerPostprocess(PostprocessInfo info);

    // Called once per transform at startup via static initializer in each .cpp
    void registerTransform(TransformInfo info);

    // Look up a postprocess by name from e.g. a ?postprocess= query param.
    // Returns nullptr if not found.
    const PostprocessInfo* find(const std::string& name) const;

    // Look up a transform by name from e.g. a pipeline stage's
    // transform_name field. Returns nullptr if not found.
    const TransformInfo* findTransform(const std::string& name) const;

    // Full postprocess catalog — e.g. for a discovery endpoint.
    std::vector<const PostprocessInfo*> list() const;

    // Full transform catalog — mirrors list() above.
    std::vector<const TransformInfo*> listTransforms() const;

    // Filter postprocess catalog by compatibility with this model's outputs
    std::vector<const PostprocessInfo*>
        getCompatible(const std::vector<ModelTensorSpec>& output_specs) const;

    // Compatibility-check implementation. Tries each entry in `layouts`
    // in order and returns the index of the first one that matches `output_specs`
    // positionally (count, shape — exact or -1 wildcard per dim — and dtype
    // membership), or -1 if none match.
    static int matchLayout(const std::vector<std::vector<TensorExpectation>>& layouts,
                            const std::vector<ModelTensorSpec>& output_specs);

private:
    // Loads one .so, probes for the postprocess ABI trio and/or the
    // transform ABI trio independently (neither is fatal if missing — a
    // plugin exporting neither trio is logged and skipped; one exporting
    // only one trio is registered under that role only), validates whichever
    // trio(s) are present against kAbiVersion, and registers the plugin into
    // the corresponding registry/registries. Never dlclose()s on success —
    // the loaded instance(s) (and the code backing their vtables) are
    // assumed to live for the process lifetime.
    void loadOne(const std::string& path);

    std::vector<PostprocessInfo> entries_;
    std::vector<TransformInfo> transform_entries_;
};
