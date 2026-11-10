// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineRegistry.h"
#include "qai_forge/extensions/pipelines/PipelineGraphBuilder.h"
#include "qai_forge/extensions/pipelines/PipelineGraphExecutor.h"
#include "qai_forge/extensions/pipelines/PipelineSpecJson.h"

#include <dirent.h>

#include <fstream>
#include <iostream>
#include <sstream>

namespace qai_forge::pipelines {

namespace {

// Lists regular files directly under `dir` whose name ends in ".json"
// (non-recursive). Returns an empty list (logged, not fatal) if `dir`
// doesn't exist or can't be opened.
std::vector<std::string> listJsonFiles(const std::string& dir) {
    std::vector<std::string> out;

    DIR* d = opendir(dir.c_str());
    if (!d) {
        std::cout << "[PipelineRegistry] directory not found or unreadable, skipping: "
                  << dir << std::endl;
        return out;
    }

    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
        const std::string name = entry->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".json") == 0) {
            out.push_back(dir + "/" + name);
        }
    }
    closedir(d);
    return out;
}

} // namespace

PipelineRegistry::PipelineRegistry(PipelineServices services) : services_(services) {}

PipelineRegistry::~PipelineRegistry() = default;

void PipelineRegistry::registerPipeline(PipelineSpec spec, bool overwrite) {
    const bool exists = entries_.find(spec.name) != entries_.end();
    if (exists && !overwrite) {
        throw PipelineSpecError("pipeline '" + spec.name + "' is already registered");
    }
    auto graph = std::make_shared<internal::PipelineGraph>(internal::PipelineGraphBuilder::build(spec));

    Entry entry;
    entry.spec = std::move(spec);
    entry.graph = std::move(graph);

    const std::string name = entry.spec.name;
    entries_[name] = std::move(entry);
}

void PipelineRegistry::loadFactories(const PipelineFactoryRegistry& factories, bool overwrite) {
    for (const auto& factory : factories.factories()) {
        try {
            registerPipeline(factory->describe(), overwrite);
        } catch (const std::exception& e) {
            std::cerr << "[PipelineRegistry] factory '" << factory->name()
                       << "' failed to register: " << e.what() << std::endl;
        }
    }
}

void PipelineRegistry::loadDirectory(const std::string& dir) {
    const std::vector<std::string> paths = listJsonFiles(dir);
    if (paths.empty()) {
        std::cout << "[PipelineRegistry] no pipeline JSON files found in " << dir << std::endl;
        return;
    }
    for (const auto& path : paths) {
        std::ifstream file(path);
        if (!file) {
            std::cerr << "[PipelineRegistry] failed to open " << path << std::endl;
            continue;
        }
        std::ostringstream buf;
        buf << file.rdbuf();
        try {
            PipelineSpec spec = PipelineSpecJson::parse(buf.str());
            registerPipeline(std::move(spec), /*overwrite=*/true);
            std::cout << "[PipelineRegistry] loaded pipeline from " << path << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "[PipelineRegistry] " << path << ": " << e.what() << std::endl;
        }
    }
}

bool PipelineRegistry::has(const std::string& name) const {
    return entries_.find(name) != entries_.end();
}

std::vector<std::string> PipelineRegistry::list() const {
    std::vector<std::string> names;
    names.reserve(entries_.size());
    for (const auto& [name, entry] : entries_) {
        (void)entry;
        names.push_back(name);
    }
    return names;
}

const PipelineSpec& PipelineRegistry::get(const std::string& name) const {
    auto it = entries_.find(name);
    if (it == entries_.end()) {
        throw PipelineSpecError("pipeline '" + name + "' is not registered");
    }
    return it->second.spec;
}

PipelineResponse PipelineRegistry::run(const std::string& name,
                                        const PipelineInputs& inputs,
                                        const PipelineRunOptions& options) {
    auto it = entries_.find(name);
    if (it == entries_.end()) {
        throw PipelineSpecError("pipeline '" + name + "' is not registered");
    }

    internal::PipelineScope scope;
    for (const auto& [edge, value] : inputs.json_values) {
        scope[edge] = internal::PipelineValue::fromJson(value);
    }
    for (const auto& [edge, value] : inputs.tensor_values) {
        scope[edge] = internal::PipelineValue::fromTensor(value);
    }

    PipelineResponse response;
    internal::PipelineGraphExecutor executor(services_);
    executor.execute(*it->second.graph, scope, options.trace ? &response.trace : nullptr, options);

    for (const auto& out_edge : it->second.spec.outputs) {
        auto edge_it = scope.find(out_edge);
        if (edge_it == scope.end()) {
            throw PipelineSpecError("pipeline '" + name + "': output edge '" + out_edge +
                                     "' has no runtime value");
        }
        if (edge_it->second.isJson()) {
            response.json_outputs[out_edge] = edge_it->second.asJson();
        } else {
            response.tensor_outputs[out_edge] = edge_it->second.asTensor();
        }
    }

    return response;
}

} // namespace qai_forge::pipelines
