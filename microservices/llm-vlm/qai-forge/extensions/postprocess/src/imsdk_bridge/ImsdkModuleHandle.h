// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "imsdk_bridge/qti_ml_post_process_abi.h"

#include <memory>
#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// ImsdkModuleHandle — RAII wrapper around one dlopen()'d IMSDK
// libml-postprocess-<name>.so module.
//
// Owns the dlopen handle and the IModule instance for the process lifetime
// (same never-dlclose-on-success convention as PostprocessRegistry's own
// plugin loading). Construction fails (returns nullptr from create()) on
// any dlopen/dlsym/NewModule error — callers log and skip that module.
// ─────────────────────────────────────────────────────────────────────────────
class ImsdkModuleHandle {
public:
    ImsdkModuleHandle(const ImsdkModuleHandle&) = delete;
    ImsdkModuleHandle& operator=(const ImsdkModuleHandle&) = delete;

    // Returns nullptr (never throws) if the .so can't be opened, doesn't
    // export NewModule, or NewModule throws/returns null.
    static std::unique_ptr<ImsdkModuleHandle> create(const std::string& path);

    // Non-owning — valid for the handle's lifetime.
    IModule* module() const { return module_; }

    ~ImsdkModuleHandle();

private:
    ImsdkModuleHandle(void* dl_handle, IModule* module);

    void*    dl_handle_;
    IModule* module_;
};
