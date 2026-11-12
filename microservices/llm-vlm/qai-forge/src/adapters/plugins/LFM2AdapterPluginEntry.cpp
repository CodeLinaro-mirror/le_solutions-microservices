// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// LFM2AdapterPluginEntry — dlopen entry point for the LFM2/LFM3
// model-adapter plugin (qaiforge_plugin_adapter_lfm2.so).
//
// Registers LFM2Adapter against PluginRegistry's model-adapter extension
// point. Matches "lfm" broadly (case-insensitive) — covers LFM2-*,
// LFM2.5-*, LFM3-*, LFM2.5-VL-*, LFM3-VL-* model ids.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/adapters/LFM2Adapter.h"
#include "qai_forge/plugin/PluginRegistry.h"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>

namespace {

bool matchesLfm(const std::string& model_id) {
    std::string lower_id = model_id;
    std::transform(lower_id.begin(), lower_id.end(), lower_id.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return lower_id.find("lfm") != std::string::npos;
}

} // namespace

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::ModelAdapterEntry entry;
    entry.matches = matchesLfm;
    entry.create = []() -> std::shared_ptr<ModelAdapter> {
        return std::make_shared<LFM2Adapter>();
    };
    entry.priority = 10;
    entry.name = "LFM2Adapter";
    registry.registerModelAdapter(std::move(entry));
}
