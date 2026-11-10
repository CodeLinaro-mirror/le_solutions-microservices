// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
#include "imsdk_bridge/ImsdkModuleHandle.h"

#include <memory>
#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// ImsdkPostprocessAdapter — adapts one IMSDK IModule instance onto our
// postproc_abi::IPostprocess interface, so it registers into
// PostprocessRegistry exactly like a native postprocess-*.cpp plugin.
//
// Holds the module handle for the process lifetime (shared_ptr, since the
// factory below also needs to keep it alive past PostprocessRegistry's
// normal single-owner PostprocessInfo::instance).
// ─────────────────────────────────────────────────────────────────────────────
namespace imsdk_bridge {

class ImsdkPostprocessAdapter : public postproc_abi::IPostprocess {
public:
    ImsdkPostprocessAdapter(std::shared_ptr<ImsdkModuleHandle> handle,
                             std::string name,
                             std::string imsdk_type,
                             postproc_abi::PluginDescription description);

    postproc_abi::PluginDescription pluginInfo() const override;

    std::string process(const std::vector<postproc_abi::OutputTensor>& raw,
                         const postproc_abi::RequestConfig& cfg) const override;

private:
    std::shared_ptr<ImsdkModuleHandle> handle_;
    std::string                        name_;
    std::string                        imsdk_type_;
    postproc_abi::PluginDescription    description_;
};

}  // namespace imsdk_bridge
