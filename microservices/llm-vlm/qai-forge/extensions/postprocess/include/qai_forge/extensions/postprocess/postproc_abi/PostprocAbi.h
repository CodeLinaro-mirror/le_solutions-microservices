// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// PostprocAbi.h — stable ABI boundary between qai-forge's postprocess
// extension package and postprocess/transform .so plugins.
//
// Deliberately self-contained: no qai_forge core includes, no nlohmann
// types in any signature. A postprocess plugin returns its result as a
// serialized JSON string (it may use nlohmann internally to build it) so
// the plugin build never needs to agree with the extension package on a
// specific json library version. A transform plugin returns an
// OutputTensor whose `data` points into a buffer the plugin itself owns
// and keeps alive — see ITransform below.
//
// Every plugin and this extension package are expected to be built by the
// same toolchain, so a C++ virtual-interface ABI is safe here — there is no
// cross-compiler/cross-STL boundary to worry about. If independent
// third-party binary portability across toolchains is required, replace
// this boundary with a C ABI instead.
//
// A postprocess plugin .so must export exactly these three extern "C" symbols:
//   postproc_abi::IPostprocess* CreatePostprocess();
//   void                        DestroyPostprocess(postproc_abi::IPostprocess*);
//   const char*                 PostprocAbiVersion();
//
// A transform plugin .so must export exactly these three extern "C" symbols:
//   postproc_abi::ITransform*   CreateTransform();
//   void                        DestroyTransform(postproc_abi::ITransform*);
//   const char*                 TransformAbiVersion();
//
// A single .so may export either trio, or both — PostprocessRegistry::loadOne()
// probes for each independently.
// ─────────────────────────────────────────────────────────────────────────────

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace postproc_abi {

// Bump on any breaking change to this header; PostprocPlugin/TransformPlugin
// reject a plugin whose PostprocAbiVersion()/TransformAbiVersion() doesn't
// match exactly. One ABI version string covers both roles — a plugin that
// implements both IPostprocess and ITransform reports the same version for
// both trios. Independent from QAI_FORGE_PLUGIN_ABI_VERSION — this ABI is
// not tied to core qai-forge's runtime-plugin ABI version.
//
// Bumped 1.0 -> 1.1 to add DataType::UINT16, required to represent the
// uint16-quantized tensors QNN AI-Hub bundles (e.g. Stable Diffusion's
// text_encoder/unet/vae .bin files) declare in their metadata.json. This is
// a breaking change — every plugin .so must be rebuilt against the new
// header, since PostprocPlugin/TransformPlugin's version check otherwise
// rejects the mismatch rather than risk decoding a UINT16 tensor layout
// written by an old plugin incorrectly.
inline const char* kAbiVersion = "1.1";

enum class DataType {
    FLOAT32,
    FLOAT16,
    INT32,
    INT16,
    INT8,
    UINT8,
    UINT16,
    BOOL,
    BYTES,
};

// Number of DataType enumerators above. PostprocessAbiConvert.cpp
// static_asserts its TensorDataType<->DataType lookup table against this so
// an enumerator added to one without a matching table row fails the build
// instead of silently misdecoding at runtime.
const size_t kDataTypeCount = 9;

// One tensor's shape/dtype expectations, one entry per output tensor in a
// given layout (see PluginDescription::layouts below). Each shape dimension is
// either an exact size or -1 (open wildcard, matches any size).
struct TensorExpectation {
    std::vector<int64_t>  shape;
    std::vector<DataType> accepted_dtypes;
};

// One request-time parameter a plugin accepts (query param on
// infer_postprocess, or a pipeline stage param) — advertised via discovery
// endpoints only, not enforced by the loader/registry.
struct ParameterSchema {
    std::string name;
    std::string type;
    std::string default_val;
    std::string description;
};

// Metadata-only tensor spec (name/shape/dtype/quant params), used for
// RequestConfig::input_specs/output_specs.
struct TensorSpec {
    std::string          name;
    std::vector<int64_t> shape;
    DataType             dtype = DataType::FLOAT32;
    float                quant_scale = 1.0f;
    int32_t              quant_zero_point = 0;
};

// A single raw output tensor at inference time — data + shape, no quant
// params (those travel separately via RequestConfig::output_specs, indexed
// positionally in the same order as this vector).
//
// Also used as ITransform::transform()'s return type: a transform plugin
// returns an OutputTensor whose `data`/`data_len` point into a buffer the
// plugin itself owns and keeps alive until its next call on the same
// instance (same non-owning-pointer contract IPostprocess::process()
// already uses for its `raw` parameter) — the caller copies/borrows the
// bytes into the next consumer's value, no base64, no JSON round-trip.
struct OutputTensor {
    std::string           name;
    std::vector<int64_t>  shape;
    DataType              dtype = DataType::FLOAT32;
    const uint8_t*        data = nullptr;
    size_t                data_len = 0;
};

struct RequestConfig {
    int  image_width = 0;
    int  image_height = 0;
    bool include_raw = false;
    int  layout_index = 0;
    std::vector<TensorSpec> input_specs;
    std::vector<TensorSpec> output_specs;
    std::string labels_path;
    std::map<std::string, std::string> extra;
};

// Static self-description of a plugin — name, description, supported tensor
// layouts, and accepted request parameters. Shared by IPostprocess and
// ITransform plugins alike.
struct PluginDescription {
    std::string name;
    std::string description;

    // One entry per supported tensor arrangement; each entry is the ordered
    // list of per-tensor expectations for that arrangement. The caller
    // tries each in order and uses the first the inputs match.
    std::vector<std::vector<TensorExpectation>> layouts;

    // Advertised in discovery endpoints only.
    std::vector<ParameterSchema> parameters;
};

class IPostprocess {
public:
    virtual ~IPostprocess() = default;

    virtual PluginDescription pluginInfo() const = 0;

    // Returns a JSON-serialized result object (plugin dump()s its own
    // nlohmann::json internally). Must be safe to call concurrently from
    // multiple threads on the same instance — the registry creates one
    // instance per plugin and shares it across all requests.
    virtual std::string process(const std::vector<OutputTensor>& raw,
                                 const RequestConfig& cfg) const = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// ITransform — a pipeline-stage transform plugin.
//
// Unlike IPostprocess (which decodes raw model outputs into a terminal JSON
// result), a transform's output is one or more OutputTensors that can feed
// subsequent pipeline stages (another model, another transform) with zero
// base64/JSON round-trip — the basis for extensions/pipelines. Multiple
// outputs let one transform stage produce several named edges in a single
// call (e.g. a multistep solver carrying both its next-state and an
// internal history tensor forward).
//
// The same non-owning-pointer contract as OutputTensor (and IPostprocess's
// `raw` parameter) applies to every returned tensor: the data pointed to
// must remain valid until the next call on this same instance.
// Implementations typically keep a per-instance scratch buffer (resized as
// needed) that the previous call's return value aliases.
//
// Must be safe to call concurrently from multiple threads on the same
// instance ONLY IF the implementation's scratch buffer is not shared across
// calls (e.g. thread-local or stack-allocated per call) — otherwise two
// concurrent transform() calls would race on the same buffer. Simpler
// transforms (pure functions with no retained state) can satisfy this
// trivially; stateful ones must document their own concurrency contract.
// ─────────────────────────────────────────────────────────────────────────────
class ITransform {
public:
    virtual ~ITransform() = default;

    virtual PluginDescription pluginInfo() const = 0;

    virtual std::vector<OutputTensor> transform(const std::vector<OutputTensor>& inputs,
                                                 const RequestConfig& cfg) const = 0;
};

}  // namespace postproc_abi

extern "C" {

postproc_abi::IPostprocess* CreatePostprocess();
void DestroyPostprocess(postproc_abi::IPostprocess* instance);
const char* PostprocAbiVersion();

postproc_abi::ITransform* CreateTransform();
void DestroyTransform(postproc_abi::ITransform* instance);
const char* TransformAbiVersion();

}  // extern "C"

// Defines the extern "C" factory trio above for a concrete IPostprocess
// subclass. Invoke once at file scope in a plugin's .cpp:
//   POSTPROC_ABI_EXPORT(YourModelPostprocess)
#define POSTPROC_ABI_EXPORT(ClassName)                                    \
    extern "C" {                                                          \
    postproc_abi::IPostprocess* CreatePostprocess() {                     \
        return new ClassName();                                          \
    }                                                                     \
    void DestroyPostprocess(postproc_abi::IPostprocess* instance) {       \
        delete instance;                                                 \
    }                                                                     \
    const char* PostprocAbiVersion() {                                   \
        return postproc_abi::kAbiVersion;                                \
    }                                                                     \
    }  /* extern "C" */

// Defines the extern "C" factory trio above for a concrete ITransform
// subclass. Invoke once at file scope in a plugin's .cpp:
//   TRANSFORM_ABI_EXPORT(YourTransform)
// A single .cpp may invoke both POSTPROC_ABI_EXPORT and TRANSFORM_ABI_EXPORT
// if its plugin implements both interfaces (each macro defines a disjoint
// set of symbol names, so there is no collision).
#define TRANSFORM_ABI_EXPORT(ClassName)                                   \
    extern "C" {                                                          \
    postproc_abi::ITransform* CreateTransform() {                         \
        return new ClassName();                                          \
    }                                                                     \
    void DestroyTransform(postproc_abi::ITransform* instance) {           \
        delete instance;                                                 \
    }                                                                     \
    const char* TransformAbiVersion() {                                  \
        return postproc_abi::kAbiVersion;                                \
    }                                                                     \
    }  /* extern "C" */
