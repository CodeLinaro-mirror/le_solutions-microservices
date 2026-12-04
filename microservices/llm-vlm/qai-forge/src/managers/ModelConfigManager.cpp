// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// ModelConfigManager — Layer 2 Implementation
//
// Scans model bundles from the models directory, copies and patches JSON
// config files into a generation-scoped discovery directory (to avoid
// corrupting original bundles and to avoid invalidating files still in use
// by resident runtimes on rescan), and exposes a clean read-only API to the
// orchestration pipeline.
//
// Design:
//   - Pure data manager: no process spawning, no inference handles.
//   - Thread-safe via shared_mutex (multiple readers, single writer on reload).
//   - Supports both metadata.json (new format) and model_config.json (legacy).
//
// Discovery-safety design:
//   Each scanModelBundles() call builds an entirely new generation directory
//   (tmp_config_dir_/generation-<stamp>/) without touching the previously
//   published generation. Only on full success is models_/current_generation_
//   atomically swapped under the write lock. ModelConfigHandle keeps a
//   shared_ptr<const void> reference to the generation it was resolved from,
//   so as long as any caller retains a handle, that generation's on-disk
//   files remain alive even after a subsequent scan publishes a new one.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/Logger.h"
#ifdef QAI_FORGE_BUILD_LLAMACPP
#include "qai_forge/utils/GgufMetadataReader.h"
#include "qai_forge/adapters/ModelAdapterFactory.h"
#include "qai_forge/adapters/ModelAdapter.h"
#endif
#if defined(QAI_FORGE_BUILD_GENIE) || defined(QAI_FORGE_BUILD_LITERT_LM)
#include "minja/chat-template.hpp"
#endif
#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace fs = std::filesystem;

