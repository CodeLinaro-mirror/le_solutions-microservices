// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"
#include "PostprocessAbiConvert.h"
#include "imsdk_bridge/ImsdkModuleHandle.h"
#include "imsdk_bridge/ImsdkCapsParser.h"
#include "imsdk_bridge/ImsdkPostprocessAdapter.h"

#include <dirent.h>
#include <dlfcn.h>

#include <algorithm>
#include <iostream>

namespace {

using CreatePostprocessFn  = postproc_abi::IPostprocess* (*)();
using DestroyPostprocessFn = void (*)(postproc_abi::IPostprocess*);
using PostprocVersionFn    = const char* (*)();

using CreateTransformFn  = postproc_abi::ITransform* (*)();
using DestroyTransformFn = void (*)(postproc_abi::ITransform*);
using TransformVersionFn = const char* (*)();

// Lists regular files directly under `dir` whose name ends in ".so"
// (non-recursive — plugins are expected to be flat single-file .so drops).
// Returns an empty list (logged, not fatal) if `dir` doesn't exist or can't
// be opened.
std::vector<std::string> listSharedObjects(const std::string& dir) {
    std::vector<std::string> out;

    DIR* d = opendir(dir.c_str());
    if (!d) {
        std::cout << "[PostprocessRegistry] directory not found or unreadable, skipping: "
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

}  // namespace

PostprocessRegistry& PostprocessRegistry::getInstance() {
    static PostprocessRegistry instance;
    return instance;
}

void PostprocessRegistry::registerPostprocess(PostprocessInfo info) {
    entries_.emplace_back(std::move(info));
}

void PostprocessRegistry::registerTransform(TransformInfo info) {
    transform_entries_.emplace_back(std::move(info));
}

const PostprocessInfo* PostprocessRegistry::find(const std::string& name) const {
    for (const auto& entry : entries_) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

const TransformInfo* PostprocessRegistry::findTransform(const std::string& name) const {
    for (const auto& entry : transform_entries_) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

std::vector<const PostprocessInfo*> PostprocessRegistry::list() const {
    std::vector<const PostprocessInfo*> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) out.push_back(&entry);
    return out;
}

std::vector<const TransformInfo*> PostprocessRegistry::listTransforms() const {
    std::vector<const TransformInfo*> out;
    out.reserve(transform_entries_.size());
    for (const auto& entry : transform_entries_) out.push_back(&entry);
    return out;
}

std::vector<const PostprocessInfo*>
PostprocessRegistry::getCompatible(const std::vector<ModelTensorSpec>& output_specs) const {
    std::vector<const PostprocessInfo*> out;
    for (const auto& entry : entries_) {
        if (matchLayout(entry.layouts, output_specs) >= 0) {
            out.push_back(&entry);
        }
    }
    return out;
}

// Positional match: tensor count, shape and dtype
// membership in accepted_dtypes. Tensor names are ignored. Tries each layout
// in order and returns the index of the first match, or -1 if none match.
int PostprocessRegistry::matchLayout(
    const std::vector<std::vector<TensorExpectation>>& layouts,
    const std::vector<ModelTensorSpec>& output_specs) {

    for (size_t layout_idx = 0; layout_idx < layouts.size(); ++layout_idx) {
        const auto& layout = layouts[layout_idx];
        if (layout.size() != output_specs.size()) continue;

        bool matches = true;
        for (size_t i = 0; i < layout.size() && matches; ++i) {
            const TensorExpectation& expect = layout[i];
            const ModelTensorSpec&   actual = output_specs[i];

            if (expect.shape.size() != actual.shape.size()) { matches = false; break; }
            for (size_t d = 0; d < expect.shape.size(); ++d) {
                if (expect.shape[d] != -1 && expect.shape[d] != actual.shape[d]) { matches = false; break; }
            }
            if (!matches) break;

            TensorDataType actual_dtype = tensorDataTypeFromString(actual.dtype);
            bool dtype_ok = std::find(expect.accepted_dtypes.begin(),
                                       expect.accepted_dtypes.end(),
                                       actual_dtype) != expect.accepted_dtypes.end();
            if (!dtype_ok) { matches = false; break; }
        }

        if (matches) return static_cast<int>(layout_idx);
    }
    return -1;
}

// Loads one .so, probes for the postprocess ABI trio and/or the transform
// ABI trio independently, validates whichever trio(s) are present against
// kAbiVersion, and registers the plugin into the corresponding registry/
// registries. Never dlclose()s on success — the loaded instance(s) (and the
// code backing their vtables) are assumed to live for the process lifetime.
void PostprocessRegistry::loadOne(const std::string& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::cerr << "[PostprocessRegistry] dlopen failed for " << path
                   << ": " << dlerror() << std::endl;
        return;
    }

    dlerror();  // clear any pending error before dlsym, per dlsym(3) convention
    auto* create_postprocess_fn  = reinterpret_cast<CreatePostprocessFn>(dlsym(handle, "CreatePostprocess"));
    auto* destroy_postprocess_fn = reinterpret_cast<DestroyPostprocessFn>(dlsym(handle, "DestroyPostprocess"));
    auto* postprocess_version_fn = reinterpret_cast<PostprocVersionFn>(dlsym(handle, "PostprocAbiVersion"));

    dlerror();
    auto* create_transform_fn  = reinterpret_cast<CreateTransformFn>(dlsym(handle, "CreateTransform"));
    auto* destroy_transform_fn = reinterpret_cast<DestroyTransformFn>(dlsym(handle, "DestroyTransform"));
    auto* transform_version_fn = reinterpret_cast<TransformVersionFn>(dlsym(handle, "TransformAbiVersion"));

    const bool has_postprocess_trio =
        create_postprocess_fn && destroy_postprocess_fn && postprocess_version_fn;
    const bool has_transform_trio =
        create_transform_fn && destroy_transform_fn && transform_version_fn;

    if (!has_postprocess_trio && !has_transform_trio) {
        std::cerr << "[PostprocessRegistry] " << path
                   << " exports neither the postprocess ABI trio "
                      "(CreatePostprocess/DestroyPostprocess/PostprocAbiVersion) "
                      "nor the transform ABI trio (CreateTransform/DestroyTransform/"
                      "TransformAbiVersion) — skipping"
                   << std::endl;
        dlclose(handle);
        return;
    }

    bool registered_anything = false;

    if (has_postprocess_trio) {
        const std::string plugin_version = postprocess_version_fn();
        if (plugin_version != postproc_abi::kAbiVersion) {
            std::cerr << "[PostprocessRegistry] " << path
                       << " postprocess ABI version mismatch (plugin=" << plugin_version
                       << " server=" << postproc_abi::kAbiVersion << ") — skipping postprocess role"
                       << std::endl;
        } else {
            postproc_abi::IPostprocess* instance = create_postprocess_fn();
            if (!instance) {
                std::cerr << "[PostprocessRegistry] " << path
                           << " CreatePostprocess() returned null — skipping postprocess role" << std::endl;
            } else {
                const postproc_abi::PluginDescription abi_desc = instance->pluginInfo();
                const std::string name = abi_desc.name;
                if (find(name) != nullptr) {
                    std::cerr << "[PostprocessRegistry] " << path
                               << " declares postprocess name \"" << name
                               << "\" which is already registered — skipping "
                                  "(built-ins and earlier-loaded plugins are never shadowed)"
                               << std::endl;
                    destroy_postprocess_fn(instance);
                } else {
                    PostprocessInfo info;
                    info.name        = name;
                    info.description = abi_desc.description;
                    for (const auto& layout : abi_desc.layouts) {
                        std::vector<TensorExpectation> converted_layout;
                        converted_layout.reserve(layout.size());
                        for (const auto& expect : layout) converted_layout.push_back(postproc_convert::fromAbi(expect));
                        info.layouts.push_back(std::move(converted_layout));
                    }
                    for (const auto& param : abi_desc.parameters) {
                        info.parameters.push_back(postproc_convert::fromAbi(param));
                    }
                    info.instance.reset(new PostprocessPlugin(instance, destroy_postprocess_fn));

                    std::cout << "[PostprocessRegistry] loaded postprocess plugin \"" << name
                              << "\" from " << path << std::endl;
                    registerPostprocess(std::move(info));
                    registered_anything = true;
                }
            }
        }
    }

    if (has_transform_trio) {
        const std::string plugin_version = transform_version_fn();
        if (plugin_version != postproc_abi::kAbiVersion) {
            std::cerr << "[PostprocessRegistry] " << path
                       << " transform ABI version mismatch (plugin=" << plugin_version
                       << " server=" << postproc_abi::kAbiVersion << ") — skipping transform role"
                       << std::endl;
        } else {
            postproc_abi::ITransform* instance = create_transform_fn();
            if (!instance) {
                std::cerr << "[PostprocessRegistry] " << path
                           << " CreateTransform() returned null — skipping transform role" << std::endl;
            } else {
                const postproc_abi::PluginDescription abi_desc = instance->pluginInfo();
                const std::string name = abi_desc.name;
                if (findTransform(name) != nullptr) {
                    std::cerr << "[PostprocessRegistry] " << path
                               << " declares transform name \"" << name
                               << "\" which is already registered — skipping "
                                  "(built-ins and earlier-loaded plugins are never shadowed)"
                               << std::endl;
                    destroy_transform_fn(instance);
                } else {
                    TransformInfo info;
                    info.name        = name;
                    info.description = abi_desc.description;
                    for (const auto& layout : abi_desc.layouts) {
                        std::vector<TensorExpectation> converted_layout;
                        converted_layout.reserve(layout.size());
                        for (const auto& expect : layout) converted_layout.push_back(postproc_convert::fromAbi(expect));
                        info.layouts.push_back(std::move(converted_layout));
                    }
                    for (const auto& param : abi_desc.parameters) {
                        info.parameters.push_back(postproc_convert::fromAbi(param));
                    }
                    info.instance.reset(new TransformPlugin(instance, destroy_transform_fn));

                    std::cout << "[PostprocessRegistry] loaded transform plugin \"" << name
                              << "\" from " << path << std::endl;
                    registerTransform(std::move(info));
                    registered_anything = true;
                }
            }
        }
    }

    if (!registered_anything) {
        // Neither role successfully registered (version mismatch, null
        // create(), or name collision on every exported trio) — this
        // plugin's vtable/code is never used, so it's safe (and avoids an
        // open-ended fd/mapping leak) to dlclose() here, unlike the
        // success path below.
        dlclose(handle);
        return;
    }

    // Deliberately not dlclose(handle) — this plugin's vtable and code live
    // inside this handle for as long as any registry entry referencing it
    // does, which is the process lifetime.
}

void PostprocessRegistry::loadDirectory(const std::string& dir) {
    const std::vector<std::string> paths = listSharedObjects(dir);
    if (paths.empty()) {
        std::cout << "[PostprocessRegistry] no plugins found in " << dir << std::endl;
        return;
    }
    for (const auto& path : paths) loadOne(path);
}

namespace {

// Strips the "lib" prefix and ".so" suffix, e.g.
// "libml-postprocess-qfd.so" -> "ml-postprocess-qfd".
std::string stripLibSo(const std::string& filename) {
    std::string name = filename;
    if (name.rfind("lib", 0) == 0) name = name.substr(3);
    if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0) {
        name = name.substr(0, name.size() - 3);
    }
    return name;
}

// "ml-postprocess-qfd" -> "qfd" (the registry key used for client-facing
// ?postprocess= selection).
std::string shortName(const std::string& stem) {
    const std::string prefix = "ml-postprocess-";
    if (stem.rfind(prefix, 0) == 0) return stem.substr(prefix.size());
    return stem;
}

}  // namespace

void PostprocessRegistry::loadImsdkDirectory(const std::string& dir) {
    const std::vector<std::string> paths = listSharedObjects(dir);
    if (paths.empty()) {
        std::cout << "[PostprocessRegistry] no imsdk modules found in " << dir << std::endl;
        return;
    }

    for (const auto& path : paths) {
        auto handle = ImsdkModuleHandle::create(path);
        if (!handle) continue;  // already logged by create()

        const std::string caps_json = handle->module()->Caps();
        const imsdk_bridge::ParsedCaps caps = imsdk_bridge::parseCaps(caps_json);
        if (caps.type.empty()) {
            std::cerr << "[PostprocessRegistry] " << path
                       << " Caps() could not be parsed — skipping" << std::endl;
            continue;
        }

        // Only decoder-shaped roles are bridged — super-resolution/tensor
        // types produce image/tensor output, not a JSON postprocess result.
        static const std::vector<std::string> kSupportedTypes = {
            "object-detection", "pose-estimation", "image-segmentation",
            "depth-estimation", "image-classification", "audio-classification",
        };
        if (std::find(kSupportedTypes.begin(), kSupportedTypes.end(), caps.type) ==
            kSupportedTypes.end()) {
            std::cerr << "[PostprocessRegistry] " << path << " type '" << caps.type
                       << "' not bridged (unsupported by ImsdkPostprocessAdapter) — skipping"
                       << std::endl;
            continue;
        }

        const std::string stem = stripLibSo(path.substr(path.find_last_of('/') + 1));
        const std::string name = shortName(stem);

        if (find(name) != nullptr) {
            std::cerr << "[PostprocessRegistry] imsdk module \"" << name
                       << "\" collides with an already-registered postprocess — skipping"
                       << std::endl;
            continue;
        }

        postproc_abi::PluginDescription desc;
        desc.name = name;
        desc.description = "IMSDK-bridged postprocess (type: " + caps.type + ")";

        // std::shared_ptr so ImsdkPostprocessAdapter can keep the module
        // handle alive independently of PostprocessInfo::instance's
        // single-owner unique_ptr<PostprocessPlugin>.
        std::shared_ptr<ImsdkModuleHandle> shared_handle(std::move(handle));
        auto adapter = std::make_unique<imsdk_bridge::ImsdkPostprocessAdapter>(
            shared_handle, name, caps.type, desc);

        PostprocessInfo info;
        info.name = name;
        info.description = desc.description;
        info.layouts = caps.layouts;
        // Wrap directly — ImsdkPostprocessAdapter already implements
        // postproc_abi::IPostprocess, so PostprocessPlugin's dlopen'd
        // destroy_fn parameter is simply a no-op delete.
        info.instance.reset(new PostprocessPlugin(
            adapter.release(),
            [](postproc_abi::IPostprocess* p) { delete p; }));

        std::cout << "[PostprocessRegistry] bridged imsdk module \"" << name
                  << "\" (type=" << caps.type << ") from " << path << std::endl;
        registerPostprocess(std::move(info));
    }
}
