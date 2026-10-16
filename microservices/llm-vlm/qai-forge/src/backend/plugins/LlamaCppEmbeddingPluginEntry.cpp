// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/backend/LlamaCppEmbeddingBackend.h"
#include "qai_forge/plugin/PluginRegistry.h"
#include <memory>
#include <utility>

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::EmbeddingEntry entry;
    entry.create_backend = []() -> std::unique_ptr<qai_forge::IEmbeddingBackend> {
        return std::make_unique<LlamaCppEmbeddingBackend>();
    };
    registry.registerEmbedding("llamacpp", std::move(entry));

    PluginRegistry::EmbeddingEntry embedding;
    embedding.create_backend = []() -> std::unique_ptr<qai_forge::IEmbeddingBackend> {
        return std::make_unique<LlamaCppEmbeddingBackend>();
    };
    registry.registerEmbedding("embeddingllamacpp", std::move(embedding));
}
