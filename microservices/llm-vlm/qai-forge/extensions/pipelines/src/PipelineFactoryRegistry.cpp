// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineFactoryRegistry.h"

#include <dirent.h>
#include <dlfcn.h>

#include <iostream>

namespace qai_forge::pipelines {

namespace {

using CreateFn  = IPipelineFactory* (*)();
using DestroyFn = void (*)(IPipelineFactory*);
using VersionFn = const char* (*)();

// Lists regular files directly under `dir` whose name ends in ".so"
// (non-recursive). Returns an empty list (logged, not fatal) if `dir`
// doesn't exist or can't be opened.
std::vector<std::string> listSharedObjects(const std::string& dir) {
    std::vector<std::string> out;

    DIR* d = opendir(dir.c_str());
    if (!d) {
        std::cout << "[PipelineFactoryRegistry] directory not found or unreadable, skipping: "
                  << dir << std::endl;
        return out;
    }

    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
        const std::string name = entry->d_name;
        if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0) {
            out.push_back(dir + "/" + name);
        }
    }
    closedir(d);
    return out;
}

} // namespace

void PipelineFactoryRegistry::loadOne(const std::string& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::cerr << "[PipelineFactoryRegistry] dlopen failed for " << path
                   << ": " << dlerror() << std::endl;
        return;
    }

    dlerror();  // clear any pending error before dlsym, per dlsym(3) convention
    auto* create_fn  = reinterpret_cast<CreateFn>(dlsym(handle, "CreatePipelineFactory"));
    auto* destroy_fn = reinterpret_cast<DestroyFn>(dlsym(handle, "DestroyPipelineFactory"));
    auto* version_fn = reinterpret_cast<VersionFn>(dlsym(handle, "PipelineFactoryAbiVersion"));

    if (!create_fn || !destroy_fn || !version_fn) {
        std::cerr << "[PipelineFactoryRegistry] " << path
                   << " does not export the IPipelineFactory ABI trio "
                      "(CreatePipelineFactory/DestroyPipelineFactory/"
                      "PipelineFactoryAbiVersion) — skipping"
                   << std::endl;
        dlclose(handle);
        return;
    }

    const std::string plugin_version = version_fn();
    if (plugin_version != kPipelineFactoryAbiVersion) {
        std::cerr << "[PipelineFactoryRegistry] " << path
                   << " ABI version mismatch (plugin=" << plugin_version
                   << " server=" << kPipelineFactoryAbiVersion << ") — skipping"
                   << std::endl;
        dlclose(handle);
        return;
    }

    IPipelineFactory* raw = create_fn();
    if (!raw) {
        std::cerr << "[PipelineFactoryRegistry] " << path
                   << " CreatePipelineFactory() returned null — skipping" << std::endl;
        dlclose(handle);
        return;
    }

    const std::string name = raw->name();
    for (const auto& existing : factories_) {
        if (existing->name() == name) {
            std::cerr << "[PipelineFactoryRegistry] " << path
                       << " declares factory name \"" << name
                       << "\" which is already registered — skipping" << std::endl;
            destroy_fn(raw);
            dlclose(handle);
            return;
        }
    }

    // shared_ptr wraps raw with a custom deleter calling the plugin's own
    // DestroyPipelineFactory — matches PostprocessPlugin's destroy-fn pattern.
    factories_.emplace_back(raw, destroy_fn);

    std::cout << "[PipelineFactoryRegistry] loaded pipeline factory \"" << name
              << "\" from " << path << std::endl;

    // Deliberately not dlclose(handle) on success — this factory's vtable
    // and code live inside this handle for the process lifetime.
}

void PipelineFactoryRegistry::loadDirectory(const std::string& dir) {
    const std::vector<std::string> paths = listSharedObjects(dir);
    if (paths.empty()) {
        std::cout << "[PipelineFactoryRegistry] no plugins found in " << dir << std::endl;
        return;
    }
    for (const auto& path : paths) loadOne(path);
}

const std::vector<std::shared_ptr<IPipelineFactory>>& PipelineFactoryRegistry::factories() const {
    return factories_;
}

} // namespace qai_forge::pipelines