namespace {

constexpr int kMaxConfiguredGenieSlots = 16;

// Lowercase, fold '-' to '_', strip AI Hub Models' leaked enum prefixes
// ("GENIEX_"/"RUNTIME_"); no-op for already-correct values.
std::string stripRuntimeEnumPrefix(std::string runtime) {
    std::transform(runtime.begin(), runtime.end(), runtime.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    std::replace(runtime.begin(), runtime.end(), '-', '_');

    // AI Hub can stack enum prefixes (e.g. "RUNTIME_GENIEX_QAIRT"), so
    // strip "runtime_"/"geniex_" repeatedly until neither matches.
    const std::string geniex_prefix = "geniex_";
    const std::string runtime_enum_prefix = "runtime_";
    bool stripped = true;
    while (stripped) {
        stripped = false;
        if (runtime.rfind(runtime_enum_prefix, 0) == 0) {
            runtime.erase(0, runtime_enum_prefix.size());
            stripped = true;
        }
        if (runtime.rfind(geniex_prefix, 0) == 0) {
            runtime.erase(0, geniex_prefix.size());
            stripped = true;
        }
    }

    return runtime;
}

std::string runtimeAliasKey(std::string runtime) {
    runtime = stripRuntimeEnumPrefix(std::move(runtime));
    runtime.erase(std::remove(runtime.begin(), runtime.end(), '_'),
                  runtime.end());
    return runtime;
}

std::string normalizeRuntime(const std::string& runtime) {
    static const std::unordered_map<std::string, std::string> aliases = {
        {"genie", "genie"},
        {"qairt", "genie"},
        {"llama", "llamacpp"},
        {"llamacpp", "llamacpp"},
        {"embeddingllamacpp", "embeddingllamacpp"},
        {"litertlm", "litert_lm"},
    };

    const std::string key = runtimeAliasKey(runtime);
    auto it = aliases.find(key);
    if (it != aliases.end()) {
        return it->second;
    }
    // No alias hit: fall back to prefix-stripped spelling so any leaked
    // "RUNTIME_<X>" resolves; already-correct values pass through as-is.
    return stripRuntimeEnumPrefix(runtime);
}

// Mirrors normalizeRuntime's enum-leak fix for "precision" (e.g.
// "PRECISION_W4A16" -> "w4a16"); already-correct values unchanged.
std::string normalizePrecision(std::string precision) {
    std::transform(precision.begin(), precision.end(), precision.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    const std::string precision_enum_prefix = "precision_";
    if (precision.rfind(precision_enum_prefix, 0) == 0) {
        precision.erase(0, precision_enum_prefix.size());
    }
    return precision;
}

// ─────────────────────────────────────────────────────────────────────────────
// loadJinjaChatTemplate — populate ModelConfig::jinja_chat_template /
// jinja_bos_token from the bundle's tokenizer_config.json and/or standalone
// chat_template.jinja, if present.
//
// This is the standard HuggingFace chat template schema (a raw Jinja2
// string), shipped by GenieX_qairt/AI-Hub bundles alongside the bundle's
// other manifest files. It is unrelated to — and deliberately kept separate
// from — the legacy prefix/suffix ModelConfig::chat_template object
// populated from metadata.json/geniex.json's "genie."."chat_template" field
// just above each call site: both can be present in the same bundle at once,
// since they live in different files with different schemas, not different
// versions of the same thing.
//
// HuggingFace ships this template two ways depending on the bundle's export
// tooling/version: embedded as tokenizer_config.json's "chat_template" key
// (older convention), or split out into a standalone chat_template.jinja
// file alongside it (newer convention). Both are "the" template, not
// different versions of it, so we read tokenizer_config.json first and fall
// back to chat_template.jinja only when the former has no usable template —
// bos_token still only ever comes from tokenizer_config.json, since the
// standalone file carries no metadata of its own.
//
// Missing files / missing or empty "chat_template" field / malformed JSON
// are all treated as "no Jinja template available" — GenieOrchestrator has
// no other way to build a prompt for this model, so every generation
// request against it will fail with a clear error once that happens (see
// GenieOrchestrator::buildContextPrompt()). Failures here are only logged,
// not propagated, so bundle scanning itself still succeeds and other models
// are unaffected.
// ─────────────────────────────────────────────────────────────────────────────
void loadJinjaChatTemplate(ModelConfig& config, const std::string& bundle_path) {
    const std::string tok_cfg_path = bundle_path + "/tokenizer_config.json";
    const std::string standalone_path = bundle_path + "/chat_template.jinja";

    std::string tmpl;
    std::string bos_token;

    if (fs::exists(tok_cfg_path)) {
        try {
            std::ifstream f(tok_cfg_path);
            json tok_cfg = json::parse(f);
            tmpl = tok_cfg.value("chat_template", "");
            bos_token = tok_cfg.value("bos_token", "");
        } catch (const std::exception& e) {
            LOG_WARN("[ModelConfigManager] Failed to parse tokenizer_config.json in "
                     << bundle_path << ": " << e.what());
        }
    }

    if (tmpl.empty() && fs::exists(standalone_path)) {
        try {
            std::ifstream f(standalone_path);
            std::ostringstream ss;
            ss << f.rdbuf();
            tmpl = ss.str();
        } catch (const std::exception& e) {
            LOG_WARN("[ModelConfigManager] Failed to read chat_template.jinja in "
                     << bundle_path << ": " << e.what());
            tmpl.clear();
        }
    }

    if (!tmpl.empty()) {
        config.jinja_chat_template = std::move(tmpl);
        config.jinja_bos_token = std::move(bos_token);
    }
    // Leave jinja_chat_template empty — caller will fail requests for this
    // model with a clear error (no legacy path to fall back to).
}

bool isSafeRelativePath(const fs::path& path) {
    const fs::path normalized = path.lexically_normal();
    if (normalized.empty() || normalized.is_absolute() || normalized.has_root_name()) {
        return false;
    }

    const auto first = normalized.begin();
    return first == normalized.end() || *first != "..";
}

bool boolValueOrFalse(const json& object, const char* key) {
    if (!object.is_object() || !object.contains(key) || !object[key].is_boolean()) {
        return false;
    }
    return object[key].get<bool>();
}

#ifdef QAI_FORGE_BUILD_LLAMACPP
bool mmprojHasAudioEncoder(const std::string& mmproj_path) {
    if (mmproj_path.empty()) {
        return false;
    }
    std::optional<bool> has_audio =
        GgufMetadataReader::readBoolValue(mmproj_path, "clip.has_audio_encoder");
    return has_audio.value_or(false);
}
#endif

// Returns the {filename, spec} pair for the first model_files entry,
// accepting AI-Hub array shape or the legacy filename-keyed dict shape.
std::pair<std::string, json> firstModelFileEntry(const json& model_files) {
    if (model_files.is_array() && !model_files.empty()) {
        return {model_files.front().value("filename", ""), model_files.front()};
    }
    if (model_files.is_object() && !model_files.empty()) {
        return {model_files.begin().key(), model_files.begin().value()};
    }
    return {"", json()};
}

fs::path resolveBundleRelativePath(
    const std::string& relative_path,
    const std::string& bundle_path,
    const std::string& description) {
    const fs::path relative = fs::path(relative_path).lexically_normal();
    if (!isSafeRelativePath(relative)) {
        throw std::runtime_error(
            "Unsafe " + description + " path: " + relative_path);
    }
    return fs::path(bundle_path) / relative;
}

std::string remapBundleJsonPath(
    const std::string& source_path,
    const std::string& bundle_path,
    const std::string& processed_config_dir) {
    const fs::path source = fs::path(source_path).lexically_normal();
    const fs::path bundle = fs::path(bundle_path).lexically_normal();

    std::error_code ec;
    const fs::path relative = fs::relative(source, bundle, ec).lexically_normal();
    if (ec || !isSafeRelativePath(relative) ||
        source.extension() != ".json") {
        return source_path;
    }

    return (fs::path(processed_config_dir) / relative).string();
}

// Retains ownership of a discovery generation's on-disk directory. Erased
// (via shared_ptr refcounting inside ModelConfigHandle/current_generation_)
// only once no caller and no published models_ map reference it anymore.
struct DiscoveryGeneration {
    explicit DiscoveryGeneration(fs::path root_path)
        : root(std::move(root_path)) {}

    ~DiscoveryGeneration() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path root;
};

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Singleton
// ─────────────────────────────────────────────────────────────────────────────
ModelConfigManager& ModelConfigManager::getInstance() {
    static ModelConfigManager instance;
    return instance;
}

// ─────────────────────────────────────────────────────────────────────────────
// scanModelBundles — Entry point for bundle discovery
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::scanModelBundles() {
    // Read models directory from environment variable
    const char* env_dir = std::getenv("GENAI_MODELS_DIR");
    if (env_dir) models_dir_ = env_dir;

    std::unordered_map<std::string, ModelConfig> new_models;
    std::string new_default;
    bool discovery_failed = false;

    // Build this scan's output entirely under a fresh generation directory.
    // The previously published generation (models_/current_generation_) is
    // never touched until the very end of this function, after
    // discovery_failed has been checked — any resident runtime still
    // referencing the old generation via a ModelConfigHandle keeps that
    // generation's files alive regardless of what happens here.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path published_dir =
        fs::path(tmp_config_dir_) / ("generation-" + std::to_string(stamp));
    fs::create_directories(published_dir);

    if (!fs::exists(models_dir_)) {
        LOG_ERROR("[ModelConfigManager] Models directory not found: " << models_dir_);
        std::error_code ec;
        fs::remove_all(published_dir, ec);
        LOG_ERROR("[ModelConfigManager] Discovery aborted; previous generation remains active.");
        return;
    }

    // Walk the models directory recursively
    for (const auto& entry : fs::recursive_directory_iterator(models_dir_)) {
        if (!entry.is_directory()) continue;

        const std::string bundle_path = entry.path().string();
        const std::string bundle_name = entry.path().filename().string();

        // ── New format: metadata.json ──────────────────────────────────────
        if (fs::exists(bundle_path + "/metadata.json")) {
            try {
                const fs::path relative_bundle =
                    fs::relative(entry.path(), fs::path(models_dir_)).lexically_normal();
                if (!isSafeRelativePath(relative_bundle)) {
                    throw std::runtime_error(
                        "Unsafe bundle-relative path: " + relative_bundle.string());
                }
                std::string processed_dir = processBundle(
                    bundle_path, relative_bundle.string(), published_dir.string());

                std::ifstream f(processed_dir + "/metadata.json");
                json metadata = json::parse(f);

                std::string model_id = metadata.value("model_id", "");
                if (model_id.empty()) {
                    LOG_WARN("[ModelConfigManager] No model_id in metadata.json: " << bundle_name);
                    continue;
                }

                std::vector<ModelConfig> components = parseMetadataJson(metadata, bundle_path, processed_dir);
                // ID: "{model_id}-{runtime}-{precision}", or with a
                // "_{role}" suffix for a split component.
                std::string runtime_str = normalizeRuntime(metadata.value("runtime", "genie"));
                std::string precision_str = normalizePrecision(metadata.value("precision", "float"));
                for (auto& config : components) {
                    config.id = config.role.empty()
                        ? model_id + "-" + runtime_str + "-" + precision_str
                        : model_id + "_" + config.role + "-" + runtime_str + "-" + precision_str;

                    if (new_models.count(config.id)) {
                        LOG_WARN("[ModelConfigManager] Duplicate model id '" << config.id
                                 << "' — skipping bundle " << bundle_name
                                 << " (already loaded from a previous bundle)");
                        continue;
                    }
                    const std::string full_model_id = config.id;  // capture BEFORE move
                    config.bundle_path = bundle_path;
                    new_models[full_model_id] = std::move(config);

                    if (new_default.empty()) new_default = full_model_id;
                    LOG_INFO("[ModelConfigManager] Loaded model: " << full_model_id
                             << " from " << bundle_name);
                }

            } catch (const std::exception& e) {
                discovery_failed = true;
                LOG_ERROR("[ModelConfigManager] Error processing bundle "
                          << bundle_name << ": " << e.what());
            }
        }
        // ── Legacy format: model_config.json ──────────────────────────────
        else if (fs::exists(bundle_path + "/model_config.json")) {
            try {
                const fs::path relative_bundle =
                    fs::relative(entry.path(), fs::path(models_dir_)).lexically_normal();
                if (!isSafeRelativePath(relative_bundle)) {
                    throw std::runtime_error(
                        "Unsafe bundle-relative path: " + relative_bundle.string());
                }
                std::string processed_dir = processBundle(
                    bundle_path, relative_bundle.string(), published_dir.string());

                std::ifstream f(processed_dir + "/model_config.json");
                json model_config_data = json::parse(f);

                for (const auto& [model_id, model_info] : model_config_data.value("models", json::object()).items()) {
                    ModelConfig config;
                    config.id = model_id;
                    config.display_name = model_info.value("display_name", model_id);
                    config.context_size = model_info.value("max_tokens", 4096);
                    config.supports_streaming = model_info.value("supports_streaming", true);
                    config.supports_vision = model_info.value("supports_vision", false);
                    config.supports_audio = boolValueOrFalse(model_info, "supports_audio");
                    config.max_audio_duration_ms = model_info.value(
                        "max_audio_duration_ms", 30000);
                    config.audio_positions_per_second = model_info.value(
                        "audio_positions_per_second", 25.0f);
                    config.image_positions_per_item = model_info.value(
                        "image_positions_per_item", 256);
                    config.memory_requirement_mb = model_info.value("memory_requirement_mb", 4096);

                    // Resolve config_file to the processed copy
                    std::string orig_config = model_info.value("config_file", "");
                    if (!orig_config.empty()) {
                        const fs::path relative =
                            fs::path(orig_config).lexically_normal();
                        if (!isSafeRelativePath(relative)) {
                            throw std::runtime_error(
                                "Unsafe legacy config path: " + orig_config);
                        }
                        config.config_file =
                            (fs::path(processed_dir) / relative).string();
                    }

                    if (new_models.count(model_id)) {
                        LOG_WARN("[ModelConfigManager] Duplicate model id '" << model_id
                                 << "' — skipping legacy entry in bundle " << bundle_name
                                 << " (already loaded from a previous bundle)");
                        continue;
                    }
                    config.bundle_path = bundle_path;
                    new_models[model_id] = std::move(config);
                    if (new_default.empty()) new_default = model_id;
                    LOG_INFO("[ModelConfigManager] Loaded legacy model: " << model_id);
                }

            } catch (const std::exception& e) {
                discovery_failed = true;
                LOG_ERROR("[ModelConfigManager] Error processing legacy bundle "
                          << bundle_name << ": " << e.what());
            }
        }
        // ── GenieX format: geniex.json manifest ────────────────────────────
        // Written by the GenieX SDK (libgeniex.so) after a `geniex pull`.
        // AI-Hub-sourced pulls also carry a metadata.json (handled above);
        // this branch covers HuggingFace/GGUF pulls that ship only geniex.json.
        else if (fs::exists(bundle_path + "/geniex.json")) {
            try {
                std::ifstream f(bundle_path + "/geniex.json");
                json manifest = json::parse(f);

                const fs::path relative_bundle =
                    fs::relative(entry.path(), fs::path(models_dir_)).lexically_normal();
                if (!isSafeRelativePath(relative_bundle)) {
                    throw std::runtime_error(
                        "Unsafe bundle-relative path: " + relative_bundle.string());
                }
                const std::string processed_dir = processBundle(
                    bundle_path, relative_bundle.string(), published_dir.string());

                auto configs = parseGenieXJson(manifest, bundle_path);
                for (auto& parsed : configs) {
                    if (!parsed.config_file.empty()) {
                        parsed.config_file = remapBundleJsonPath(
                            parsed.config_file, bundle_path, processed_dir);
                    }
                }
                for (auto& config : configs) {
                    if (config.id.empty()) {
                        LOG_WARN("[ModelConfigManager] Could not derive id from geniex.json: "
                                 << bundle_name);
                        continue;
                    }
                    std::string geniex_id = config.id;
                    if (new_models.count(geniex_id)) {
                        LOG_WARN("[ModelConfigManager] Duplicate model id '" << geniex_id
                                 << "' — skipping GenieX bundle " << bundle_name
                                 << " (already loaded from a previous bundle)");
                        continue;
                    }
                    config.bundle_path = bundle_path;
                    const std::string loaded_type = config.model_type;
                    const std::string loaded_runtime = config.runtime;
                    const std::string loaded_file = config.config_file;
                    new_models[geniex_id] = std::move(config);
                    if (new_default.empty()) new_default = geniex_id;
                    LOG_INFO("[ModelConfigManager] Loaded GenieX model: id='"
                             << geniex_id << "' type='" << loaded_type
                             << "' runtime='" << loaded_runtime
                             << "' config='" << loaded_file
                             << "' bundle='" << bundle_name << "'");
                }

            } catch (const std::exception& e) {
                discovery_failed = true;
                LOG_ERROR("[ModelConfigManager] Error processing GenieX bundle "
                          << bundle_name << ": " << e.what());
            }
        }
        // ── HF direct download: hf_manifest.json (geniex.json-compatible) ────
        // Written by HfDirectClient for repos with .task/.tflite/.litertlm files
        // that GenieX SDK cannot handle. Schema is identical to geniex.json so
        // parseGenieXJson can be reused directly.
        else if (fs::exists(bundle_path + "/hf_manifest.json")) {
            try {
                std::ifstream f(bundle_path + "/hf_manifest.json");
                json manifest = json::parse(f);

                const fs::path relative_bundle =
                    fs::relative(entry.path(), fs::path(models_dir_)).lexically_normal();
                if (!isSafeRelativePath(relative_bundle)) {
                    throw std::runtime_error(
                        "Unsafe bundle-relative path: " + relative_bundle.string());
                }
                const std::string processed_dir = processBundle(
                    bundle_path, relative_bundle.string(), published_dir.string());

                auto configs = parseGenieXJson(manifest, bundle_path);
                for (auto& parsed : configs) {
                    if (!parsed.config_file.empty()) {
                        parsed.config_file = remapBundleJsonPath(
                            parsed.config_file, bundle_path, processed_dir);
                    }
                }
                for (auto& config : configs) {
                    if (config.id.empty()) {
                        LOG_WARN("[ModelConfigManager] Could not derive id from hf_manifest.json: "
                                 << bundle_name);
                        continue;
                    }
                    std::string hf_id = config.id;
                    if (new_models.count(hf_id)) {
                        LOG_WARN("[ModelConfigManager] Duplicate model id '" << hf_id
                                 << "' — skipping HF bundle " << bundle_name
                                 << " (already loaded from a previous bundle)");
                        continue;
                    }
                    config.bundle_path = bundle_path;
                    const std::string loaded_type = config.model_type;
                    const std::string loaded_runtime = config.runtime;
                    const std::string loaded_file = config.config_file;
                    new_models[hf_id] = std::move(config);
                    if (new_default.empty()) new_default = hf_id;
                    LOG_INFO("[ModelConfigManager] Loaded HF direct model: id='"
                             << hf_id << "' type='" << loaded_type
                             << "' runtime='" << loaded_runtime
                             << "' config='" << loaded_file
                             << "' bundle='" << bundle_name << "'");
                }

            } catch (const std::exception& e) {
                discovery_failed = true;
                LOG_ERROR("[ModelConfigManager] Error processing HF bundle "
                          << bundle_name << ": " << e.what());
            }
        }
    }

    // ── LiteRT-LM: discover bare .litertlm files ──────────────────────────────
    // .litertlm bundles don't ship with metadata.json — the model metadata
    // (Jinja template, context length, tool call delimiters) is embedded inside
    // the binary and extracted by the worker at load time via the METADATA IPC
    // event. We auto-generate a ModelConfig for each .litertlm file found.
    //
    // Discovery rules:
    //   - Scans models_dir_ recursively for files with extension ".litertlm"
    //   - Model ID: "{stem}-litert_lm"  (e.g. "gemma3-4b-it-litert_lm")
    //   - Skips files whose model_id was already registered via metadata.json
    //   - context_size defaults to 4096; actual value comes from the METADATA
    //     IPC event sent by the worker after loading the model file
    for (const auto& entry : fs::recursive_directory_iterator(models_dir_)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".litertlm") continue;

        const std::string file_path = entry.path().string();
        const std::string stem      = entry.path().stem().string();
        const std::string model_id  = stem + "-litert_lm";

        // Skip if already registered (e.g. via metadata.json in the same directory)
        if (new_models.count(model_id)) {
            LOG_DEBUG("[ModelConfigManager] Skipping .litertlm auto-discovery for '"
                      << model_id << "' — already registered via metadata.json");
            continue;
        }

        // Skip if the parent directory has a manifest file (geniex.json or
        // hf_manifest.json) — the bundle was already registered by an earlier
        // scan branch with a different (canonical) model id.
        {
            fs::path parent = entry.path().parent_path();
            if (fs::exists(parent / "geniex.json") || fs::exists(parent / "hf_manifest.json")) {
                LOG_DEBUG("[ModelConfigManager] Skipping .litertlm auto-discovery for '"
                          << model_id << "' — parent directory has a manifest");
                continue;
            }
        }

        try {
            ModelConfig config;
            config.id                  = model_id;
            config.display_name        = stem;
            config.runtime             = "litert_lm";
            config.model_type          = "generative";
            config.config_file         = file_path;
            config.context_size        = 4096;  // actual value from METADATA IPC event
            config.supports_streaming  = true;
            config.supports_vision     = false;
            // No vocab reader exists yet for .litertlm — see the .gguf
            // block below for the adapter-driven + vocab-verified pattern.
            config.supports_thinking   = false;
            config.thinking_start_tag  = "<think>";
            config.thinking_end_tag    = "</think>";

            // Estimate memory from file size (×1.25 for runtime overhead)
            std::error_code ec;
            uintmax_t file_bytes = fs::file_size(entry.path(), ec);
            config.memory_requirement_mb = (!ec && file_bytes > 0)
                ? static_cast<int>(static_cast<double>(file_bytes) / (1024.0 * 1024.0) * 1.25)
                : 4096;

            config.bundle_path = entry.path().parent_path().string();
            new_models[model_id] = std::move(config);
            if (new_default.empty()) new_default = model_id;

            LOG_INFO("[ModelConfigManager] Auto-discovered LiteRT-LM model: "
                     << model_id << " -> " << file_path);

        } catch (const std::exception& e) {
            discovery_failed = true;
            LOG_ERROR("[ModelConfigManager] Error auto-discovering .litertlm file "
                      << file_path << ": " << e.what());
        }
    }

    // ── llama.cpp: discover bare .gguf files ──────────────────────────────────
    // .gguf files contain embedded metadata (chat template, context length) in
    // their file header. GgufMetadataReader extracts this without loading weights.
    //
    // Discovery rules:
    //   - Scans models_dir_ recursively for files with extension ".gguf"
    //   - Model ID: "{stem}-llamacpp"  (e.g. "llama-3-8b-instruct-q4_0-llamacpp")
    //   - Skips files whose model_id was already registered via metadata.json
    //   - context_size and chat_template extracted from GGUF header
#ifdef QAI_FORGE_BUILD_LLAMACPP
    // Pre-pass: pair each directory with the sibling .gguf whose filename
    // contains "mmproj" (case-insensitive) — the naming convention used by
    // llama.cpp's own --mmproj CLI flag and the community GGUF repos that
    // ship vision projectors alongside the main model (e.g.
    // "mmproj-model-f16.gguf"). No new manifest format needed.
    std::unordered_map<std::string, std::string> mmproj_by_dir;
    std::set<std::string> ambiguous_mmproj_dirs;
    for (const auto& entry : fs::recursive_directory_iterator(models_dir_)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".gguf") continue;

        std::string filename_lower = entry.path().filename().string();
        std::transform(filename_lower.begin(), filename_lower.end(), filename_lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (filename_lower.find("mmproj") != std::string::npos) {
            const auto directory = entry.path().parent_path().string();

            if (!mmproj_by_dir.emplace(directory, entry.path().string()).second) {
                ambiguous_mmproj_dirs.insert(directory);
            }
        }
    }

    for (const auto& entry : fs::recursive_directory_iterator(models_dir_)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".gguf") continue;

        // Skip .gguf files whose parent directory already has a geniex.json or
        // metadata.json manifest — those bundles are registered by a higher-priority
        // branch and the individual .gguf files (including mmproj) must not be
        // registered again as separate models.
        const fs::path parent = entry.path().parent_path();
        if (fs::exists(parent / "geniex.json") || fs::exists(parent / "metadata.json")) {
            LOG_DEBUG("[ModelConfigManager] Skipping .gguf auto-discovery for '"
                      << entry.path().filename().string()
                      << "' — parent directory has a manifest (geniex.json/metadata.json)");
            continue;
        }

        // Skip mmproj projector files themselves — they are paired to a
        // sibling main model (see mmproj_by_dir above), not registered as a
        // standalone model.
        std::string filename_lower = entry.path().filename().string();
        std::transform(filename_lower.begin(), filename_lower.end(), filename_lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (filename_lower.find("mmproj") != std::string::npos) {
            LOG_DEBUG("[ModelConfigManager] Skipping .gguf auto-discovery for '"
                      << entry.path().filename().string()
                      << "' — mmproj vision projector, paired to sibling model(s) instead");
            continue;
        }

        const std::string file_path = entry.path().string();
        const std::string stem      = entry.path().stem().string();
        const std::string model_id  = stem + "-llamacpp";

        // Skip if already registered (e.g. via metadata.json in the same directory)
        if (new_models.count(model_id)) {
            LOG_DEBUG("[ModelConfigManager] Skipping .gguf auto-discovery for '"
                      << model_id << "' — already registered via metadata.json");
            continue;
        }

        try {
            auto meta = GgufMetadataReader::readMetadata(file_path);

            const bool is_decision = meta.isValid && !meta.decisionType.empty();

            ModelConfig config;
            config.id                  = model_id;
            config.display_name        = stem;
            config.runtime             = "llamacpp";

            // Embedding-focused GGUFs identify that role in
            // general.architecture (for example, "gemma-embedding").
            // Preserve the conservative generative fallback for unknown,
            // invalid, and ordinary language-model architectures.
            std::string architecture = meta.architecture;
            std::transform(
                architecture.begin(), architecture.end(),
                architecture.begin(),
                [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
            const bool is_embedding =
                architecture.find("embedding") != std::string::npos;
            config.model_type =
                is_decision ? "decision" : (is_embedding ? "embedding" : "generative");

            config.decision_type = is_decision ? meta.decisionType : "";
            config.config_file         = file_path;
            config.context_size        = meta.isValid ? meta.contextLength : 4096;

            // Apply context capping from environment
            const char* cap_env_gguf = std::getenv("GENAI_CONTEXT_CAPPING");
            if (cap_env_gguf) {
                try {
                    int cap = std::stoi(cap_env_gguf);
                    if (cap != -1) {
                        config.context_size = std::min(config.context_size, cap);
                    }
                } catch (...) {}
            }

            // Decision and embedding models do not stream tokens.
            config.supports_streaming = !is_decision && !is_embedding;
            config.supports_thinking   = false;
            config.thinking_start_tag  = "<think>";
            config.thinking_end_tag    = "</think>";
            {
                const auto& adapter = ModelAdapterFactory::getAdapter(model_id);
                for (const auto& candidate : adapter.thinkingTagCandidates()) {
                    if (!candidate.start_tag.empty() &&
                        GgufMetadataReader::hasVocabToken(
                            file_path, candidate.start_tag)) {
                        config.supports_thinking  = true;
                        config.thinking_start_tag = candidate.start_tag;
                        config.thinking_end_tag   = candidate.end_tag;
                        LOG_INFO("[ModelConfigManager] Verified thinking tag '"
                                 << candidate.start_tag << "' in GGUF vocab for "
                                 << model_id);
                        break;
                    }
                }
            }

            // Pair with a sibling mmproj projector, if one was found in the
            // pre-pass above, and mark the model vision-capable.
            auto mmproj_it = mmproj_by_dir.find(entry.path().parent_path().string());
            const bool unique_projector =
                mmproj_it != mmproj_by_dir.end() &&
                ambiguous_mmproj_dirs.count(entry.path().parent_path().string()) == 0;

            if (unique_projector && !is_embedding) {
                config.mmproj_path     = mmproj_it->second;
                config.supports_vision = true;
                config.supports_audio  = mmprojHasAudioEncoder(config.mmproj_path);
            } else {
                config.supports_vision = false;
                config.supports_audio  = false;
            }

            // Chat vision capability and joint embedding capability are separate.
            // Only EmbeddingGemma 2 supports this embedding path; the original
            // gemma-embedding/300M remains text-only even beside a projector.
            // A matching projector is still required; MTMD validates its tensors
            // when loading. Never infer embedding capability from a filename.
            if (meta.isValid && architecture == "gemma-embedding2" && unique_projector) {
                const auto projector_meta =
                    GgufMetadataReader::readMetadata(mmproj_it->second);

                if (projector_meta.isValid && projector_meta.architecture == "clip") {
                    config.mmproj_path = mmproj_it->second;
                    config.supports_vision = true;
                    config.supports_multimodal_embedding = true;
                    config.embedding_dimensions = 768;
                    config.pooling_type = "mean";
                    config.normalize_embeddings = true;
                    LOG_INFO("[ModelConfigManager] Enabled joint embeddings for '"
                             << model_id << "' with projector '" << config.mmproj_path << "'");
                } else {
                    LOG_WARN("[ModelConfigManager] Invalid embedding projector for '"
                             << model_id << "'; joint embeddings remain disabled");
                }
            }

            if (ambiguous_mmproj_dirs.count(entry.path().parent_path().string())) {
                LOG_WARN("[ModelConfigManager] Multiple sibling projectors for '"
                         << model_id << "'; use metadata.json to select a matching mmproj");
            }

            // Store Jinja template from GGUF header
            if (meta.isValid && !meta.chatTemplate.empty()) {
                config.chat_template["jinja_template"] = meta.chatTemplate;
            }

            // Estimate memory from file size (×1.25 for runtime overhead)
            std::error_code ec;
            uintmax_t file_bytes = fs::file_size(entry.path(), ec);
            config.memory_requirement_mb = (!ec && file_bytes > 0)
                ? static_cast<int>(static_cast<double>(file_bytes) / (1024.0 * 1024.0) * 1.25)
                : 4096;

            config.bundle_path = entry.path().parent_path().string();
            const int loaded_context_size = config.context_size;
            const std::string loaded_model_type = config.model_type;
            new_models[model_id] = std::move(config);
            if (new_default.empty()) new_default = model_id;

            LOG_INFO("[ModelConfigManager] Auto-discovered llama.cpp model: id='"
                     << model_id << "' type='" << loaded_model_type
                     << "' runtime='llamacpp'"
                     << " architecture='" << architecture
                     << "' config='" << file_path
                     << "' ctx=" << loaded_context_size);

        } catch (const std::exception& e) {
            discovery_failed = true;
            LOG_ERROR("[ModelConfigManager] Error auto-discovering .gguf file "
                      << file_path << ": " << e.what());
        }
    }
#endif // QAI_FORGE_BUILD_LLAMACPP

    if (discovery_failed) {
        std::error_code ec;
        fs::remove_all(published_dir, ec);
        LOG_ERROR("[ModelConfigManager] Discovery failed; previous generation remains active.");
        return;
    }

    // No rename/path-rewrite step needed: every ModelConfig was already
    // built against published_dir (the final path) from the start, so every
    // baked-in path is already correct.
    auto generation = std::make_shared<DiscoveryGeneration>(published_dir);
    std::unordered_map<std::string, std::shared_ptr<const ModelConfig>> published_models;
    published_models.reserve(new_models.size());
    for (auto& [id, config] : new_models) {
        published_models.emplace(
            id, std::make_shared<const ModelConfig>(std::move(config)));
    }

    {
        std::unique_lock lock(mutex_);
        models_ = std::move(published_models);
        default_model_id_ = new_default;
        current_generation_ = generation;
    }
    restoreObservedMemory();
    LOG_INFO("[ModelConfigManager] Scan complete. " << models_.size()
             << " model(s) loaded in " << published_dir);
}

// ─────────────────────────────────────────────────────────────────────────────
// processBundle — Copy and patch JSON configs into the generation dir
// ─────────────────────────────────────────────────────────────────────────────
std::string ModelConfigManager::processBundle(const std::string& bundle_path,
                                              const std::string& bundle_relative_path,
                                              const std::string& generation_dir) {
    const fs::path relative_bundle =
        fs::path(bundle_relative_path).lexically_normal();
    if (!isSafeRelativePath(relative_bundle)) {
        throw std::runtime_error(
            "Unsafe bundle-relative path: " + bundle_relative_path);
    }

    fs::path output_dir = fs::path(generation_dir) / relative_bundle;
    fs::create_directories(output_dir);
    const std::string bundle_name = fs::path(bundle_path).filename().string();

    // Determine LLM config filename from metadata.json (for key normalization)
    std::string llm_config_filename;
    if (fs::exists(bundle_path + "/metadata.json")) {
        try {
            std::ifstream f(bundle_path + "/metadata.json");
            json meta = json::parse(f);
            auto genie = meta.value("genie", json::object());
            if (!genie.value("supports_vision", false)) {
                auto nodes = genie.value("pipeline", json::object()).value("nodes", json::object());
                llm_config_filename = nodes.value("textGenerator", "");
            }
        } catch (...) {}
    }

    // Process every JSON file while preserving its bundle-relative path.
    // This prevents files such as subdir-a/config.json and
    // subdir-b/config.json from colliding in the generated tree.
    for (const auto& entry :
         fs::recursive_directory_iterator(bundle_path)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") {
            continue;
        }

        const fs::path relative_file =
            fs::relative(entry.path(), fs::path(bundle_path)).lexically_normal();
        if (!isSafeRelativePath(relative_file)) {
            throw std::runtime_error(
                "Unsafe bundle JSON relative path: " + entry.path().string());
        }
        const std::string filename = relative_file.filename().string();

        // Never copy tokenizer assets — always reference the originals.
        if (filename == "tokenizer.json" || filename == "vocab.json") {
            continue;
        }

        json data;
        try {
            std::ifstream f(entry.path());
            data = json::parse(f);
        } catch (...) {
            throw std::runtime_error(
                "Failed to parse bundle JSON: " + entry.path().string());
        }

        // Normalize only the configured root-level LLM dialog file.
        if (!llm_config_filename.empty() &&
            relative_file == fs::path(llm_config_filename) &&
            !data.contains("dialog") && data.size() == 1) {
            std::string old_key = data.begin().key();
            data["dialog"] = data[old_key];
            data.erase(old_key);
            LOG_DEBUG("[ModelConfigManager] Normalized root key '" << old_key
                      << "' -> 'dialog' in " << bundle_name << "/"
                      << relative_file.string());
        }

        patchDialogSamplerConfig(data, bundle_name, relative_file.string());
        applyContextCapping(data, bundle_name, relative_file.string());
        patchHtpPollingConfig(data, bundle_name, relative_file.string());
        patchPositionalEncodingConfig(data, bundle_name, relative_file.string());

        data = rewritePaths(data, bundle_path, output_dir.string());

        const fs::path destination = output_dir / relative_file;
        fs::create_directories(destination.parent_path());
        std::ofstream out(destination);
        if (!out) {
            throw std::runtime_error(
                "Failed to write processed config: " + destination.string());
        }
        out << data.dump(4);
    }

    return output_dir.string();
}

// ─────────────────────────────────────────────────────────────────────────────
// parseMetadataJson — Build a ModelConfig from metadata.json
// ─────────────────────────────────────────────────────────────────────────────
std::vector<ModelConfig> ModelConfigManager::parseMetadataJson(const json& metadata, const std::string& bundle_path,
                                                   const std::string& processed_config_dir) {
    ModelConfig config;
    config.display_name = metadata.value("model_name", metadata.value("model_id", "Unknown"));

    auto genie = metadata.value("genie", json::object());
    config.supports_vision = genie.value("supports_vision", false);
    config.supports_audio = boolValueOrFalse(genie, "supports_audio");
    config.max_audio_duration_ms = genie.value(
        "max_audio_duration_ms", 30000);
    config.audio_positions_per_second = genie.value(
        "audio_positions_per_second", 25.0f);
    config.image_positions_per_item = genie.value(
        "image_positions_per_item", 256);
    config.supports_streaming = genie.value("supports_streaming", true);

    auto context_lengths = genie.value("context_lengths", json::array({4096}));
    config.context_size = context_lengths.empty() ? 4096 : context_lengths.back().get<int>();

    // Apply context capping from environment
    const char* cap_env = std::getenv("GENAI_CONTEXT_CAPPING");
    if (cap_env) {
        try {
            int cap = std::stoi(cap_env);
            if (cap != -1) {
                config.context_size = std::min(config.context_size, cap);
            }
        } catch (...) {}
    }

    // ── Model type ────────────────────────────────────────────────────────────
    // Read from metadata.json "model_type" field. Older/AI-Hub-published
    // bundles have no such field — infer it from "runtime" instead of
    // defaulting to "generative", so predictive backends (QNN/SNPE/LiteRT)
    // aren't misrouted to the GenerativeOrchestrator. Falls back to
    // "generative" only when runtime itself doesn't match a known predictive
    // spelling (covers "genie", "litert_lm", "onnxrt", etc).
    config.runtime = normalizeRuntime(metadata.value("runtime", "genie"));
    if (metadata.contains("model_type")) {
        config.model_type = metadata.value("model_type", "generative");
    } else {
        static const std::set<std::string> predictive_runtimes = {
            "qnn", "qnn_context_binary",
            "snpe", "qnn_dlc",
            "litert", "tflite",
        };
        config.model_type = predictive_runtimes.count(config.runtime) ? "predictive" : "generative";
    }

    static const std::set<std::string> supported_model_types = {
        "generative", "predictive", "embedding",
    };
    if (supported_model_types.count(config.model_type) == 0) {
        throw std::runtime_error("Unsupported model_type: " + config.model_type);
    }

    const auto embedding = metadata.value("embedding", json::object());
    config.embedding_dimensions = embedding.value(
        "dimensions", metadata.value("embedding_dimensions", 0));
    config.pooling_type = embedding.value(
        "pooling_type", metadata.value("pooling_type", "mean"));
    config.normalize_embeddings = embedding.value(
        "normalize", metadata.value("normalize_embeddings", true));
    config.supports_multimodal_embedding = embedding.value(
        "supports_multimodal",
        metadata.value("supports_multimodal_embedding", false));

    static const std::set<std::string> supported_pooling_types = {
        "model", "mean", "cls", "last",
    };
    if (supported_pooling_types.count(config.pooling_type) == 0) {
        throw std::runtime_error(
            "Unsupported embedding pooling_type: " + config.pooling_type);
    }
    if (config.embedding_dimensions < 0) {
        throw std::runtime_error("embedding dimensions cannot be negative");
    }

    auto pipeline_nodes = genie.value("pipeline", json::object()).value("nodes", json::object());

    // generateVlmGenieConfig() below only copies whichever of these three keys
    // happen to be present (no error if some are missing), but vlm-engine.cpp's
    // VlmEngine constructor requires all three via nodes.at(...) — a bundle that
    // declares genie.supports_vision=true without a complete genie.pipeline.nodes
    // would otherwise pass metadata parsing and only fail later, inside the VLM
    // worker subprocess, with a confusing "key 'imageEncoder' not found" error far
    // from this root cause. Demote to text-only instead, consistent with this
    // file's and GenieOrchestrator's existing pattern of warning + falling back
    // rather than hard-failing on incomplete/malformed bundle metadata.
    if (config.supports_vision) {
        static const char* kRequiredVlmNodes[] = {"imageEncoder", "lutEncoder", "textGenerator"};
        bool pipeline_complete = true;
        for (const char* key : kRequiredVlmNodes) {
            if (!pipeline_nodes.contains(key)) { pipeline_complete = false; break; }
        }
        if (!pipeline_complete) {
            LOG_WARN("[ModelConfigManager] Bundle at " << bundle_path
                     << " declares genie.supports_vision=true but genie.pipeline.nodes "
                        "is missing one or more of imageEncoder/lutEncoder/textGenerator "
                        "— disabling vision and loading as text-only.");
            config.supports_vision = false;
        }
    }

    if (config.supports_vision) {
        patchVlmImageEncoderVisionParam(metadata, pipeline_nodes, bundle_path, processed_config_dir);
    }

    if (config.runtime == "embeddingllamacpp" && config.model_type != "embedding") {
        throw std::runtime_error("embeddingllamacpp runtime requires model_type embedding");
    }

    if (config.model_type == "embedding") {
        const bool llama_embedding =
            config.runtime == "llamacpp" || config.runtime == "embeddingllamacpp";
        const auto model_files =
            metadata.value("model_files", json::object());
        const fs::path bundle_root = fs::weakly_canonical(bundle_path);

        if (config.supports_multimodal_embedding) {
            const auto projector = embedding.value("mmproj", std::string{});

            if (!llama_embedding || projector.empty() ||
                config.embedding_dimensions != 768 || !config.normalize_embeddings ||
                config.pooling_type != "mean") {
                throw std::runtime_error(
                    "Multimodal embeddings require llama.cpp, mmproj, "
                    "768 dimensions, mean pooling and normalization");
            }

            const auto candidate = fs::weakly_canonical(bundle_root / projector);
            const auto relative = candidate.lexically_relative(bundle_root);

            if (relative.empty() ||
                *relative.begin() == fs::path("..") ||
                candidate.extension() != ".gguf" ||
                !fs::is_regular_file(candidate)) {
                throw std::runtime_error("Embedding projector must be a GGUF inside the model bundle");
            }

            config.mmproj_path = candidate.string();
        }

        for (const auto& [model_file, _] : model_files.items()) {
            const fs::path candidate =
                fs::weakly_canonical(bundle_root / model_file);
            const auto relative = candidate.lexically_relative(bundle_root);
            const bool inside_bundle =
                !relative.empty() &&
                *relative.begin() != fs::path("..");

            if (llama_embedding &&
                inside_bundle &&
                candidate.string() != config.mmproj_path &&
                candidate.extension() == ".gguf" &&
                fs::is_regular_file(candidate)) {
                config.config_file = candidate.string();
                break;
            }
        }
        if (llama_embedding && config.config_file.empty()) {
            const fs::path manifest_path =
                fs::path(bundle_path) / "geniex.json";
            if (fs::is_regular_file(manifest_path)) {
                std::ifstream stream(manifest_path);
                const json manifest = json::parse(stream);
                const auto files =
                    manifest.value("ModelFile", json::object());
                for (const auto& [_, value] : files.items()) {
                    if (!value.value("Downloaded", false)) continue;
                    const fs::path candidate = fs::weakly_canonical(
                        bundle_root / value.value("Name", ""));
                    const auto relative =
                        candidate.lexically_relative(bundle_root);
                    const bool inside_bundle =
                        !relative.empty() &&
                        *relative.begin() != fs::path("..");
                    if (inside_bundle &&
                        candidate.string() != config.mmproj_path &&
                        candidate.extension() == ".gguf" &&
                        fs::is_regular_file(candidate)) {
                        config.config_file = candidate.string();
                        break;
                    }
                }
            }
        }
        if (llama_embedding && config.config_file.empty()) {
            throw std::runtime_error(
                "llama.cpp embedding bundle has no GGUF model file");
        }
    }
    else if (config.model_type == "predictive") {
        const auto model_files = metadata.value("model_files", json::object());
        const auto [model_file, _] = firstModelFileEntry(model_files);
        if (!model_file.empty()) {
            config.config_file = resolveBundleRelativePath(
                model_file, bundle_path, "model file").string();
        }
    }
    else if (config.runtime == "litert_lm") {
        // The config_file points to the .litertlm model bundle file.
        // Look for a .litertlm file in the bundle directory.
        auto model_files = metadata.value("model_files", json::object());
        if (!model_files.empty()) {
            // Use the first model file listed in metadata.json
            std::string model_file = model_files.begin().key();
            config.config_file = resolveBundleRelativePath(
                model_file, bundle_path, "LiteRT-LM model file").string();
        } else {
            // Scan the bundle directory for a .litertlm file
            for (const auto& entry : fs::directory_iterator(bundle_path)) {
                if (entry.path().extension() == ".litertlm") {
                    config.config_file = entry.path().string();
                    break;
                }
            }
        }
        LOG_DEBUG("[ModelConfigManager] LiteRT-LM model: " << config.config_file);
    }
    else if (config.supports_vision) {
        config.config_file = generateVlmGenieConfig(metadata, genie, pipeline_nodes, bundle_path, processed_config_dir);
    } else {
        std::string text_gen = pipeline_nodes.value("textGenerator", "");
        if (!text_gen.empty()) {
            fs::path text_gen_path(text_gen);
            if (text_gen_path.is_absolute()) {
                // rewritePaths() already resolved this to the processed copy.
                config.config_file = text_gen_path.lexically_normal().string();
            } else {
                const fs::path relative = text_gen_path.lexically_normal();
                if (isSafeRelativePath(relative)) {
                    config.config_file =
                        (fs::path(processed_config_dir) / relative).string();
                }
            }
        }
        if (config.config_file.empty()) {
            std::string fallback = processed_config_dir + "/genie_config.json";
            if (fs::exists(fallback)) {
                config.config_file = fallback;
            }
        }
    }

    // sampler_config_file drives per-request sampler overrides (temperature/
    // top_p/top_k/penalties); without it they silently no-op. Prefer a
    // bundle-shipped sampler.json; otherwise synthesize one from the node's
    // own "sampler" baseline (dialog.sampler for LLM, text-generator.sampler
    // for VLM) so untouched fields match what the dialog was created with.
    if (config.model_type != "predictive" && config.runtime == "genie") {
        std::string sampler_fallback = processed_config_dir + "/sampler.json";
        if (fs::exists(sampler_fallback)) {
            config.sampler_config_file = sampler_fallback;
        } else {
            std::string sampler_source_file;
            if (config.supports_vision) {
                std::string text_gen = pipeline_nodes.value("textGenerator", "");
                if (!text_gen.empty()) {
                    const fs::path relative = fs::path(text_gen).lexically_normal();
                    if (isSafeRelativePath(relative)) {
                        sampler_source_file = (fs::path(processed_config_dir) / relative).string();
                    }
                }
            } else {
                sampler_source_file = config.config_file;
            }

            if (!sampler_source_file.empty() && fs::exists(sampler_source_file)) {
                try {
                    std::ifstream node_stream(sampler_source_file);
                    json node_json = json::parse(node_stream);
                    json sampler_section;
                    for (auto it = node_json.begin(); it != node_json.end(); ++it) {
                        if (it.value().is_object() && it.value().contains("sampler")) {
                            sampler_section = it.value()["sampler"];
                            break;
                        }
                    }
                    if (sampler_section.is_object() && !sampler_section.empty()) {
                        json generated_sampler = {{"sampler", sampler_section}};
                        std::string generated_path = processed_config_dir + "/generated_sampler.json";
                        std::ofstream out(generated_path);
                        out << generated_sampler.dump(2);
                        config.sampler_config_file = generated_path;
                        LOG_DEBUG("[ModelConfigManager] Generated sampler config from "
                                  << sampler_source_file << ": " << generated_path);
                    }
                } catch (...) {
                    // Leave sampler_config_file empty — same no-op fallback as today.
                }
            }
        }
    }

    // Continuous batching capacity: dialog.engine.batching.max-slots in the
    // processed genie_config.json, if present. Absent/unparseable → 1 (today's
    // single-slot behavior, unchanged).
    if (config.runtime == "genie" && !config.config_file.empty() && fs::exists(config.config_file)) {
        try {
            std::ifstream cfg_stream(config.config_file);
            json cfg_json = json::parse(cfg_stream);
            config.max_slots = cfg_json.value("dialog", json::object())
                                       .value("engine", json::object())
                                       .value("batching", json::object())
                                       .value("max-slots", 1);
            if (config.max_slots < 1) config.max_slots = 1;
            config.max_slots = std::min(config.max_slots,
                                        kMaxConfiguredGenieSlots);

            const auto engine = cfg_json.value("dialog", json::object()).value("engine", json::object());
            auto hasSharedEngine = [](const json& engine_config) {
                if (!engine_config.is_object()) return false;
                for (const char* backend : {"QnnHtp", "QnnGenAiTransformer", "QnnGpu"}) {
                    if (engine_config.contains("backend") && engine_config["backend"].is_object() &&
                        engine_config["backend"].contains(backend) &&
                        engine_config["backend"][backend].is_object() &&
                        engine_config["backend"][backend].value("shared-engine", false)) {
                        return true;
                    }
                }
                return false;
            };
            // Genie passes "batching" through unvalidated, so a typo is
            // silently ignored. Warn on keys the scheduler does not read.
            auto warnUnknownBatchingKeys = [&](const json& engine_config) {
                static const std::set<std::string> kKnownKeys{
                    "max-slots", "mixed-prefill-decode",
                    "prefill-chunk-size", "coalesce-window-us"};
                if (!engine_config.is_object() || !engine_config.contains("batching") ||
                    !engine_config["batching"].is_object()) {
                    return;
                }
                for (const auto& item : engine_config["batching"].items()) {
                    if (!kKnownKeys.count(item.key())) {
                        LOG_WARN("[ModelConfigManager] " << config.config_file
                                 << ": unknown engine.batching key '" << item.key()
                                 << "' (ignored by Genie)");
                    }
                }
            };
            if (engine.is_array()) {
                for (const auto& engine_config : engine) {
                    config.shared_engine = config.shared_engine || hasSharedEngine(engine_config);
                    warnUnknownBatchingKeys(engine_config);
                }
            } else {
                config.shared_engine = hasSharedEngine(engine);
                warnUnknownBatchingKeys(engine);
            }
        } catch (...) {
            config.max_slots = 1;
            config.shared_engine = false;
        }
    }

    // GenIE KV reuse is on unless the bundle's genie section sets kv_reuse=false.
    if (config.runtime == "genie") {
        config.kv_reuse = genie.value("kv_reuse", true);
    }

    config.memory_requirement_mb = calculateMemoryFromBinFiles(bundle_path, metadata.value("model_files", json::object()));
    config.chat_template = genie.value("chat_template", json::object());
    loadJinjaChatTemplate(config, bundle_path);

    if (genie.contains("vision_preprocessing") && !genie["vision_preprocessing"].is_null()) {
        config.vision_preprocessing = genie["vision_preprocessing"];
    }

    // ── Tensor Specs (for Predictive AI) ────────────────────────────────────
    // Primary source: input_specs / output_specs (flat array format).
    // Fallback: model_files.<filename>.inputs / outputs (dict-of-dicts format,
    //   where each key is the tensor name and the value holds shape/dtype).
    // Only the first model file's specs are used (single-model bundles).
    auto normalizeDtype = [](const std::string& dt) -> std::string {
        // Normalize lowercase dtype strings (e.g. "uint8") to OIP uppercase ("UINT8")
        std::string upper;
        for (char c : dt) upper += static_cast<char>(std::toupper(c));

        // Strip AI Hub's leaked "DTYPE_" enum prefix (e.g. "DTYPE_UINT8"),
        // mirroring stripRuntimeEnumPrefix/normalizePrecision for dtype.
        const std::string dtype_enum_prefix = "DTYPE_";
        if (upper.rfind(dtype_enum_prefix, 0) == 0) {
            upper.erase(0, dtype_enum_prefix.size());
        }

        // Some model bundles spell dtypes out in full (e.g. "FLOAT32") instead
        // of the KFServing v2 abbreviated form ("FP32") — canonicalize known
        // aliases so every consumer (OIP JSON, gRPC InferService, TensorDTOs)
        // sees a single valid dtype string.
        static const std::unordered_map<std::string, std::string> aliases = {
            {"FLOAT32", "FP32"},
            {"FLOAT16", "FP16"},
            {"FLOAT",   "FP32"},
        };
        auto it = aliases.find(upper);
        return it != aliases.end() ? it->second : upper;
    };

    // Reads quantization_parameters.{scale,zero_point} from a tensor-spec JSON
    // object (if present) into the given ModelTensorSpec. Defaults (1.0/0) are
    // left untouched for unquantized tensors.
    auto applyQuantParams = [](ModelTensorSpec& spec, const json& spec_json) {
        if (spec_json.contains("quantization_parameters") &&
            spec_json["quantization_parameters"].is_object()) {
            const auto& qp = spec_json["quantization_parameters"];
            spec.quant_scale      = qp.value("scale", 1.0f);
            spec.quant_zero_point = qp.value("zero_point", 0);
        }
    };

    // Builds one ModelTensorSpec; name comes from the dict key (legacy
    // shape) or is passed in from the entry's own "name" field (AI-Hub).
    auto makeTensorSpec = [&](const std::string& name, const json& tensor_info) {
        ModelTensorSpec spec;
        spec.name  = name;
        spec.dtype = normalizeDtype(tensor_info.value("dtype", "FP32"));
        if (tensor_info.contains("shape") && tensor_info["shape"].is_array()) {
            for (const auto& d : tensor_info["shape"])
                spec.shape.push_back(d.get<int64_t>());
        }
        applyQuantParams(spec, tensor_info);
        return spec;
    };

    if (metadata.contains("input_specs") && metadata["input_specs"].is_array()) {
        for (const auto& spec_json : metadata["input_specs"]) {
            ModelTensorSpec spec;
            spec.name  = spec_json.value("name", "");
            spec.dtype = normalizeDtype(spec_json.value("dtype", "FP32"));
            if (spec_json.contains("shape") && spec_json["shape"].is_array()) {
                for (const auto& d : spec_json["shape"])
                    spec.shape.push_back(d.get<int64_t>());
            }
            applyQuantParams(spec, spec_json);
            config.input_specs.push_back(spec);
        }
    } else if (metadata.contains("model_files")) {
        // Use the first model file entry (array or legacy dict shape).
        const auto [_, first_file] = firstModelFileEntry(metadata["model_files"]);
        if (first_file.contains("inputs")) {
            const auto& inputs = first_file["inputs"];
            if (inputs.is_array()) {
                // AI-Hub shape: each entry carries its own "name" field.
                for (const auto& t : inputs)
                    config.input_specs.push_back(makeTensorSpec(t.value("name", ""), t));
            } else if (inputs.is_object()) {
                for (const auto& [tensor_name, tensor_info] : inputs.items())
                    config.input_specs.push_back(makeTensorSpec(tensor_name, tensor_info));
            }
        }
    }

    if (metadata.contains("output_specs") && metadata["output_specs"].is_array()) {
        for (const auto& spec_json : metadata["output_specs"]) {
            ModelTensorSpec spec;
            spec.name  = spec_json.value("name", "");
            spec.dtype = normalizeDtype(spec_json.value("dtype", "FP32"));
            if (spec_json.contains("shape") && spec_json["shape"].is_array()) {
                for (const auto& d : spec_json["shape"])
                    spec.shape.push_back(d.get<int64_t>());
            }
            applyQuantParams(spec, spec_json);
            config.output_specs.push_back(spec);
        }
    } else if (metadata.contains("model_files")) {
        const auto [_, first_file] = firstModelFileEntry(metadata["model_files"]);
        if (first_file.contains("outputs")) {
            const auto& outputs = first_file["outputs"];
            if (outputs.is_array()) {
                for (const auto& t : outputs)
                    config.output_specs.push_back(makeTensorSpec(t.value("name", ""), t));
            } else if (outputs.is_object()) {
                for (const auto& [tensor_name, tensor_info] : outputs.items())
                    config.output_specs.push_back(makeTensorSpec(tensor_name, tensor_info));
            }
        }
    }

    // ── Detect reasoning model capabilities ──────────────────────────────────
    // The ONLY source of truth is the explicit genie.supports_thinking flag
    // in metadata.json. Name-based auto-detection is intentionally not used —
    // it is fragile and can silently activate thinking on models that don't
    // support it, or fail to activate it on models with unusual names.
    // Bundle authors must explicitly set supports_thinking: true.
    config.supports_thinking = genie.value("supports_thinking", false);

    // ── Parse thinking tags ───────────────────────────────────────────────────
    // Thinking tags describe model OUTPUT parsing (not input formatting).
    // They belong at the genie level, not in chat_template.
    //
    // Fallback resolution order:
    //   1. genie.thinking.start_tag / genie.thinking.end_tag  (preferred)
    //   2. genie.chat_template.thinking_start / thinking_end  (legacy)
    //   3. Hardcoded defaults "<think>" / "</think>"
    if (genie.contains("thinking") && genie["thinking"].is_object()) {
        config.thinking_start_tag = genie["thinking"].value("start_tag", "<think>");
        config.thinking_end_tag   = genie["thinking"].value("end_tag",   "</think>");
        LOG_DEBUG("[ModelConfigManager] Loaded thinking tags from genie.thinking for "
                  << metadata.value("model_id", "?")
                  << ": start='" << config.thinking_start_tag
                  << "' end='" << config.thinking_end_tag << "'");
    } else {
        // Legacy: some bundles may have put them in chat_template
        auto ct = genie.value("chat_template", json::object());
        config.thinking_start_tag = ct.value("thinking_start", "<think>");
        config.thinking_end_tag   = ct.value("thinking_end",   "</think>");
    }

    // Multi-file predictive bundle: split into one ModelConfig per file
    // instead of silently discarding every file but the first.
    if (config.model_type == "predictive") {
        const auto model_files = metadata.value("model_files", json::object());
        if (model_files.size() > 1) {
            const std::string parent_model_id = metadata.value("model_id", "");
            std::vector<ModelConfig> components;
            for (auto it = model_files.begin(); it != model_files.end(); ++it) {
                const std::string& filename = it.key();
                const json& file_spec = it.value();

                ModelConfig comp = config;  // shares every bundle-level field
                comp.parent = parent_model_id;
                comp.role = fs::path(filename).stem().string();
                comp.config_file = resolveBundleRelativePath(
                    filename, bundle_path, "model file").string();

                comp.input_specs.clear();
                comp.output_specs.clear();
                if (file_spec.contains("inputs") && file_spec["inputs"].is_object()) {
                    for (const auto& [tensor_name, tensor_info] : file_spec["inputs"].items()) {
                        ModelTensorSpec spec;
                        spec.name  = tensor_name;
                        spec.dtype = normalizeDtype(tensor_info.value("dtype", "FP32"));
                        if (tensor_info.contains("shape") && tensor_info["shape"].is_array()) {
                            for (const auto& d : tensor_info["shape"])
                                spec.shape.push_back(d.get<int64_t>());
                        }
                        applyQuantParams(spec, tensor_info);
                        comp.input_specs.push_back(spec);
                    }
                }
                if (file_spec.contains("outputs") && file_spec["outputs"].is_object()) {
                    for (const auto& [tensor_name, tensor_info] : file_spec["outputs"].items()) {
                        ModelTensorSpec spec;
                        spec.name  = tensor_name;
                        spec.dtype = normalizeDtype(tensor_info.value("dtype", "FP32"));
                        if (tensor_info.contains("shape") && tensor_info["shape"].is_array()) {
                            for (const auto& d : tensor_info["shape"])
                                spec.shape.push_back(d.get<int64_t>());
                        }
                        applyQuantParams(spec, tensor_info);
                        comp.output_specs.push_back(spec);
                    }
                }
                comp.memory_requirement_mb = calculateMemoryFromBinFiles(
                    bundle_path, json::object({{filename, file_spec}}));

                components.push_back(std::move(comp));
            }
            return components;
        }
    }

    return {config};
}

// ─────────────────────────────────────────────────────────────────────────────
// parseGenieXJson — Build a ModelConfig from a GenieX SDK manifest
//
// The geniex.json schema is written by the closed-source GenieX SDK. Its real
// keys are PascalCase (confirmed against an AI-Hub pull on-device):
//   {"Name":"qualcomm/Qwen3-4B-Instruct-2507","ModelName":"qwen3_4b_instruct_2507",
//    "ModelType":"llm","PluginId":"qairt","Precision":"W4A16",
//    "ModelFile":{...},"MMProjFile":{...},"ExtraFiles":[...]}
// We read the PascalCase keys first and keep snake_case fallbacks for forward
// compatibility. Note: AI-Hub pulls also ship metadata.json (handled by the
// earlier branch, which wins); this branch primarily serves HuggingFace/GGUF
// pulls that ship only geniex.json.
// ─────────────────────────────────────────────────────────────────────────────
std::vector<ModelConfig> ModelConfigManager::parseGenieXJson(const json& manifest,
                                                const std::string& bundle_path) {
    ModelConfig config;

    // ── Runtime / plugin id ───────────────────────────────────────────────────
    std::string runtime = manifest.value("PluginId",
                          manifest.value("plugin_id",
                          manifest.value("runtime", std::string("qairt"))));
    config.runtime = normalizeRuntime(runtime);

    // ── Model name / id ───────────────────────────────────────────────────────
    // Prefer ModelName (architecture id, already filesystem-friendly); fall back
    // to Name ("org/repo"), then the on-disk bundle directory name.
    std::string bundle_name = fs::path(bundle_path).filename().string();
    std::string model_id = manifest.value("ModelName",
                           manifest.value("model_name",
                           manifest.value("Name",
                           manifest.value("name", bundle_name))));
    // Name may be "org/repo"; keep only the leaf.
    if (auto slash = model_id.find_last_of('/'); slash != std::string::npos) {
        model_id = model_id.substr(slash + 1);
    }

    config.display_name = manifest.value("display_name", model_id);

    // Include precision in the id so different quantizations of the same model
    // get distinct entries (e.g. "Qwen3-VL-4B-Instruct-Q4_K_M-llamacpp").
    // Priority: geniex.json "Precision" field → ModelFile first key (quant name)
    // → empty (fall back to plain model_id-runtime).
    std::string precision = manifest.value("Precision",
                            manifest.value("precision", std::string("")));
    if (precision.empty()) {
        // GenieX SDK does not write Precision into geniex.json; derive it from the
        // ModelFile object whose key is the quantization name (e.g. "Q4_K_M").
        // Only pick a key whose file is actually downloaded and present on disk.
        auto model_file = manifest.value("ModelFile", json::object());
        if (model_file.is_object() && !model_file.empty()) {
            for (const auto& [k, v] : model_file.items()) {
                if (!v.value("Downloaded", false)) continue;
                std::string fname = v.value("Name", "");
                if (fname.empty()) continue;
                const fs::path candidate =
                    resolveBundleRelativePath(
                        fname, bundle_path, "manifest model file");
                if (fs::exists(candidate)) {
                    precision = k;
                    break;
                }
            }
        }
    }
    // Normalise to lowercase for consistent id formatting.
    for (auto& c : precision) c = static_cast<char>(std::tolower(c));
    if (!precision.empty()) {
        config.id = model_id + "-" + precision + "-" + runtime;
    } else {
        config.id = model_id + "-" + runtime;
    }

    // ── Modality ──────────────────────────────────────────────────────────────
    // ModelType is "llm"/"vlm" (string). Also honor an int form (0=LLM,1=VLM)
    // and a presence of a non-empty MMProjFile as a VLM signal.
    bool is_vlm = false;
    bool is_embedding = false;
    const char* mt_key = manifest.contains("ModelType") ? "ModelType"
                       : (manifest.contains("model_type") ? "model_type" : nullptr);
    if (mt_key) {
        const auto& mt = manifest[mt_key];
        if (mt.is_string()) {
            std::string s = mt.get<std::string>();
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            is_vlm = s == "vlm";
            is_embedding = s == "embedding";
        } else if (mt.is_number_integer()) {
            is_vlm = (mt.get<int>() == 1);  // geniex_ModelType: 0=LLM, 1=VLM
        }
    }
    // MMProjFile.Name non-empty ⇒ multimodal.
    bool has_mmproj = false;
    if (manifest.contains("MMProjFile") && manifest["MMProjFile"].is_object()) {
        std::string mmproj = manifest["MMProjFile"].value("Name", "");
        if (!mmproj.empty()) {
            is_vlm = true;
            has_mmproj = true;
        }
    }
    config.supports_vision = is_vlm;
    config.model_type = is_embedding ? "embedding" : "generative";
    config.supports_streaming = !is_embedding;

    // ClipNpu/FlashAttnType only apply to the mmproj context, so they
    // live under MMProjFile; GpuLayers/TensorSplit are main-model-level.
    if (has_mmproj) {
        const auto& mmproj_obj = manifest["MMProjFile"];
        if (mmproj_obj.contains("ClipNpu") && mmproj_obj["ClipNpu"].is_boolean()) {
            config.clip_npu = mmproj_obj["ClipNpu"].get<bool>();
        }
        config.flash_attn_type = mmproj_obj.value("FlashAttnType", std::string());
    }
    if (manifest.contains("GpuLayers") && manifest["GpuLayers"].is_number_integer()) {
        config.gpu_layers = manifest["GpuLayers"].get<int>();
    }
    if (manifest.contains("KvReuse") && manifest["KvReuse"].is_boolean()) {
        config.kv_reuse = manifest["KvReuse"].get<bool>();
    }
    if (manifest.contains("NSeqMax") && manifest["NSeqMax"].is_number_integer()) {
        config.n_seq_max = std::max(1, manifest["NSeqMax"].get<int>());
    }
    if (manifest.contains("TensorSplit") && manifest["TensorSplit"].is_array()) {
        for (const auto& v : manifest["TensorSplit"]) {
            if (v.is_number()) config.tensor_split.push_back(v.get<float>());
        }
    }

    if (config.runtime == "embeddingllamacpp" && !is_embedding) {
        throw std::runtime_error("embeddingllamacpp runtime requires ModelType embedding");
    }

    // ── Config / entry file ───────────────────────────────────────────────────
    // qairt bundles carry a Genie-style config. The manifest doesn't name it
    // directly, but ExtraFiles lists it; if genie_config.json exists in the
    // bundle, point at it so the backend can load it.
    fs::path genie_cfg = fs::path(bundle_path) / "genie_config.json";
    if (fs::exists(genie_cfg)) {
        config.config_file = genie_cfg.string();
    }

    // litert_lm bundles: use the first downloaded ModelFile (.task/.tflite/.litertlm)
    // as config_file. Each variant gets its own ModelConfig.
    if (config.config_file.empty() && config.runtime == "litert_lm") {
        auto model_file = manifest.value("ModelFile", json::object());
        if (model_file.is_object() && !model_file.empty()) {
            std::vector<ModelConfig> results;
            for (const auto& [quant_key, quant_val] : model_file.items()) {
                if (!quant_val.value("Downloaded", false)) continue;
                std::string fname = quant_val.value("Name", "");
                if (fname.empty()) continue;
                const fs::path model_path = resolveBundleRelativePath(
                    fname, bundle_path, "LiteRT-LM manifest model file");
                if (!fs::exists(model_path)) continue;

                ModelConfig cfg = config;
                std::string prec = quant_key;
                for (auto& c : prec) c = static_cast<char>(std::tolower(c));
                {
                    std::string base_model_id = manifest.value("ModelName",
                                               manifest.value("Name", std::string("")));
                    if (auto slash = base_model_id.find_last_of('/'); slash != std::string::npos)
                        base_model_id = base_model_id.substr(slash + 1);
                    cfg.id = base_model_id + "-" + prec + "-" + config.runtime;
                }
                cfg.config_file = model_path.string();
                results.push_back(std::move(cfg));
            }
            if (!results.empty()) return results;
        }
    }

    // Resolve the mmproj vision projector, if the manifest declares one, so it
    // can be attached to whichever ModelConfig(s) get returned below. Must be
    // resolved before the llama.cpp/litert_lm early returns, since those build
    // their own ModelConfig copies and would otherwise never see it.
    std::string mmproj_resolved;
    if (has_mmproj) {
        std::string mmproj = manifest["MMProjFile"].value("Name", "");
        const fs::path mmproj_full = resolveBundleRelativePath(
            mmproj, bundle_path, "MMProj file");
        if (fs::exists(mmproj_full)) {
            mmproj_resolved = mmproj_full.string();
        }
    }

    // llama_cpp bundles: each downloaded quantization in ModelFile becomes a
    // separate ModelConfig with its own id and config_file path.
#ifdef QAI_FORGE_BUILD_LLAMACPP
    if (config.config_file.empty() &&
        (config.runtime == "llamacpp" || config.runtime == "embeddingllamacpp")) {
        auto model_file = manifest.value("ModelFile", json::object());
        if (model_file.is_object() && !model_file.empty()) {
            std::vector<ModelConfig> results;
            for (const auto& [quant_key, quant_val] : model_file.items()) {
                if (!quant_val.value("Downloaded", false)) continue;
                std::string fname = quant_val.value("Name", "");
                if (fname.empty()) continue;
                const fs::path gguf_path = resolveBundleRelativePath(
                    fname, bundle_path, "llama.cpp manifest model file");
                if (!fs::exists(gguf_path)) continue;

                ModelConfig cfg = config;  // copy base config
                std::string prec = quant_key;
                for (auto& c : prec) c = static_cast<char>(std::tolower(c));
                {
                    std::string base_model_id = manifest.value("ModelName",
                                               manifest.value("Name", std::string("")));
                    if (auto slash = base_model_id.find_last_of('/'); slash != std::string::npos)
                        base_model_id = base_model_id.substr(slash + 1);
                    cfg.id = base_model_id + "-" + prec + "-" + config.runtime;
                }
                cfg.config_file = gguf_path.string();
                cfg.mmproj_path = mmproj_resolved;
                // geniex.json carries no context-length field of its own — read it
                // straight from the GGUF header, same as the bare-.gguf auto-discovery
                // path (above), instead of silently inheriting ModelConfig's 4096 default.
                auto meta = GgufMetadataReader::readMetadata(gguf_path.string());
                cfg.context_size = meta.isValid ? meta.contextLength : 4096;
                if (meta.isValid && !meta.decisionType.empty()) {
                    cfg.model_type = "decision";
                    cfg.decision_type = meta.decisionType;
                    cfg.supports_streaming = false;
                }
                const char* cap_env_genie = std::getenv("GENAI_CONTEXT_CAPPING");
                if (cap_env_genie) {
                    try {
                        int cap = std::stoi(cap_env_genie);
                        if (cap != -1) {
                            cfg.context_size = std::min(cfg.context_size, cap);
                        }
                    } catch (...) {}
                }

#ifdef QAI_FORGE_BUILD_LLAMACPP
                cfg.supports_audio = mmprojHasAudioEncoder(cfg.mmproj_path);
#endif
                // Same adapter-driven + vocab-verified thinking-tag
                // resolution as the bare-.gguf path above.
                {
                    const auto& adapter = ModelAdapterFactory::getAdapter(cfg.id);
                    for (const auto& candidate : adapter.thinkingTagCandidates()) {
                        if (!candidate.start_tag.empty() &&
                            GgufMetadataReader::hasVocabToken(
                                gguf_path.string(), candidate.start_tag)) {
                            cfg.supports_thinking  = true;
                            cfg.thinking_start_tag = candidate.start_tag;
                            cfg.thinking_end_tag   = candidate.end_tag;
                            break;
                        }
                    }
                }
                results.push_back(std::move(cfg));
            }
            if (!results.empty()) return results;
        }
    }
#endif // QAI_FORGE_BUILD_LLAMACPP

    config.mmproj_path = mmproj_resolved;
#ifdef QAI_FORGE_BUILD_LLAMACPP
    if (config.runtime == "llamacpp") {
        config.supports_audio = mmprojHasAudioEncoder(config.mmproj_path);
    }
#endif

    // GenieX/HF-manifest pulls don't carry the legacy prefix/suffix chat_template
    // object (this manifest format has no "genie.chat_template" field at all),
    // but may still ship a standard tokenizer_config.json alongside geniex.json/
    // hf_manifest.json — pick up its Jinja chat_template if present.
    loadJinjaChatTemplate(config, bundle_path);

    return {config};
}


std::string ModelConfigManager::generateVlmGenieConfig(const json& metadata, const json& genie,
                                                        const json& pipeline_nodes,
                                                        const std::string& bundle_path,
                                                        const std::string& processed_config_dir) {
    std::string model_name = metadata.value("model_name", "VLM");

    json pipeline_out = json::object();
    for (const auto& key : {"imageEncoder", "lutEncoder", "textGenerator"}) {
        if (pipeline_nodes.contains(key)) {
            pipeline_out[key] = pipeline_nodes[key];
        }
    }

    const std::set<std::string> DYNAMIC_TYPES = {
        "GENIE_NODE_IMAGE_ENCODER_IMAGE_INPUT",
        "GENIE_NODE_TEXT_ENCODER_TEXT_INPUT",
        "GENIE_NODE_TEXT_GENERATOR_TEXT_INPUT"
    };

    json custom_inputs = json::array();
    for (const auto& sample : genie.value("sample_inputs", json::array())) {
        std::string input_type = sample.value("input_type", sample.value("node_io", ""));
        if (DYNAMIC_TYPES.count(input_type)) continue;

        std::string file_path = sample.value("file", "");
        if (!file_path.empty() && !fs::path(file_path).is_absolute()) {
            // sample_inputs[].file is relative to the model bundle directory
            // (e.g. "sample_inputs/position_ids_cos.raw"), not to
            // processed_config_dir — that's a scratch dir under /tmp/configs
            // that scanModelBundles() wipes/recreates on every scan and only
            // ever populates with the bundle's *.json files (see
            // processBundle()), so these .raw sample-input files never exist
            // there. Resolve against the real bundle_path instead.
            fs::path candidate = fs::path(bundle_path) / file_path;
            if (!fs::exists(candidate)) {
                // Some bundles flatten sample_inputs/* into the bundle root
                // rather than preserving the subdirectory the genie
                // metadata's "file" field implies — fall back to looking for
                // just the filename directly under bundle_path.
                fs::path flattened = fs::path(bundle_path) / fs::path(file_path).filename();
                if (fs::exists(flattened)) {
                    candidate = flattened;
                }
            }
            file_path = candidate.string();
        }
        custom_inputs.push_back({
            {"node", sample.value("node", "")},
            {"input_type", input_type},
            {"file", file_path}
        });
    }

    auto chat_template = genie.value("chat_template", json::object());
    json model_entry = {
        {"description", model_name + " Vision-Language Model"},
        {"pipeline", {{"nodes", pipeline_out}}},
        {"custom_inputs", custom_inputs}
    };
    if (chat_template.contains("vision_start"))
        model_entry["vision_start_token"] = chat_template["vision_start"];
    if (chat_template.contains("vision_end"))
        model_entry["vision_end_token"] = chat_template["vision_end"];

    json genie_config = {{model_name, model_entry}};

    std::string output_path = processed_config_dir + "/generated_genie_config.json";
    std::ofstream out(output_path);
    out << genie_config.dump(2);
    LOG_DEBUG("[ModelConfigManager] Generated VLM genie_config: " << output_path);
    return output_path;
}

// ─────────────────────────────────────────────────────────────────────────────
// calculateMemoryFromBinFiles
// ─────────────────────────────────────────────────────────────────────────────
int ModelConfigManager::calculateMemoryFromBinFiles(const std::string& bundle_path, const json& model_files) const {
    uintmax_t total_bytes = 0;

    if (model_files.is_array() && !model_files.empty()) {
        // AI-Hub array shape: filename lives in each entry, not the key
        // .items() would yield (that's just the stringified index here).
        for (const auto& file_spec : model_files) {
            const std::string filename = file_spec.value("filename", "");
            if (filename.empty()) continue;
            const fs::path p = resolveBundleRelativePath(
                filename, bundle_path, "memory-estimation model file");
            if (fs::is_regular_file(p)) total_bytes += fs::file_size(p);
        }
    } else if (model_files.is_object() && !model_files.empty()) {
        for (const auto& [filename, _] : model_files.items()) {
            const fs::path p = resolveBundleRelativePath(
                filename, bundle_path, "memory-estimation model file");
            if (fs::is_regular_file(p)) total_bytes += fs::file_size(p);
        }
    } else {
        for (const auto& entry : fs::directory_iterator(bundle_path)) {
            if (entry.path().extension() == ".bin") {
                total_bytes += fs::file_size(entry.path());
            }
        }
    }

    if (total_bytes == 0) return 4096;
    return static_cast<int>(static_cast<double>(total_bytes) / (1024.0 * 1024.0) * 1.25);
}

// ─────────────────────────────────────────────────────────────────────────────
// rewritePaths — Recursively rewrite relative paths to absolute paths
// ─────────────────────────────────────────────────────────────────────────────
json ModelConfigManager::rewritePaths(const json& data, const std::string& bundle_path,
                                       const std::string& processed_config_dir) const {
    if (data.is_object()) {
        json result = json::object();
        for (const auto& [k, v] : data.items()) {
            // model_files entries are plain bundle-relative filenames that
            // parseMetadataJson resolves itself; never absolutize them here.
            result[k] = (k == "model_files")
                ? v : rewritePaths(v, bundle_path, processed_config_dir);
        }
        return result;
    } else if (data.is_array()) {
        json result = json::array();
        for (const auto& item : data) {
            result.push_back(rewritePaths(item, bundle_path, processed_config_dir));
        }
        return result;
    } else if (data.is_string()) {
        std::string val = data.get<std::string>();

        // Skip strings that are clearly not file paths:
        //   - Longer than 255 chars (OS filename component limit)
        //   - Contain newlines (Jinja templates, multi-line text)
        //   - Contain spaces (config values, descriptions)
        // This prevents ENAMETOOLONG filesystem errors when metadata.json
        // contains large chat_template Jinja strings.
        if (val.size() > 255 ||
            val.find('\n') != std::string::npos ||
            val.find(' ')  != std::string::npos) {
            return data;
        }

        // Use the non-throwing is_regular_file overload so that any remaining
        // edge-case invalid paths (e.g. containing special characters) are
        // silently skipped rather than aborting the bundle load.
        std::error_code ec;
        fs::path potential = fs::path(bundle_path) / val;
        if (fs::is_regular_file(potential, ec) && !ec) {
            std::string filename = potential.filename().string();
            if (filename == "tokenizer.json" || filename == "vocab.json") {
                return potential.string();
            }
            if (potential.extension() == ".json") {
                const fs::path relative =
                    fs::path(val).lexically_normal();
                if (!isSafeRelativePath(relative)) {
                    throw std::runtime_error(
                        "Unsafe JSON reference path: " + val);
                }
                return (fs::path(processed_config_dir) / relative).string();
            }
            return potential.string();
        }
        return data;
    }
    return data;
}

// ─────────────────────────────────────────────────────────────────────────────
// patchDialogSamplerConfig
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::patchDialogSamplerConfig(json& data, const std::string& bundle_name,
                                                   const std::string& filename) {
    auto patch_sampler = [&](json& node, const std::string& node_key) {
        if (!node.is_object()) return;
        auto it = node.find("sampler");
        if (it == node.end() || !it->is_object()) return;
        auto& sampler = *it;
        if (sampler.value("top-k", 0) == 1) {
            sampler["top-k"] = 2;
            LOG_DEBUG("[ModelConfigManager] Patched " << node_key
                      << ".sampler.top-k 1->2 in " << bundle_name << "/" << filename);
        }
    };

    for (const auto& key : {"dialog", "text-generator", "text_generator", "textGenerator"}) {
        if (data.contains(key)) patch_sampler(data[key], key);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// applyContextCapping
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::applyContextCapping(json& data, const std::string& bundle_name,
                                              const std::string& filename) {
    const char* cap_env = std::getenv("GENAI_CONTEXT_CAPPING");
    if (!cap_env) return;
    int cap;
    try { cap = std::stoi(cap_env); } catch (...) { return; }
    if (cap == -1) return;

    auto cap_node = [&](json& node, const std::string& node_key) {
        if (!node.is_object()) return;
        auto ctx_it = node.find("context");
        if (ctx_it == node.end() || !ctx_it->is_object()) return;
        auto& ctx = *ctx_it;
        if (ctx.contains("size") && ctx["size"].is_number_integer()) {
            int orig = ctx["size"].get<int>();
            if (orig > cap) {
                ctx["size"] = cap;
                LOG_DEBUG("[ModelConfigManager] Context capped " << node_key
                          << ".context.size " << orig << "->" << cap
                          << " in " << bundle_name << "/" << filename);
            }
        }
    };

    for (const auto& key : {"dialog", "text-generator", "text_generator", "textGenerator"}) {
        if (data.contains(key)) cap_node(data[key], key);
    }
    if (data.contains("context")) cap_node(data, "root");
}

// ─────────────────────────────────────────────────────────────────────────────
// patchHtpPollingConfig
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::patchHtpPollingConfig(json& data, const std::string& bundle_name,
                                                const std::string& filename) {
    const std::vector<std::string> node_keys = {
        "dialog", "text-generator", "text_generator", "textGenerator",
        "image-encoder", "imageEncoder", "lutEncoder", "text-encoder"
    };
    for (const auto& node_key : node_keys) {
        if (!data.contains(node_key) || !data[node_key].is_object()) continue;
        auto& node = data[node_key];
        if (!node.contains("engine") || !node["engine"].is_object()) continue;
        auto& engine = node["engine"];
        if (!engine.contains("backend") || !engine["backend"].is_object()) continue;
        auto& backend = engine["backend"];
        for (const auto& htp_key : {"QnnHtp", "qnnHtp"}) {
            if (backend.contains(htp_key) && backend[htp_key].is_object()) {
                if (backend[htp_key].value("poll", false) == true) {
                    backend[htp_key]["poll"] = false;
                    LOG_DEBUG("[ModelConfigManager] Patched QnnHtp poll=false in "
                              << bundle_name << "/" << filename << " (" << node_key << ")");
                }
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// patchPositionalEncodingConfig
//
// Rewrites the legacy two-key "positional-encoding" + "local-positional-encoding"
// object pair (seen in some GenieX-exported bundles) into the single
// "positional-encoding" array-with-"prefix" shape QAIRT's GenieDialog SDK
// actually expects — confirmed against the SDK's own bundled
// examples/Genie/configs/gemma4/gemma4-e2b-htp.json. Without this, GenieDialog
// rejects "local-positional-encoding" as an unknown key and model load fails
// entirely ("[LlmEngine] Failed to create dialog config").
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::patchPositionalEncodingConfig(json& data, const std::string& bundle_name,
                                                        const std::string& filename) {
    auto patch_node = [&](json& node, const std::string& node_key) {
        if (!node.is_object()) return;
        auto engine_it = node.find("engine");
        if (engine_it == node.end() || !engine_it->is_object()) return;
        auto& engine = *engine_it;
        auto model_it = engine.find("model");
        if (model_it == engine.end() || !model_it->is_object()) return;
        auto& model = *model_it;

        auto local_it = model.find("local-positional-encoding");
        if (local_it == model.end()) return;
        if (model.contains("positional-encoding") && model["positional-encoding"].is_array()) {
            return;  // already the shape the SDK expects
        }

        std::string local_prefix = "swa_";
        if (engine.contains("cache-groups") && engine["cache-groups"].is_array()) {
            for (const auto& group : engine["cache-groups"]) {
                if (group.value("longcontext", json::object()).value("type", "") == "sliding-window" &&
                    group.contains("prefix")) {
                    local_prefix = group.value("prefix", local_prefix);
                    break;
                }
            }
        }

        json global_entry = model.value("positional-encoding", json::object());
        json local_entry = *local_it;
        local_entry["prefix"] = local_prefix;

        model["positional-encoding"] = json::array({global_entry, local_entry});
        model.erase("local-positional-encoding");

        LOG_WARN("[ModelConfigManager] Rewrote legacy local-positional-encoding -> "
                 "positional-encoding[] (prefix=" << local_prefix << ") in "
                 << bundle_name << "/" << filename << " (" << node_key << ")");
    };

    for (const auto& key : {"dialog", "text-generator", "text_generator", "textGenerator"}) {
        if (data.contains(key)) patch_node(data[key], key);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// patchVlmImageEncoderVisionParam
//
// Some AI-Hub-published VLM bundles carry a "vision-param": {"height", "width"}
// override in their image-encoder HTP config, inherited from a Qwen2VL-style
// generation path even when the model's actual vision encoder consumes plain
// NCHW pixel_values (not a pre-patchified sequence). QAIRT's own validator
// (confirmed against examples/Genie/Genie/src/qualla/engines/qnn-htp/
// nsp-image-model.cpp in the SDK) checks whether height*width appears
// verbatim as one of the dimensions of the real pixel_values input shape —
// true for patch-sequence layouts (where it's required and correct), always
// false for NCHW layouts (where no height*width value can ever equal one of
// {batch, channels, height, width}). Rather than guessing from the model's
// name/architecture, replicate that exact check here against the bundle's
// own declared shape (metadata.json model_files[...].inputs[...].shape) and
// only drop the field when it would fail validation anyway — a model that
// genuinely needs it is never touched.
// ─────────────────────────────────────────────────────────────────────────────
void ModelConfigManager::patchVlmImageEncoderVisionParam(
    const json& metadata, const json& pipeline_nodes,
    const std::string& bundle_name, const std::string& processed_config_dir) {
    std::string image_encoder_file = pipeline_nodes.value("imageEncoder", "");
    if (image_encoder_file.empty()) return;

    fs::path config_path = fs::path(processed_config_dir) / image_encoder_file;
    std::ifstream in(config_path);
    if (!in) return;
    json data;
    try {
        in >> data;
    } catch (...) {
        return;
    }

    bool modified = false;

    // Image-encoder configs use a single top-level key (e.g. "image-encoder")
    // naming the node — mirror patchPositionalEncodingConfig's defensive
    // style of not assuming which key, just checking every top-level object.
    for (auto& [node_key, node] : data.items()) {
        if (!node.is_object()) continue;
        auto engine_it = node.find("engine");
        if (engine_it == node.end() || !engine_it->is_object()) continue;
        auto& engine = *engine_it;
        auto model_it = engine.find("model");
        if (model_it == engine.end() || !model_it->is_object()) continue;
        auto& model = *model_it;
        if (!model.contains("vision-param")) continue;

        auto& vision_param = model["vision-param"];
        uint64_t height = vision_param.value("height", 0);
        uint64_t width  = vision_param.value("width", 0);
        uint64_t product = height * width;

        // Collect every input shape declared for the ctx-bin(s) this node
        // actually loads, from metadata.json's model_files — the ground
        // truth for what the compiled graph really expects.
        std::vector<std::vector<int64_t>> declared_shapes;
        auto ctx_bins = model.value("binary", json::object()).value("ctx-bins", json::array());
        auto model_files = metadata.value("model_files", json::object());
        for (const auto& bin_name : ctx_bins) {
            if (!bin_name.is_string()) continue;
            // ctx-bins entries have already been rewritten to absolute paths
            // by rewritePaths() by the time this runs (processBundle() runs
            // before parseMetadataJson()) — metadata.json's model_files keys
            // are bare filenames, so match on the basename.
            std::string key = fs::path(bin_name.get<std::string>()).filename().string();
            auto file_it = model_files.find(key);
            if (file_it == model_files.end()) continue;
            // Bind to a named variable before calling .items() — the
            // iteration_proxy it returns holds a pointer back into this
            // object, and nlohmann::json's range-based-for lifetime
            // extension only covers the proxy itself, not an intermediate
            // temporary from .value(...) chained directly into .items().
            json inputs = file_it->value("inputs", json::object());
            for (const auto& [input_name, input_spec] : inputs.items()) {
                if (input_spec.contains("shape") && input_spec["shape"].is_array()) {
                    declared_shapes.push_back(input_spec["shape"].get<std::vector<int64_t>>());
                }
            }
        }

        bool matches_some_shape = false;
        for (const auto& shape : declared_shapes) {
            if (std::find(shape.begin(), shape.end(), static_cast<int64_t>(product)) != shape.end()) {
                matches_some_shape = true;
                break;
            }
        }

        if (!matches_some_shape && !declared_shapes.empty()) {
            // image_encoder_file (from genie.pipeline.nodes) has already been
            // rewritten to an absolute path by rewritePaths() by the time
            // metadata reaches this function — log config_path directly
            // rather than re-prefixing it with bundle_name, which would
            // otherwise double up into a nonsensical concatenated path.
            LOG_WARN("[ModelConfigManager] Dropping vision-param (height=" << height
                     << " width=" << width << ") from " << config_path.string()
                     << " (" << node_key << ") — height*width=" << product
                     << " does not appear in any declared pixel_values shape; "
                        "QAIRT would reject this at load time, so this field "
                        "was likely carried over incorrectly during packaging.");
            model.erase("vision-param");
            modified = true;
        }
    }

    if (modified) {
        std::ofstream out(config_path);
        out << data.dump(2);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Query API
// ─────────────────────────────────────────────────────────────────────────────
ModelConfigHandle ModelConfigManager::getModelConfig(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    if (it == models_.end() || !it->second) {
        return {};
    }
    return ModelConfigHandle(
        std::shared_ptr<const ModelConfig>(it->second),
        current_generation_);
}

std::vector<ModelConfig> ModelConfigManager::getAvailableModels() const {
    std::shared_lock lock(mutex_);
    std::vector<ModelConfig> result;
    result.reserve(models_.size());
    for (const auto& [id, cfg] : models_) {
        if (cfg) result.push_back(*cfg);
    }
    return result;
}

std::string ModelConfigManager::getDefaultModelId() const {
    std::shared_lock lock(mutex_);
    return default_model_id_;
}

bool ModelConfigManager::validateModel(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    return models_.count(model_id) > 0;
}

bool ModelConfigManager::isComponentModel(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return it != models_.end() && it->second && !it->second->parent.empty();
}

int ModelConfigManager::getContextSize(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    int size = (it != models_.end() && it->second) ? it->second->context_size : 4096;
    const char* cap_env = std::getenv("GENAI_CONTEXT_CAPPING");
    if (cap_env) {
        try {
            int cap = std::stoi(cap_env);
            if (cap != -1) {
                size = std::min(size, cap);
            }
        } catch (...) {}
    }
    return size;
}

int ModelConfigManager::getMaxSlots(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) ? it->second->max_slots : 1;
}

bool ModelConfigManager::hasSharedEngine(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) && it->second->shared_engine;
}

namespace {

// Env settings that change what a worker allocates. Saved footprints and
// auto-NGL results carry this key and are ignored when it differs.
std::string llamaCppSettingsKey() {
    static const char* const kNames[] = {
        "GENAI_LLAMACPP_NGL",        "GENAI_LLAMACPP_N_UBATCH",
        "GENAI_LLAMACPP_KV_QUANT",   "GENAI_LLAMACPP_KV_REUSE",
        "GENAI_LLAMACPP_N_SEQ_MAX",  "GGML_HEXAGON_HOSTBUF",
        "GENAI_HEXAGON_SESSION_LIMIT_MB", "GENAI_LLAMACPP_KV_OVERRIDES",
    };
    std::string key;
    for (const char* name : kNames) {
        const char* value = std::getenv(name);
        key += name;
        key += '=';
        key += (value ? value : "");
        key += ';';
    }
    return key;
}

}  // namespace

int ModelConfigManager::getMemoryRequirementMb(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    const auto observed = observed_memory_.find(model_id);
    if (observed != observed_memory_.end() && observed->second.total_mb > 0 &&
        observed->second.settings_key == llamaCppSettingsKey()) {
        return observed->second.total_mb;
    }
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) ? it->second->memory_requirement_mb : 4096;
}

void ModelConfigManager::recordObservedMemoryMb(const std::string& model_id, int memory_mb) {
    if (model_id.empty() || memory_mb <= 0) {
        return;
    }
    const std::string key = llamaCppSettingsKey();
    std::unordered_map<std::string, ObservedMemory> snapshot;
    {
        std::unique_lock lock(mutex_);
        ObservedMemory entry;
        entry.total_mb = memory_mb;
        entry.settings_key = key;
        const auto it = models_.find(model_id);
        if (it != models_.end() && it->second) {
            entry.static_estimate_mb = it->second->memory_requirement_mb;
            entry.context_size = it->second->context_size;
        }
        // Keep the cached auto-NGL result only if nothing it depends on changed.
        const auto previous = observed_memory_.find(model_id);
        if (previous != observed_memory_.end() && previous->second.settings_key == key &&
            previous->second.static_estimate_mb == entry.static_estimate_mb &&
            previous->second.context_size == entry.context_size) {
            entry.gpu_layers = previous->second.gpu_layers;
        }
        observed_memory_[model_id] = entry;
        snapshot = observed_memory_;
    }
    persistObservedMemory(snapshot);
}

int ModelConfigManager::getObservedMemoryMb(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    const auto it = observed_memory_.find(model_id);
    return (it != observed_memory_.end() && it->second.settings_key == llamaCppSettingsKey())
               ? it->second.total_mb : 0;
}

void ModelConfigManager::recordAutoGpuLayers(const std::string& model_id, int gpu_layers) {
    if (model_id.empty() || gpu_layers <= 0) {
        return;
    }
    const std::string key = llamaCppSettingsKey();
    std::unordered_map<std::string, ObservedMemory> snapshot;
    {
        std::unique_lock lock(mutex_);
        auto it = observed_memory_.find(model_id);
        if (it == observed_memory_.end() || it->second.settings_key != key) {
            return;  // recordObservedMemoryMb() runs first and creates the entry
        }
        if (it->second.gpu_layers == gpu_layers) {
            return;  // already saved
        }
        it->second.gpu_layers = gpu_layers;
        snapshot = observed_memory_;
    }
    persistObservedMemory(snapshot);
}

int ModelConfigManager::getCachedGpuLayers(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    const auto it = observed_memory_.find(model_id);
    if (it == observed_memory_.end() || it->second.settings_key != llamaCppSettingsKey()) {
        return 0;
    }
    return it->second.gpu_layers;
}

void ModelConfigManager::clearCachedGpuLayers(const std::string& model_id) {
    std::unordered_map<std::string, ObservedMemory> snapshot;
    {
        std::unique_lock lock(mutex_);
        const auto it = observed_memory_.find(model_id);
        if (it == observed_memory_.end() || it->second.gpu_layers == 0) {
            return;
        }
        it->second.gpu_layers = 0;
        snapshot = observed_memory_;
    }
    persistObservedMemory(snapshot);
}

std::string ModelConfigManager::observedMemoryPath() const {
    return (fs::path(models_dir_) / ".locks" / "qaiserve.observed_memory.json").string();
}

// Best effort: failures are logged and ignored.
void ModelConfigManager::persistObservedMemory(
    const std::unordered_map<std::string, ObservedMemory>& snapshot) const {
    const fs::path path = observedMemoryPath();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        LOG_WARN("[ModelConfigManager] Cannot persist observed memory (" << path.string()
                 << "): " << ec.message());
        return;
    }

    json models = json::object();
    for (const auto& [id, entry] : snapshot) {
        models[id] = {
            {"total_mb", entry.total_mb},
            {"static_estimate_mb", entry.static_estimate_mb},
            {"context_size", entry.context_size},
            {"settings_key", entry.settings_key},
            {"gpu_layers", entry.gpu_layers},
        };
    }
    const json doc = {{"version", 1}, {"models", std::move(models)}};

    // Temp file + rename: no torn file on crash.
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            LOG_WARN("[ModelConfigManager] Cannot write " << tmp.string());
            return;
        }
        out << doc.dump(2);
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        LOG_WARN("[ModelConfigManager] Cannot replace " << path.string() << ": " << ec.message());
        fs::remove(tmp, ec);
    }
}

void ModelConfigManager::restoreObservedMemory() {
    const fs::path path = observedMemoryPath();
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return;
    }

    json doc;
    try {
        std::ifstream in(path);
        in >> doc;
    } catch (const std::exception& e) {
        LOG_WARN("[ModelConfigManager] Ignoring unreadable " << path.string() << ": " << e.what());
        return;
    }
    if (!doc.is_object() || !doc.contains("models") || !doc["models"].is_object()) {
        return;
    }

    size_t restored = 0, stale = 0;
    std::unique_lock lock(mutex_);
    for (const auto& [id, value] : doc["models"].items()) {
        const auto it = models_.find(id);
        if (it == models_.end() || !it->second || !value.is_object()) {
            continue;  // model no longer present
        }
        ObservedMemory entry;
        entry.total_mb = value.value("total_mb", 0);
        entry.static_estimate_mb = value.value("static_estimate_mb", 0);
        entry.context_size = value.value("context_size", 0);
        entry.settings_key = value.value("settings_key", std::string());
        entry.gpu_layers = value.value("gpu_layers", 0);
        // Reuse only if the model and settings match the measurement.
        if (entry.total_mb <= 0 ||
            entry.static_estimate_mb != it->second->memory_requirement_mb ||
            entry.context_size != it->second->context_size ||
            entry.settings_key != llamaCppSettingsKey()) {
            ++stale;
            continue;
        }
        observed_memory_[id] = entry;
        ++restored;
    }
    if (restored > 0 || stale > 0) {
        LOG_INFO("[ModelConfigManager] Observed memory: restored " << restored
                 << " model(s) from " << path.string() << ", ignored " << stale << " stale");
    }
}

bool ModelConfigManager::supportsVision(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) && it->second->supports_vision;
}

bool ModelConfigManager::supportsAudio(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) && it->second->supports_audio;
}

bool ModelConfigManager::supportsThinking(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) && it->second->supports_thinking;
}

std::string ModelConfigManager::getConfigFilePath(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) ? it->second->config_file : "";
}

std::optional<json> ModelConfigManager::getVisionPreprocessing(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    if (it != models_.end() && it->second) return it->second->vision_preprocessing;
    return std::nullopt;
}

json ModelConfigManager::getChatTemplate(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    return (it != models_.end() && it->second) ? it->second->chat_template : json::object();
}

#if defined(QAI_FORGE_BUILD_GENIE) || defined(QAI_FORGE_BUILD_LITERT_LM)
namespace {
// Compiled-template cache for renderJinjaPromptForEstimation(), separate
// from any orchestrator-owned cache. Keyed by the ModelConfig object's own
// address rather than model_id: scanModelBundles() publishes an entirely
// new ModelConfig instance per model on every rescan (see the discovery-
// safety design note atop this file), so keying on the pointer naturally
// drops stale entries instead of serving a template compiled from a config
// that no longer matches the live model.
std::mutex g_estimation_template_mutex;
std::unordered_map<const ModelConfig*, std::shared_ptr<minja::chat_template>>
    g_estimation_template_cache;
} // namespace
#endif

std::optional<std::string> ModelConfigManager::renderJinjaPromptForEstimation(
    const std::string& model_id,
    const json& messages,
    const json& tools,
    bool enable_thinking) const {
#if defined(QAI_FORGE_BUILD_GENIE) || defined(QAI_FORGE_BUILD_LITERT_LM)
    ModelConfigHandle handle = getModelConfig(model_id);
    if (!handle || handle->jinja_chat_template.empty()) {
        return std::nullopt;
    }

    const ModelConfig* key = &(*handle);
    std::shared_ptr<minja::chat_template> tmpl;
    {
        std::lock_guard<std::mutex> lock(g_estimation_template_mutex);
        auto it = g_estimation_template_cache.find(key);
        if (it != g_estimation_template_cache.end()) {
            tmpl = it->second;
        } else {
            try {
                tmpl = std::make_shared<minja::chat_template>(
                    handle->jinja_chat_template, handle->jinja_bos_token,
                    /*eos_token=*/"");
            } catch (const std::exception&) {
                return std::nullopt;
            }
            g_estimation_template_cache[key] = tmpl;
        }
    }

    minja::chat_template_inputs inputs;
    inputs.messages = messages;
    inputs.tools = tools;
    inputs.add_generation_prompt = true;
    inputs.extra_context = json::object();
    inputs.extra_context["enable_thinking"] = enable_thinking;

    // Same polyfill overrides as GenieOrchestrator::buildContextPrompt() —
    // see that function's comment for why these are disabled by default.
    minja::chat_template_options opts;
    opts.polyfill_tool_calls = false;
    opts.polyfill_object_arguments = false;
    opts.polyfill_tool_responses = false;

    try {
        return tmpl->apply(inputs, opts);
    } catch (const std::exception&) {
        return std::nullopt;
    }
#else
    (void)model_id;
    (void)messages;
    (void)tools;
    (void)enable_thinking;
    return std::nullopt;
#endif
}

std::string ModelConfigManager::getRuntime(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    // Default to "genie" — safe for all existing bundles
    return (it != models_.end() && it->second) ? it->second->runtime : "genie";
}

std::string ModelConfigManager::getModelType(const std::string& model_id) const {
    std::shared_lock lock(mutex_);
    auto it = models_.find(model_id);
    // Default to "generative" — safe for all existing bundles
    return (it != models_.end() && it->second) ? it->second->model_type : "generative";
}

void ModelConfigManager::updateLiteRTLMMetadata(const std::string& model_id,
                                                 int max_context_length,
                                                 const std::string& jinja_template,
                                                 const std::string& tool_call_delimiter,
                                                 const std::string& tool_response_delimiter) {
    std::unique_lock lock(mutex_);
    auto it = models_.find(model_id);
    if (it == models_.end() || !it->second) {
        LOG_WARN("[ModelConfigManager] updateLiteRTLMMetadata: model not found: " << model_id);
        return;
    }
    ModelConfig updated = *it->second;
    updated.context_size = max_context_length;
    if (!jinja_template.empty()) {
        updated.chat_template["jinja_template"] = jinja_template;
    }
    if (!tool_call_delimiter.empty()) {
        updated.chat_template["tool_call_delimiter"] = tool_call_delimiter;
    }
    if (!tool_response_delimiter.empty()) {
        updated.chat_template["tool_response_delimiter"] = tool_response_delimiter;
    }
    it->second = std::make_shared<const ModelConfig>(std::move(updated));
    LOG_INFO("[ModelConfigManager] Updated LiteRT-LM metadata for " << model_id
             << ": ctx=" << max_context_length
             << " jinja=" << (jinja_template.empty() ? "(none)" : "(set)"));
}
