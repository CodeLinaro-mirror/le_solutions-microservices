// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// IPipelineFactory — a coded pipeline definition, loaded from a plugin .so.
//
// Mirrors postproc_abi's plugin pattern: a .so exports the extern "C" trio
// below (CreatePipelineFactory/DestroyPipelineFactory/PipelineFactoryAbiVersion),
// built out-of-tree against qai-forge's installed pipeline-extension headers,
// and is dlopen'd at runtime by PipelineFactoryRegistry. Toolchain-coupled
// C++ ABI, same as postproc_abi — not a third-party-portable C ABI.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"

#include <string>

namespace qai_forge::pipelines {

// Independent of postproc_abi::kAbiVersion and QAI_FORGE_PLUGIN_ABI_VERSION.
inline const char* kPipelineFactoryAbiVersion = "1.0";

class IPipelineFactory {
public:
    virtual ~IPipelineFactory() = default;

    // Must match describe().name.
    virtual std::string name() const = 0;

    // Returns the coded pipeline's spec.
    virtual PipelineSpec describe() const = 0;
};

} // namespace qai_forge::pipelines

extern "C" {

qai_forge::pipelines::IPipelineFactory* CreatePipelineFactory();
void DestroyPipelineFactory(qai_forge::pipelines::IPipelineFactory* instance);
const char* PipelineFactoryAbiVersion();

} // extern "C"

// Defines the extern "C" factory trio above for a concrete IPipelineFactory
// subclass. Invoke once at file scope in a plugin's .cpp:
//   PIPELINE_FACTORY_ABI_EXPORT(YourFactory)
#define PIPELINE_FACTORY_ABI_EXPORT(ClassName)                                     \
    extern "C" {                                                                   \
    qai_forge::pipelines::IPipelineFactory* CreatePipelineFactory() {              \
        return new ClassName();                                                   \
    }                                                                              \
    void DestroyPipelineFactory(qai_forge::pipelines::IPipelineFactory* instance) { \
        delete instance;                                                          \
    }                                                                              \
    const char* PipelineFactoryAbiVersion() {                                     \
        return qai_forge::pipelines::kPipelineFactoryAbiVersion;                  \
    }                                                                              \
    }  /* extern "C" */
