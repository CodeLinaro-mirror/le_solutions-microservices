// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineFactoryRegistry — dlopen-loaded coded pipeline catalog.
//
// Not a singleton — explicitly constructed/owned by its caller (same
// pattern as PipelineRegistry itself). Loads *.so plugin files exporting
// the IPipelineFactory ABI trio (see PipelineFactory.h), each describing
// one coded PipelineSpec. Never dlclose()s on success — a loaded
// instance's vtable/code must live for the process lifetime.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineFactory.h"

#include <memory>
#include <string>
#include <vector>

namespace qai_forge::pipelines {

class PipelineFactoryRegistry {
public:
    // Scans `dir` for *.so files (non-recursive) and loads each as an
    // IPipelineFactory plugin. Missing/empty/unreadable directory is
    // logged and skipped, not fatal. ABI mismatch, null factory, or a
    // name collision with an already-loaded factory causes that one .so
    // to be skipped (logged), without aborting the rest of the scan.
    void loadDirectory(const std::string& dir);

    const std::vector<std::shared_ptr<IPipelineFactory>>& factories() const;

private:
    void loadOne(const std::string& path);

    std::vector<std::shared_ptr<IPipelineFactory>> factories_;
};

} // namespace qai_forge::pipelines
