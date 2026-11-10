// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineRegistry — named-pipeline catalog.
//
// NOT a Meyer's singleton like qai_forge::extensions::postprocess::
// PostprocessRegistry — a pipeline registry is explicitly constructed by its
// owner (e.g. QAIServe's main.cpp) with a PipelineServices bundle, so there
// is no implicit dependency on process-wide global state and tests can
// construct independent registries with fake services.
//
// Each registered pipeline's PipelineSpec is compiled to a PipelineGraph
// exactly once, at registration time — register() throws PipelineSpecError
// immediately if compilation fails, rather than deferring the error to the
// first run() call.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"
#include "qai_forge/extensions/pipelines/PipelineExecutor.h"
#include "qai_forge/extensions/pipelines/PipelineFactoryRegistry.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace qai_forge::pipelines::internal {
struct PipelineGraph;
} // namespace qai_forge::pipelines::internal

namespace qai_forge::pipelines {

class PipelineRegistry {
public:
    explicit PipelineRegistry(PipelineServices services);
    ~PipelineRegistry();

    PipelineRegistry(const PipelineRegistry&) = delete;
    PipelineRegistry& operator=(const PipelineRegistry&) = delete;

    // Compiles and registers `spec` under spec.name. Throws
    // PipelineSpecError if compilation fails. If `overwrite` is false
    // (default) and spec.name is already registered, also throws
    // PipelineSpecError; if `overwrite` is true, replaces the existing
    // entry instead (used by loadDirectory() so JSON files can override
    // coded defaults loaded via loadFactories()).
    void registerPipeline(PipelineSpec spec, bool overwrite = false);

    // Registers every factory's describe() through registerPipeline().
    // A factory whose spec fails to compile is logged and skipped —
    // isolated per-factory, not fatal to the batch.
    void loadFactories(const PipelineFactoryRegistry& factories, bool overwrite = false);

    // Scans `dir` for *.json files (non-recursive), parses each as a
    // PipelineSpec, and registers it with overwrite=true (a JSON file can
    // replace a coded default of the same name). Missing/empty directory
    // is logged and skipped, not fatal. A bad file is logged and skipped.
    void loadDirectory(const std::string& dir);

    // True if a pipeline named `name` is registered.
    bool has(const std::string& name) const;

    // Every registered pipeline's name, for a discovery endpoint.
    std::vector<std::string> list() const;

    // Returns the named pipeline's spec, for a detail endpoint. Throws
    // PipelineSpecError if `name` is unregistered.
    const PipelineSpec& get(const std::string& name) const;

    // Runs the named pipeline's already-compiled graph against `inputs`.
    // Throws PipelineSpecError(name not found) if `name` is unregistered.
    PipelineResponse run(const std::string& name,
                        const PipelineInputs& inputs,
                        const PipelineRunOptions& options = {});

private:
    struct Entry {
        PipelineSpec spec;
        std::shared_ptr<internal::PipelineGraph> graph;
    };

    PipelineServices services_;
    std::map<std::string, Entry> entries_;
};

} // namespace qai_forge::pipelines
