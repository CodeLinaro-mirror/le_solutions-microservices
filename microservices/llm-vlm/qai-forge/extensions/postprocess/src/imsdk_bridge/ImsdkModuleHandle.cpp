// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "imsdk_bridge/ImsdkModuleHandle.h"

#include <dlfcn.h>
#include <iostream>

namespace {

void imsdkLogSink(uint32_t level, const char* msg) {
    // Routed to stderr/stdout uniformly — IMSDK modules log via this
    // callback instead of a fixed logging framework.
    if (level == LogLevel::kError || level == LogLevel::kWarning) {
        std::cerr << "[imsdk] " << msg << std::endl;
    } else {
        std::cout << "[imsdk] " << msg << std::endl;
    }
}

}  // namespace

ImsdkModuleHandle::ImsdkModuleHandle(void* dl_handle, IModule* module)
    : dl_handle_(dl_handle), module_(module) {}

ImsdkModuleHandle::~ImsdkModuleHandle() {
    // Module instance is freed, but the .so handle is kept open (same
    // convention as PostprocessRegistry) since its code backs the vtable.
    delete module_;
}

std::unique_ptr<ImsdkModuleHandle> ImsdkModuleHandle::create(const std::string& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::cerr << "[ImsdkModuleHandle] dlopen failed for " << path
                   << ": " << dlerror() << std::endl;
        return nullptr;
    }

    dlerror();
    using NewModuleFn = IModule* (*)(LogCallback);
    auto* new_module_fn = reinterpret_cast<NewModuleFn>(dlsym(handle, ML_POST_PROCESS_MODULE_NEW_FUNC));
    if (!new_module_fn) {
        std::cerr << "[ImsdkModuleHandle] " << path
                   << " does not export " << ML_POST_PROCESS_MODULE_NEW_FUNC << std::endl;
        dlclose(handle);
        return nullptr;
    }

    IModule* module = nullptr;
    try {
        module = new_module_fn(imsdkLogSink);
    } catch (const std::exception& e) {
        std::cerr << "[ImsdkModuleHandle] " << path
                   << " NewModule() threw: " << e.what() << std::endl;
        dlclose(handle);
        return nullptr;
    }

    if (!module) {
        std::cerr << "[ImsdkModuleHandle] " << path << " NewModule() returned null" << std::endl;
        dlclose(handle);
        return nullptr;
    }

    return std::unique_ptr<ImsdkModuleHandle>(new ImsdkModuleHandle(handle, module));
}
