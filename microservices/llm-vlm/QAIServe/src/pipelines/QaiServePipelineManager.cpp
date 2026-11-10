// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifdef QAISERVE_ENABLE_PIPELINES

#include "pipelines/QaiServePipelineManager.h"
#include "qai_forge/extensions/pipelines/PostprocessTransformResolver.h"
#include "qai_forge/extensions/pipelines/PipelineFactoryRegistry.h"
#include "qai_forge/QaiForge.h"

#include <cstdlib>
#include <string>

namespace {

// Lives for the process lifetime, matching PostprocessRegistry's own
// "created once, lives forever" contract for its loaded plugin instances —
// this resolver itself holds no state beyond a reference obtained lazily
// via PostprocessRegistry::getInstance() on each call.
qai_forge::pipelines::PostprocessTransformResolver& resolverInstance() {
    static qai_forge::pipelines::PostprocessTransformResolver resolver;
    return resolver;
}

std::string envOr(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return (v && v[0] != '\0') ? v : fallback;
}

// Populates `registry` with coded (dlopen'd) factory pipelines, then any
// JSON pipeline definitions (which may override a same-named coded default).
// Takes a reference rather than returning by value — PipelineRegistry has
// no copy/move constructor.
void populateRegistry(qai_forge::pipelines::PipelineRegistry& registry) {
    qai_forge::pipelines::PipelineFactoryRegistry factories;

    // Mounted factories first — win on name collision via loadOne()'s dedup.
    factories.loadDirectory(envOr("PIPELINE_FACTORY_PLUGINS_DIR", "/mnt/work/pipeline-factories"));
    // Built-in coded-pipeline factories installed by qai-forge's CMake, if any.
    factories.loadDirectory("/usr/lib/qai-forge/extensions/pipelines/plugins");

    registry.loadFactories(factories);

    registry.loadDirectory(envOr("PIPELINES_DIR", "/mnt/work/pipelines"));
}

} // namespace

qai_forge::pipelines::PipelineRegistry& QaiServePipelineManager::getInstance() {
    static qai_forge::pipelines::PipelineRegistry registry(
        qai_forge::pipelines::PipelineServices{
            qai_forge::QaiForge::getInstance(),
            resolverInstance(),
        });
    static bool loaded = [&]() { populateRegistry(registry); return true; }();
    (void)loaded;
    return registry;
}

#endif // QAISERVE_ENABLE_PIPELINES
