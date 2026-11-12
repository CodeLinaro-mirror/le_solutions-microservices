// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// MistralAdapterPluginEntry — dlopen entry point for the Mistral/Ministral
// model-adapter plugin (qaiforge_plugin_adapter_mistral.so).
//
// Registers MistralAdapter against PluginRegistry's model-adapter
// extension point. Matches "mistral" and "ministral" (case-insensitive).
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/adapters/MistralAdapter.h"
#include "qai_forge/plugin/PluginRegistry.h"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>

namespace {

bool matchesMistral(const std::string& model_id) {
    std::string lower_id = model_id;
    std::transform(lower_id.begin(), lower_id.end(), lower_id.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return lower_id.find("mistral") != std::string::npos ||
           lower_id.find("ministral") != std::string::npos;
}

} // namespace

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::ModelAdapterEntry entry;
    entry.matches = matchesMistral;
    entry.create = []() -> std::shared_ptr<ModelAdapter> {
        return std::make_shared<MistralAdapter>();
    };
    entry.priority = 10;
    entry.name = "MistralAdapter";
    registry.registerModelAdapter(std::move(entry));
}
