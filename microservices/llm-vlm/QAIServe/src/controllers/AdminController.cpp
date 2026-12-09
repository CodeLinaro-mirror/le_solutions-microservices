// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// AdminController — Implementation
//
// All endpoints are admin-only (X-Admin-Token header required).
// Model downloads run in background threads via ModelFetchJob.
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/AdminController.h"
#include "admin/AiHubClient.h"
#include "admin/DiskSpaceGuard.h"
#include "admin/GenieXClient.h"
#include "admin/HfDirectClient.h"
#include "admin/ModelAssetLock.h"
#include "admin/ModelFetchJob.h"
#include "qai_forge/managers/ModelConfigManager.h"

#include <drogon/HttpResponse.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <set>
#include <vector>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;
// ModelConfigManager.h already declares the ordered_json alias at file
// scope — don't redeclare it here.

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace {

constexpr size_t kDefaultMaxConcurrentDownloads = 3;
HttpResponsePtr jsonResp(const json& body, HttpStatusCode code = k200OK) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

HttpResponsePtr errorResp(const std::string& msg, HttpStatusCode code) {
    return jsonResp({{"error", msg}}, code);
}

// Read models directory from environment (same as ModelConfigManager)
std::string modelsDir() {
    const char* env = std::getenv("GENAI_MODELS_DIR");
    return env ? std::string(env) : "/mnt/work/models";
}

// GenieX's SDK always appends "models/<org>/<repo>" under data_dir, so we
// pass GENAI_MODELS_DIR's *parent* to land exactly on GENAI_MODELS_DIR.
std::string genieXDataDir() {
    const char* env = std::getenv("GENIEX_DATADIR");
    return (env && env[0] != '\0') ? std::string(env) : "/mnt/work";
}

// Temp directory for ZIP downloads
std::string tmpDownloadDir() {
    const char* env = std::getenv("QAISERVE_TMP_DIR");
    return env ? std::string(env) : "/tmp/qaiserve-downloads";
}

size_t maxConcurrentDownloads() {
    const char* env = std::getenv("QAISERVE_MAX_CONCURRENT_DOWNLOADS");
    if (!env || env[0] == '\0') return kDefaultMaxConcurrentDownloads;
    try {
        size_t parsed = static_cast<size_t>(std::stoul(env));
        return parsed == 0 ? kDefaultMaxConcurrentDownloads : parsed;
    } catch (...) {
        LOG_WARN << "[AdminController] Invalid QAISERVE_MAX_CONCURRENT_DOWNLOADS='"
                 << env << "', defaulting to " << kDefaultMaxConcurrentDownloads;
        return kDefaultMaxConcurrentDownloads;
    }
}

std::string assetRuntime(const std::string& runtime);

bool hasWhitespace(const std::string& value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isspace(c);
    });
}

bool hasUnsafePathSegment(const std::string& value) {
    if (value.find('\\') != std::string::npos) return true;

    fs::path path(value);
    if (path.is_absolute()) return true;
    for (const auto& part : path) {
        if (part == "." || part == "..") return true;
    }
    return false;
}

bool isPathInsideDirectory(const fs::path& candidate, const fs::path& root) {
    fs::path c = candidate.lexically_normal();
    fs::path r = root.lexically_normal();
    if (c == r) return false;

    fs::path rel = c.lexically_relative(r);
    if (rel.empty()) return false;
    auto first = rel.begin();
    return first != rel.end() && *first != "..";
}

bool isPathAtOrUnder(const fs::path& candidate, const fs::path& root) {
    fs::path c = candidate.lexically_normal();
    fs::path r = root.lexically_normal();
    if (c == r) return true;

    fs::path rel = c.lexically_relative(r);
    if (rel.empty()) return false;
    auto first = rel.begin();
    return first != rel.end() && *first != "..";
}

std::string findRegisteredModelIdByPath(const fs::path& install_path,
                                        const std::string& preferred_id,
                                        const std::string& precision_hint = "") {
    // Normalize precision hint for case-insensitive substring match.
    std::string prec_norm = precision_hint;
    std::transform(prec_norm.begin(), prec_norm.end(), prec_norm.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    for (auto& c : prec_norm) if (c == '-') c = '_';

    for (int i = 0; i < 3; ++i) {
        if (i) std::this_thread::sleep_for(std::chrono::milliseconds(200));

        if (!preferred_id.empty() &&
            ModelConfigManager::getInstance().getModelConfig(preferred_id)) {
            return preferred_id;
        }

        if (!install_path.empty()) {
            auto models = ModelConfigManager::getInstance().getAvailableModels();
            // Two-pass: try models matching the precision hint first, then
            // fall back to any match (handles multi-precision GGUF bundles).
            for (int pass = 0; pass < 2; ++pass) {
                for (const auto& config : models) {
                    // Precision filter on first pass only.
                    if (pass == 0 && !prec_norm.empty()) {
                        std::string id_norm = config.id;
                        std::transform(id_norm.begin(), id_norm.end(), id_norm.begin(),
                                       [](unsigned char c){ return std::tolower(c); });
                        for (auto& c : id_norm) if (c == '-') c = '_';
                        if (id_norm.find(prec_norm) == std::string::npos) continue;
                    }
                    // Primary: match against bundle_path.
                    if (!config.bundle_path.empty()) {
                        fs::path bp(config.bundle_path);
                        if (bp == install_path.lexically_normal() ||
                            isPathAtOrUnder(bp, install_path)) {
                            return config.id;
                        }
                    }
                    // Fallback: match config_file (legacy bundles without
                    // bundle_path).
                    if (!config.config_file.empty()) {
                        fs::path config_path(config.config_file);
                        if (isPathAtOrUnder(config_path, install_path)) return config.id;
                    }
                }
                if (prec_norm.empty()) break;  // no precision hint → single pass
            }
        }
    }
    return "";
}

void requireRegisteredModelId(const std::string& model_id) {
    for (int i = 0; i < 3; ++i) {
        if (i) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (ModelConfigManager::getInstance().getModelConfig(model_id)) return;
    }
    throw std::runtime_error(
        "Model downloaded but not registered in registry: " + model_id);
}

json modelSummaryJson(const ModelConfig& m, bool include_config_file = false) {
    json entry = {
        {"id",         m.id},
        {"model_name", m.display_name},
        {"runtime",    m.runtime},
        {"model_type", m.model_type},
        {"memory_mb",  m.memory_requirement_mb},
    };
    if (m.model_type == "generative") {
        entry["supports_vision"]    = m.supports_vision;
        entry["supports_thinking"]  = m.supports_thinking;
        entry["supports_streaming"] = m.supports_streaming;
        entry["context_size"]       = m.context_size;
    } else if (m.model_type == "decision") {
        entry["context_size"]  = m.context_size;
        entry["decision_type"] = m.decision_type;
        entry["supports_vision"] = m.supports_vision;
        entry["supports_audio"] = m.supports_audio;
    }
    if (include_config_file) entry["config_file"] = m.config_file;
    return entry;
}

// AI Hub names assets by format, not logical runtime — "qnn" and "snpe"
// map to "qnn_context_binary"/"qnn_dlc"; "litert" maps to "tflite".
std::string assetRuntime(const std::string& runtime) {
    if (runtime == "qnn")    return "qnn_context_binary";
    if (runtime == "snpe")   return "qnn_dlc";
    if (runtime == "litert") return "tflite";
    return runtime;
}

// Normalizes a runtime string like ModelConfigManager, so enum-spelled
// values (e.g. "RUNTIME_QNN_DLC") match the lowercase set below.
std::string normalizeRuntimeTag(std::string runtime) {
    std::transform(runtime.begin(), runtime.end(), runtime.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::replace(runtime.begin(), runtime.end(), '-', '_');
    const std::string runtime_enum_prefix = "runtime_";
    if (runtime.rfind(runtime_enum_prefix, 0) == 0) {
        runtime.erase(0, runtime_enum_prefix.size());
    }
    return runtime;
}

// Mirrors ModelConfigManager's normalizePrecision(), so enum-spelled
// values (e.g. "PRECISION_W8A8") match the installed model id below.
std::string normalizePrecisionTag(std::string precision) {
    std::transform(precision.begin(), precision.end(), precision.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string precision_enum_prefix = "precision_";
    if (precision.rfind(precision_enum_prefix, 0) == 0) {
        precision.erase(0, precision_enum_prefix.size());
    }
    return precision;
}

// Predictive backends accept both the logical runtime name and the AI-Hub
// asset tag it maps to (see assetRuntime()) — metadata.json uses the tag.
bool isPredictiveRuntime(const std::string& runtime) {
    static const std::set<std::string> predictive_runtimes = {
        "qnn", "qnn_context_binary",
        "snpe", "qnn_dlc",
        "litert", "tflite",
    };
    return predictive_runtimes.count(normalizeRuntimeTag(runtime)) > 0;
}

// AI Hub's metadata.json has no "model_type" — backfill it from "runtime"
// so predictive bundles aren't misclassified as "generative" by default.
void backfillModelType(const fs::path& meta_path) {
    json meta;
    try {
        std::ifstream in(meta_path);
        meta = json::parse(in);
    } catch (...) {
        return;
    }
    if (meta.contains("model_type")) return;

    std::string model_type = isPredictiveRuntime(meta.value("runtime", ""))
                                  ? "predictive" : "generative";

    json patched = json::object();
    bool inserted = false;
    for (auto it = meta.begin(); it != meta.end(); ++it) {
        patched[it.key()] = it.value();
        if (it.key() == "model_name") {
            patched["model_type"] = model_type;
            inserted = true;
        }
    }
    if (!inserted) patched["model_type"] = model_type;

    std::ofstream out(meta_path);
    out << patched.dump(4);
}

// Best-effort: swap an F32 mmproj for a smaller BF16/F16 sibling from the
// same HF repo after a GenieX pull. Any failure here is logged, not thrown.
void maybeUpgradeMmprojPrecision(const std::string& repo,
                                  const std::string& model_dir,
                                  const std::string& current_mmproj_path) {
    if (current_mmproj_path.empty()) return;  // not a VLM bundle

    fs::path old_path(current_mmproj_path);
    std::string old_name = old_path.filename().string();
    std::string old_name_lower = old_name;
    std::transform(old_name_lower.begin(), old_name_lower.end(), old_name_lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    // Gate: only act if current filename says "f32". Also makes this
    // naturally idempotent — once swapped, this is false on every later run.
    if (old_name_lower.find("f32") == std::string::npos) return;
    if (!fs::exists(old_path)) return;

    std::vector<HfDirectClient::FileInfo> files;
    try {
        files = HfDirectClient::listFiles(repo);
    } catch (const std::exception& e) {
        std::cout << "[AdminController] mmproj upgrade: failed to list files for '"
                  << repo << "': " << e.what() << " - skipping\n";
        return;
    }

    // "bf16" is checked independently of (and before) "f16", since "bf16"
    // contains "f16" as a substring — a name can only land in one bucket.
    std::vector<HfDirectClient::FileInfo> bf16_candidates;
    std::vector<HfDirectClient::FileInfo> f16_candidates;
    for (const auto& fi : files) {
        std::string name_lower = fi.name;
        std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (name_lower.find("mmproj") == std::string::npos) continue;
        if (name_lower.find("bf16") != std::string::npos) {
            bf16_candidates.push_back(fi);
        } else if (name_lower.find("f16") != std::string::npos) {
            f16_candidates.push_back(fi);
        }
    }

    const std::vector<HfDirectClient::FileInfo>* candidates = nullptr;
    const char* precision_label = nullptr;
    if (!bf16_candidates.empty()) {
        candidates = &bf16_candidates;
        precision_label = "BF16";
    } else if (!f16_candidates.empty()) {
        candidates = &f16_candidates;
        precision_label = "F16";
    }

    if (!candidates) {
        std::cout << "[AdminController] mmproj upgrade: no BF16/F16 mmproj variant found in repo '"
                  << repo << "', keeping F32 (" << old_name << ")\n";
        return;
    }
    if (candidates->size() > 1) {
        std::cout << "[AdminController] mmproj upgrade: multiple " << precision_label
                  << " candidates in '" << repo << "' (" << candidates->size()
                  << "), using first: " << (*candidates)[0].name << "\n";
    }
    const HfDirectClient::FileInfo& chosen = (*candidates)[0];
    if (chosen.name == old_name) return;  // defensive

    fs::path final_path = old_path.parent_path() / chosen.name;
    fs::path tmp_path = old_path.parent_path() / (chosen.name + ".tmp_mmprojdl");
    { std::error_code ec; if (fs::exists(tmp_path, ec)) fs::remove(tmp_path, ec); }

    try {
        std::string url = std::string(HfDirectClient::HF_CDN_URL) + "/" + repo +
                           "/resolve/main/" + chosen.name;
        const char* hf_token_env = std::getenv("GENIEX_HFTOKEN");
        std::cout << "[AdminController] mmproj upgrade: downloading " << precision_label
                  << " variant " << chosen.name << " from '" << repo
                  << "' to replace F32 mmproj " << old_name << "\n";
        AiHubClient::download(url, tmp_path.string(), /*progress_cb=*/{},
                               /*num_retries=*/4, hf_token_env ? hf_token_env : "");

        std::error_code sz_ec;
        auto sz = fs::file_size(tmp_path, sz_ec);
        if (sz_ec || sz == 0) throw std::runtime_error("downloaded mmproj file is empty");

        std::error_code ren_ec;
        fs::rename(tmp_path, final_path, ren_ec);
        if (ren_ec) throw std::runtime_error("rename failed: " + ren_ec.message());

        std::error_code rm_ec;
        fs::remove(old_path, rm_ec);  // best-effort cleanup, non-fatal if it fails
        if (rm_ec) {
            std::cout << "[AdminController] mmproj upgrade: warning, failed to remove old "
                      << "F32 file " << old_path << ": " << rm_ec.message() << "\n";
        }

        // Update geniex.json MMProjFile fields with the same read-modify-write
        // pattern used elsewhere in this file for manifest edits.
        fs::path geniex_json_path = fs::path(model_dir) / "geniex.json";
        try {
            std::ifstream fin(geniex_json_path);
            json manifest = json::parse(fin);
            fin.close();
            auto& mmproj_entry = manifest["MMProjFile"];
            mmproj_entry["Name"] = chosen.name;
            mmproj_entry["Size"] = static_cast<int64_t>(sz);
            mmproj_entry["Downloaded"] = true;
            std::ofstream fout(geniex_json_path);
            fout << manifest.dump(2);
        } catch (const std::exception& e) {
            std::cout << "[AdminController] mmproj upgrade: swapped file but failed to "
                      << "update geniex.json: " << e.what() << "\n";
        }

        std::cout << "[AdminController] mmproj upgrade: swapped " << old_name << " -> "
                  << chosen.name << " (" << sz << " bytes) for '" << repo << "'\n";

        // Refresh the in-memory registry so this process's ModelConfig
        // reflects the new mmproj filename without a restart.
        ModelConfigManager::getInstance().scanModelBundles();

    } catch (const std::exception& e) {
        std::error_code ec;
        if (fs::exists(tmp_path, ec)) fs::remove(tmp_path, ec);
        std::cout << "[AdminController] mmproj upgrade: failed to fetch/swap " << precision_label
                  << " mmproj for '" << repo << "': " << e.what() << " - keeping F32 ("
                  << old_name << ")\n";
    }
}

// Writes policy-driven ClipNpu/FlashAttnType into geniex.json for VLM
// bundles. Best-effort: failures are logged, never fail the fetch job.
void maybeApplyClipEnginePolicy(const std::string& repo,
                                 const std::string& model_dir,
                                 const std::string& current_mmproj_path) {
    if (current_mmproj_path.empty()) return;  // not a VLM bundle

    std::string repo_lower = repo;
    std::transform(repo_lower.begin(), repo_lower.end(), repo_lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    const bool clip_npu = repo_lower.find("qwen") != std::string::npos ||
                          repo_lower.find("lfm3") != std::string::npos;

    fs::path geniex_json_path = fs::path(model_dir) / "geniex.json";
    try {
        std::ifstream fin(geniex_json_path);
        json manifest = json::parse(fin);
        fin.close();

        if (!manifest.contains("MMProjFile") || !manifest["MMProjFile"].is_object()) {
            return;  // not a VLM bundle (or malformed manifest)
        }
        json& mmproj = manifest["MMProjFile"];
        if (mmproj.value("Name", std::string()).empty()) {
            return;  // LLM bundles carry an empty MMProjFile placeholder
        }

        // Idempotency: skip rewrite if already in the desired state.
        // FlashAttnType only applies when clip_npu is true.
        const bool flash_attn_ok = clip_npu
            ? mmproj.value("FlashAttnType", std::string()) == "auto"
            : !mmproj.contains("FlashAttnType");
        if (mmproj.value("ClipNpu", false) == clip_npu && flash_attn_ok) {
            return;
        }

        mmproj["ClipNpu"] = clip_npu;
        if (clip_npu) {
            mmproj["FlashAttnType"] = "auto";
        } else {
            mmproj.erase("FlashAttnType");
        }

        std::ofstream fout(geniex_json_path);
        fout << manifest.dump(2);

        std::cout << "[AdminController] CLIP engine policy: '" << repo << "' -> ClipNpu="
                  << (clip_npu ? "true" : "false") << "\n";

        // Refresh the in-memory registry so this process's ModelConfig
        // reflects the new fields without a restart.
        ModelConfigManager::getInstance().scanModelBundles();

    } catch (const std::exception& e) {
        std::cout << "[AdminController] CLIP engine policy: failed to update geniex.json for '"
                  << repo << "': " << e.what() << " - skipping\n";
    }
}

// Constant-time comparison — avoids leaking how many leading bytes of the
// token matched via response-time differences.
bool constantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

constexpr int kMaxAuthFailures = 10;
constexpr std::chrono::seconds kAuthLockoutWindow{60};

std::mutex g_auth_mutex;
struct AuthFailureState {
    int count = 0;
    std::chrono::steady_clock::time_point window_start;
};
std::unordered_map<std::string, AuthFailureState> g_auth_failures;

// Per-IP lockout after repeated bad tokens, resetting once the window
// elapses — a minimal guard against unthrottled brute-force attempts.
bool isAuthLockedOut(const std::string& client_ip) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    auto it = g_auth_failures.find(client_ip);
    if (it == g_auth_failures.end()) return false;
    if (std::chrono::steady_clock::now() - it->second.window_start
            > kAuthLockoutWindow) {
        g_auth_failures.erase(it);
        return false;
    }
    return it->second.count >= kMaxAuthFailures;
}

void recordAuthFailure(const std::string& client_ip) {
    std::lock_guard<std::mutex> lock(g_auth_mutex);
    auto now = std::chrono::steady_clock::now();
    auto& state = g_auth_failures[client_ip];
    if (now - state.window_start > kAuthLockoutWindow) {
        state.count = 0;
        state.window_start = now;
    }
    ++state.count;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// checkAuth — validate X-Admin-Token header
// ─────────────────────────────────────────────────────────────────────────────
bool AdminController::checkAuth(const HttpRequestPtr& req,
                                 std::function<void(const HttpResponsePtr&)>& callback) {
    const char* expected = std::getenv("QAISERVE_ADMIN_TOKEN");
    if (!expected || expected[0] == '\0') {
        // No token configured — deny all admin requests
        callback(errorResp(
            "Admin access is disabled. Set QAISERVE_ADMIN_TOKEN to enable.",
            k403Forbidden));
        return false;
    }

    const std::string client_ip = req->getPeerAddr().toIp();
    if (isAuthLockedOut(client_ip)) {
        callback(errorResp(
            "Too many failed admin auth attempts; try again later.",
            k429TooManyRequests));
        return false;
    }

    std::string token = req->getHeader("X-Admin-Token");
    if (!constantTimeEquals(token, std::string(expected))) {
        recordAuthFailure(client_ip);
        callback(errorResp("Invalid or missing X-Admin-Token.", k403Forbidden));
        return false;
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /admin/models/fetch
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::fetchModel(const HttpRequestPtr& req,
                                  std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!checkAuth(req, callback)) return;

    // Parse request body
    json body;
    try {
        body = json::parse(req->getBody());
    } catch (...) {
        callback(errorResp("Invalid JSON body.", k400BadRequest));
        return;
    }

    std::string model;
    std::string runtime;
    std::string precision;
    std::string version;
    std::string chipset;
    std::string source;
    try {
        model     = body.value("model", "");
        runtime   = body.value("runtime", "");
        precision = body.value("precision", "float");
        version   = body.value("version", "");
        chipset   = body.value("chipset", "");
        source    = body.value("source", "aihub");
    } catch (const std::exception& e) {
        callback(errorResp(
            std::string("Request fields must be strings: ") + e.what(),
            k400BadRequest));
        return;
    }

    if (model.empty()) {
        callback(errorResp("'model' is required.", k400BadRequest));
        return;
    }
    if (hasWhitespace(model)) {
        callback(errorResp("'model' must not contain whitespace.", k400BadRequest));
        return;
    }
    if (hasUnsafePathSegment(model)) {
        callback(errorResp("'model' contains an unsafe path segment.", k400BadRequest));
        return;
    }
    if (source != "aihub" && source != "geniex") {
        callback(errorResp("'source' must be 'aihub' or 'geniex'.", k400BadRequest));
        return;
    }
    // 'runtime' is required only for the aihub S3 path (it is part of the asset
    // URL). GenieX resolves the runtime itself from the model repo.
    const std::string models_dir = modelsDir();

    if (source == "aihub" && runtime.empty()) {
        callback(errorResp("'runtime' is required.", k400BadRequest));
        return;
    }
    // litert-lm HF repos publish one file per chipset variant — without a
    // chipset, the HF-direct fallback downloader would fetch every variant.
    if ((runtime == "litert-lm" || runtime == "litert_lm") && chipset.empty()) {
        callback(errorResp("'chipset' is required when runtime is 'litert-lm'.", k400BadRequest));
        return;
    }

    // If version not specified, fetch latest from PyPI (aihub path only —
    // GenieX does not use qai-hub-models package versions).
    if (source == "aihub" && version.empty()) {
        try {
            auto versions = AiHubClient::fetchVersions();
            if (versions.empty()) {
                callback(errorResp("Could not determine latest version from PyPI.", k502BadGateway));
                return;
            }
            version = versions.front();
        } catch (const std::exception& e) {
            callback(errorResp(
                std::string("Failed to fetch version list: ") + e.what(),
                k502BadGateway));
            return;
        }
    }

    // Reject early if the AI-Hub bundle dir already exists, instead of wasting
    // a full download — GenieX handles idempotency itself (pull.rs).
    if (source == "aihub") {
        std::string dest_path = admin::expectedInstallPath(
            models_dir, source, model, runtime, precision, chipset);
        if (fs::exists(dest_path)) {
            callback(errorResp(
                "Model already installed at " + dest_path
                    + " — delete it first (DELETE /admin/models/{model_id}) to re-fetch.",
                k409Conflict));
            return;
        }
    }

    admin::pruneStaleDownloadLocks(models_dir);

    fs::path lock_path = admin::downloadLockPath(
        models_dir, source, model, runtime, precision, chipset);
    std::string lock_error;
    auto& registry = ModelFetchJobRegistry::getInstance();
    registry.pruneOldJobs();
    const size_t max_active = maxConcurrentDownloads();
    size_t active_count = 0;
    auto job = registry.createIfBelowLimit(
        model, runtime, precision, version, chipset, source,
        max_active, active_count);
    if (!job) {
        callback(jsonResp({
            {"error", "Maximum concurrent model downloads reached."},
            {"active_downloads", active_count},
            {"max_concurrent_downloads", max_active},
        }, k409Conflict));
        return;
    }

    // Capture job_id for the response (job ptr is moved into the thread)
    std::string job_id = job->job_id;

    admin::LockJson existing_lock;
    if (!admin::createDownloadLock(
            lock_path,
            admin::buildNewDownloadLockJson(
                models_dir, job_id, source, model, runtime, precision, version,
                chipset, "pending"),
            lock_error,
            &existing_lock)) {
        job->setError(lock_error);
        job->setStatus(FetchStatus::FAILED);
        json resp = {{"error", lock_error}};
        if (!existing_lock.empty()) {
            resp["details"] = {{"lock_file", lock_path.string()}, {"lock", existing_lock}};
        }
        callback(jsonResp(resp, k409Conflict));
        return;
    }

    // Lock is already created; if thread construction itself fails, remove it
    // so a stale pending lock doesn't block future fetches.
    try {
        std::thread worker([job, model, runtime, precision, version, chipset,
                            source, lock_path, models_dir]() {
            const std::string tmp_dir    = tmpDownloadDir();
            const std::string asset_rt   = assetRuntime(runtime);

            try {
                if (source == "geniex") {
                    // ── GenieX path: delegate to the native SDK ────────────────
                    // SDK resolves the hub, writes bundle+manifest; falls back
                    // to HfDirectClient for unrecognized file formats.
                    job->setStatus(FetchStatus::DOWNLOADING);
                    admin::requireMinimumFreeSpace(models_dir, "GENAI_MODELS_DIR");
                    std::string lock_error;
                    admin::writeJsonFile(
                        lock_path,
                        admin::buildUpdatedDownloadLockJson(
                            lock_path, models_dir, job->job_id, source, model,
                            runtime, precision, version, chipset, "downloading"),
                        lock_error);

                    // Skip GenieX if an HF-fallback bundle already exists
                    // (hf_manifest.json) — avoids a redundant re-download.
                    bool use_hf_fallback = false;
                    {
                        fs::path hf_bundle = fs::path(models_dir) / model;
                        if (fs::exists(hf_bundle / "hf_manifest.json")) {
                            use_hf_fallback = true;
                        }
                    }
                    if (!use_hf_fallback) try {
                        GenieXClient::pull(
                            model, precision,
                            GenieXClient::Hub::Auto,   // auto-select hub from repo name
                            chipset, genieXDataDir(),
                            [&job](int64_t done, int64_t total) {
                                job->bytes_downloaded.store(done);
                                job->total_bytes.store(total);
                            });
                    } catch (const GenieXDownloadError& e) {
                        std::string msg = e.what();
                        // GenieX rejects unrecognized formats/gated repos (no
                        // auth) — fall back to direct HF download.
                        if (msg.find("no recognizable model files") != std::string::npos ||
                            msg.find("could not infer manifest") != std::string::npos ||
                            msg.find("HTTP 401") != std::string::npos ||
                            msg.find("HTTP 403") != std::string::npos) {
                            std::cout << "[AdminController] GenieX cannot handle repo '"
                                      << model << "' (" << msg
                                      << ") — falling back to HF direct download\n";
                            use_hf_fallback = true;
                        } else {
                            throw;  // network error → propagate
                        }
                    }

                    if (use_hf_fallback) {
                        // HF fallback installs under models_dir/<org>/<repo>,
                        // same path GenieX uses.
                        fs::path hf_install = fs::path(models_dir) / model;
                        {
                            admin::LockJson updated = admin::buildUpdatedDownloadLockJson(
                                lock_path, models_dir, job->job_id, source, model,
                                runtime, precision, version, chipset, "downloading");
                            updated["target_path"] = hf_install.string();
                            if (!admin::writeJsonFile(lock_path, updated, lock_error)) {
                                LOG_WARN << "[AdminController] HF fallback: failed to update "
                                         << "lock target_path before download: " << lock_error;
                            }
                        }

                        HfDirectClient::pull(
                            model, models_dir, chipset,
                            [&job](int64_t done, int64_t total) {
                                job->bytes_downloaded.store(done);
                                job->total_bytes.store(total);
                            });

                        // scanModelBundles picks up hf_manifest.json and
                        // registers the model; resolve installed_id from it.
                        job->setStatus(FetchStatus::EXTRACTING);
                        {
                            admin::LockJson updated = admin::buildUpdatedDownloadLockJson(
                                lock_path, models_dir, job->job_id, source, model,
                                runtime, precision, version, chipset, "extracting");
                            updated["target_path"] = hf_install.string();
                            if (!admin::writeJsonFile(lock_path, updated, lock_error)) {
                                LOG_WARN << "[AdminController] HF fallback: failed to update "
                                         << "lock status to extracting: " << lock_error;
                            }
                        }
                        ModelConfigManager::getInstance().scanModelBundles();

                        // Resolve the registered id from the scan result — HF
                        // fallback ids include the ModelFile quant key.
                        std::string hf_id = findRegisteredModelIdByPath(hf_install, "");
                        if (hf_id.empty()) {
                            throw std::runtime_error(
                                "HF fallback: model installed at " + hf_install.string() +
                                " but not found in registry after scan");
                        }

                        // Back-fill runtime from registry so the response
                        // shows the actual runtime (e.g. "litert_lm").
                        {
                            const ModelConfig* cfg =
                                ModelConfigManager::getInstance().getModelConfig(hf_id);
                            if (cfg && !cfg->runtime.empty()) job->runtime = cfg->runtime;
                        }

                        job->setInstalled(hf_id, hf_install.string());
                        job->setStatus(FetchStatus::DONE);
                        admin::removeDownloadLock(lock_path);
                        std::cout << "[AdminController] HF direct model installed: "
                                  << hf_id << " at " << hf_install.string() << "\n";
                        return;
                    }

                    // ── Hot-reload model registry ──────────────────────────────
                    job->setStatus(FetchStatus::EXTRACTING);
                    admin::writeJsonFile(
                        lock_path,
                        admin::buildUpdatedDownloadLockJson(
                            lock_path, models_dir, job->job_id, source, model,
                            runtime, precision, version, chipset, "extracting"),
                        lock_error);
                    ModelConfigManager::getInstance().scanModelBundles();

                    // Detect cache hit: SDK skipped download (file present)
                    if (job->bytes_downloaded.load() == 0) {
                        job->setCachedMessage("loaded from local cache, no download needed");
                    }

                    // Resolve the installed paths from the SDK.
                    GenieXClient::ModelPaths paths = GenieXClient::getPaths(model);

                    // Best-effort F32->BF16/F16 mmproj upgrade; failure here
                    // must never fail the fetch job.
                    try {
                        maybeUpgradeMmprojPrecision(model, paths.model_dir, paths.mmproj_path);
                    } catch (const std::exception& e) {
                        std::cout << "[AdminController] mmproj upgrade: unexpected exception, "
                                     "ignoring: " << e.what() << "\n";
                    }

                    // Best-effort: write ClipNpu/FlashAttnType policy into
                    // geniex.json for VLM bundles, based on model family.
                    try {
                        maybeApplyClipEnginePolicy(model, paths.model_dir, paths.mmproj_path);
                    } catch (const std::exception& e) {
                        std::cout << "[AdminController] CLIP engine policy: unexpected exception, "
                                     "ignoring: " << e.what() << "\n";
                    }

                    std::string rt = paths.plugin_id.empty() ? "qairt" : paths.plugin_id;
                    std::string mname = paths.model_name.empty() ? model : paths.model_name;
                    // Normalise mname: keep only the leaf after the last '/'
                    if (auto slash = mname.find_last_of('/'); slash != std::string::npos)
                        mname = mname.substr(slash + 1);

                    // Prefer the id scanModelBundles registered (includes
                    // precision suffix) over the legacy mname+rt form.
                    std::string registered_id;
                    {
                        std::string prec_lower = precision;
                        for (auto& c : prec_lower) c = static_cast<char>(std::tolower(c));
                        // normalizeRuntime strips separators: "llama_cpp" ->
                        // "llamacpp".
                        std::string rt_norm = rt;
                        rt_norm.erase(std::remove(rt_norm.begin(), rt_norm.end(), '_'), rt_norm.end());
                        std::string candidate = mname + "-" + prec_lower + "-" + rt_norm;
                        if (ModelConfigManager::getInstance().getModelConfig(candidate)) {
                            registered_id = candidate;
                        } else {
                            // Fallback: mname-rt (non-GGUF or precision not
                            // in ModelFile).
                            registered_id = mname + "-" + rt_norm;
                        }
                    }

                    // Confirm registration via bundle_path — also resolves
                    // qairt bundles whose config_file lives under /tmp/configs.
                    std::string verified_id = findRegisteredModelIdByPath(
                        paths.model_dir, registered_id, precision);

                    if (!verified_id.empty()) {
                        registered_id = verified_id;
                    }

                    // registered_id must exist in the registry, else the model
                    // installed on disk was never picked up by the scan.
                    if (!ModelConfigManager::getInstance().getModelConfig(registered_id)) {
                        throw std::runtime_error(
                            "GenieX model installed at " + paths.model_dir +
                            " but id '" + registered_id + "' not found in registry after scan");
                    }

                    // Back-fill runtime from registry.
                    {
                        const ModelConfig* cfg =
                            ModelConfigManager::getInstance().getModelConfig(registered_id);
                        if (cfg && !cfg->runtime.empty()) job->runtime = cfg->runtime;
                    }

                    job->setInstalled(registered_id, paths.model_dir);
                    job->setStatus(FetchStatus::DONE);
                    admin::removeDownloadLock(lock_path);

                    std::cout << "[AdminController] GenieX model installed: "
                              << registered_id << " at " << paths.model_dir << "\n";
                    return;
                }

                // ── AI-Hub path (default): direct S3 download ──────────────────
                // ── Step 1: Resolve S3 URL ─────────────────────────────────────
                std::string url = AiHubClient::resolveUrl(
                    model, asset_rt, precision, version, chipset);
                int64_t zip_bytes = AiHubClient::contentLength(url);
                admin::requireAiHubFreeSpace(tmp_dir, models_dir, zip_bytes);

                // ── Step 2: Download ZIP ───────────────────────────────────────
                job->setStatus(FetchStatus::DOWNLOADING);
                std::string lock_error;
                admin::writeJsonFile(
                    lock_path,
                    admin::buildUpdatedDownloadLockJson(
                        lock_path, models_dir, job->job_id, source, model,
                        runtime, precision, version, chipset, "downloading"),
                    lock_error);

                std::string zip_filename = model + "-" + asset_rt + "-" + precision;
                if (!chipset.empty()) zip_filename += "-" + chipset;
                zip_filename += "-v" + version + ".zip";

                std::string zip_path = tmp_dir + "/" + zip_filename + ".partial-" + job->job_id;
                fs::create_directories(tmp_dir);

                // Remove a stale per-job partial file, reused after a
                // process restart or retry.
                if (fs::exists(zip_path)) {
                    fs::remove(zip_path);
                }

                AiHubClient::download(
                    url, zip_path,
                    [&job](int64_t done, int64_t total) {
                        job->bytes_downloaded.store(done);
                        job->total_bytes.store(total);
                    });

                // ── Step 3: Extract ZIP ────────────────────────────────────────
                job->setStatus(FetchStatus::EXTRACTING);
                admin::writeJsonFile(
                    lock_path,
                    admin::buildUpdatedDownloadLockJson(
                        lock_path, models_dir, job->job_id, source, model,
                        runtime, precision, version, chipset, "extracting"),
                    lock_error);

                // Destination directory name mirrors the ZIP filename
                // without .zip, e.g. nomic_embed_text-qnn_dlc-float/
                std::string dest_name = model + "-" + asset_rt + "-" + precision;
                if (!chipset.empty()) dest_name += "-" + chipset;
                std::string dest_path = models_dir + "/" + dest_name;

                std::string extracted = AiHubClient::extractZip(zip_path, dest_path);

                // Clean up ZIP
                fs::remove(zip_path);

                // Validate ZIP contents — abort if no model manifest found
                {
                    static const std::vector<std::string> kManifestFiles = {
                        "metadata.json", "geniex.json", "model_config.json"
                    };
                    bool has_manifest = false;
                    for (const auto& f : kManifestFiles)
                        if (fs::exists(fs::path(extracted) / f)) { has_manifest = true; break; }
                    if (!has_manifest) {
                        std::error_code cleanup_ec;
                        fs::remove_all(extracted, cleanup_ec);
                        throw std::runtime_error(
                            "Extracted ZIP has no model manifest in " + extracted);
                    }
                }

                // AI Hub's metadata.json has no "model_type" — backfill it
                // before the scan, so predictive bundles aren't misclassified.
                fs::path extracted_meta = fs::path(extracted) / "metadata.json";
                if (fs::exists(extracted_meta)) {
                    backfillModelType(extracted_meta);
                }

                // ── Step 4: Hot-reload model registry ─────────────────────────
                ModelConfigManager::getInstance().scanModelBundles();

                // Determine the installed id from metadata.json; must match
                // ModelConfigManager's "{model_id}-{runtime}-{precision}" key.
                std::string installed_id = model + "-" + asset_rt + "-" + precision;
                fs::path meta_path = fs::path(extracted) / "metadata.json";
                if (fs::exists(meta_path)) {
                    try {
                        std::ifstream f(meta_path);
                        json meta = json::parse(f);
                        std::string mid = meta.value("model_id", model);
                        std::string rt  = normalizeRuntimeTag(meta.value("runtime", asset_rt));
                        std::string prec = normalizePrecisionTag(meta.value("precision", precision));
                        installed_id = mid + "-" + rt + "-" + prec;
                    } catch (...) {}
                }

                // Confirm model was actually registered (handles scan race).
                requireRegisteredModelId(installed_id);

                job->setInstalled(installed_id, extracted);
                job->setStatus(FetchStatus::DONE);

                std::cout << "[AdminController] Model installed: " << installed_id
                          << " at " << extracted << "\n";
                admin::removeDownloadLock(lock_path);

            } catch (const std::exception& e) {
                job->setError(e.what());
                job->setStatus(FetchStatus::FAILED);
                std::error_code cleanup_ec;
                if (source == "aihub") {
                    // Clean partial ZIP
                    std::string asset_rt = assetRuntime(runtime);
                    std::string zip_filename = model + "-" + asset_rt + "-" + precision;
                    if (!chipset.empty()) zip_filename += "-" + chipset;
                    zip_filename += "-v" + version + ".zip.partial-" + job->job_id;
                    fs::remove(fs::path(tmp_dir) / zip_filename, cleanup_ec);
                    if (cleanup_ec) {
                        LOG_WARN << "[AdminController] Failed to clean partial AI Hub ZIP "
                                 << (fs::path(tmp_dir) / zip_filename).string()
                                 << ": " << cleanup_ec.message();
                    }
                    // Clean the partial bundle dir if extraction left no
                    // valid manifest (i.e. was incomplete).
                    std::string dest_name = model + "-" + asset_rt + "-" + precision;
                    if (!chipset.empty()) dest_name += "-" + chipset;
                    fs::path dest_bundle = fs::path(models_dir) / dest_name;
                    if (fs::exists(dest_bundle, cleanup_ec)) {
                        bool has_manifest = fs::exists(dest_bundle / "metadata.json") ||
                                            fs::exists(dest_bundle / "geniex.json") ||
                                            fs::exists(dest_bundle / "model_config.json");
                        if (!has_manifest) {
                            fs::remove_all(dest_bundle, cleanup_ec);
                            if (cleanup_ec) {
                                LOG_WARN << "[AdminController] Failed to clean partial bundle "
                                         << dest_bundle.string() << ": " << cleanup_ec.message();
                            } else {
                                LOG_INFO << "[AdminController] Cleaned partial bundle: "
                                         << dest_bundle.string();
                            }
                        }
                    }
                } else if (source == "geniex") {
                    // GenieX may leave empty dirs/lock files on failure; no
                    // manifest means incomplete, so remove for a clean retry.
                    auto cleanBundleIfEmpty = [&](const fs::path& bundle) {
                        if (!fs::exists(bundle, cleanup_ec)) return;
                        bool has_manifest = fs::exists(bundle / "geniex.json") ||
                                            fs::exists(bundle / "hf_manifest.json") ||
                                            fs::exists(bundle / "metadata.json");
                        if (!has_manifest) {
                            fs::remove_all(bundle, cleanup_ec);
                            if (!cleanup_ec) {
                                LOG_INFO << "[AdminController] Cleaned incomplete GenieX bundle: "
                                         << bundle.string();
                            } else {
                                LOG_WARN << "[AdminController] Failed to clean incomplete GenieX bundle "
                                         << bundle.string() << ": " << cleanup_ec.message();
                            }
                        }
                    };
                    // Clean both the current and legacy double-nested install
                    // paths, for bundles downloaded before this fix.
                    cleanBundleIfEmpty(fs::path(models_dir) / model);
                    cleanBundleIfEmpty(fs::path(models_dir) / "models" / model);
                    // Also remove empty parent org directories left behind,
                    // under both the current and legacy nested locations.
                    for (const fs::path& org_dir :
                         {(fs::path(models_dir) / model).parent_path(),
                          (fs::path(models_dir) / "models" / model).parent_path()}) {
                        if (fs::exists(org_dir, cleanup_ec)) {
                            bool org_empty = true;
                            for (const auto& e : fs::directory_iterator(org_dir, cleanup_ec))
                                { org_empty = false; break; }
                            if (org_empty) fs::remove(org_dir, cleanup_ec);
                        }
                    }
                }
                LOG_ERROR << "[AdminController] Model fetch failed"
                          << " job_id=" << job->job_id
                          << " source=" << source
                          << " model=" << model
                          << " runtime=" << runtime
                          << " precision=" << precision
                          << " version=" << version
                          << " chipset=" << chipset
                          << " error=" << e.what();
                admin::removeDownloadLock(lock_path);
            }
        });
        worker.detach();
    } catch (const std::exception& e) {
        job->setError(e.what());
        job->setStatus(FetchStatus::FAILED);
        admin::removeDownloadLock(lock_path);
        callback(errorResp(
            std::string("Failed to start model download worker: ") + e.what(),
            k500InternalServerError));
        return;
    }

    // Return 202 Accepted immediately
    callback(jsonResp({
        {"job_id", job_id},
        {"status", "pending"},
        {"model",  model},
        {"runtime", runtime},
        {"precision", precision},
        {"version", version},
        {"source", source}
    }, k202Accepted));
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /admin/models/fetch/{job_id}
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::getFetchJob(const HttpRequestPtr& req,
                                   std::function<void(const HttpResponsePtr&)>&& callback,
                                   const std::string& job_id) {
    if (!checkAuth(req, callback)) return;

    auto job = ModelFetchJobRegistry::getInstance().get(job_id);
    if (!job) {
        callback(errorResp("Job not found: " + job_id, k404NotFound));
        return;
    }

    callback(jsonResp(job->toJson()));
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /admin/models/reload
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::reloadModels(const HttpRequestPtr& req,
                                    std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!checkAuth(req, callback)) return;

    ModelConfigManager::getInstance().scanModelBundles();

    auto models = ModelConfigManager::getInstance().getAvailableModels();
    json arr = json::array();
    for (const auto& m : models) {
        arr.push_back(modelSummaryJson(m));
    }
    callback(jsonResp({{"reloaded", true}, {"models", arr}}));
}

// GET /admin/models
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::listModels(const HttpRequestPtr& req,
                                  std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!checkAuth(req, callback)) return;

    auto models = ModelConfigManager::getInstance().getAvailableModels();

    json arr = json::array();
    for (const auto& m : models) {
        json entry = modelSummaryJson(m);
        if (!m.config_file.empty()) {
            entry["file"] = fs::path(m.config_file).filename().string();
        }
        arr.push_back(entry);
    }

    callback(jsonResp(arr));
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /admin/models/{model_id}
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::getModel(const HttpRequestPtr& req,
                                std::function<void(const HttpResponsePtr&)>&& callback,
                                const std::string& model_id) {
    if (!checkAuth(req, callback)) return;

    const ModelConfig* m = ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!m) {
        callback(errorResp("Model not found: " + model_id, k404NotFound));
        return;
    }

    callback(jsonResp(modelSummaryJson(*m, true)));
}

// ─────────────────────────────────────────────────────────────────────────────
// DELETE /admin/models/{model_id}
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::deleteModel(const HttpRequestPtr& req,
                                   std::function<void(const HttpResponsePtr&)>&& callback,
                                   const std::string& model_id) {
    if (!checkAuth(req, callback)) return;

    const ModelConfig* m = ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!m) {
        callback(errorResp("Model not found: " + model_id, k404NotFound));
        return;
    }

    // Recursively scan models_dir for the metadata.json matching this
    // model_id — nested GenieX bundles are 2+ levels deep, not top-level.
    std::string models_dir = modelsDir();
    std::string bundle_to_delete;

    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(models_dir, ec)) {
        if (!entry.is_directory()) continue;
        fs::path meta = entry.path() / "metadata.json";
        if (!fs::exists(meta)) continue;
        try {
            std::ifstream f(meta);
            json metadata = json::parse(f);
            std::string mid = metadata.value("model_id", "");
            std::string rt  = metadata.value("runtime", "genie");
            std::string prec = metadata.value("precision", "float");
            if ((mid + "-" + rt + "-" + prec) == model_id) {
                bundle_to_delete = entry.path().string();
                break;
            }
        } catch (...) {}
    }

    if (bundle_to_delete.empty()) {
        // GGUF/bare-file fallback: config_file is the .gguf file itself, so
        // its parent dir is the bundle — verify it's under models_dir.
        fs::path cfg(m->config_file);
        fs::path candidate = cfg.parent_path();
        fs::path models_path(models_dir);
        // Ensure candidate is under models_dir and is not models_dir itself
        if (isPathInsideDirectory(candidate, models_path)) {
            bundle_to_delete = candidate.lexically_normal().string();
        }
    }

    if (bundle_to_delete.empty()) {
        // Still not found — rescan to sync in-memory registry and report
        ModelConfigManager::getInstance().scanModelBundles();
        callback(errorResp("Model not found on disk: " + model_id, k404NotFound));
        return;
    }

    // Safety check: bundle_to_delete must stay under models_dir.
    {
        fs::path bundle_path = fs::path(bundle_to_delete).lexically_normal();
        fs::path models_path = fs::path(models_dir).lexically_normal();
        if (!isPathInsideDirectory(bundle_path, models_path)) {
            LOG_ERROR << "[AdminController] Refusing to delete unsafe path: "
                      << bundle_path.string() << " (models_dir="
                      << models_path.string() << ")";
            callback(errorResp("Unsafe delete path rejected: " + bundle_path.string(),
                               k500InternalServerError));
            return;
        }
        LOG_INFO << "[AdminController] Will delete bundle: " << bundle_path.string();
    }

    fs::path blocking_lock_path;
    admin::LockJson blocking_lock;
    admin::pruneStaleDownloadLocks(models_dir);

    if (admin::findBlockingLock(
            models_dir, bundle_to_delete, true, blocking_lock_path, blocking_lock)) {
        callback(jsonResp({
            {"error", "Model is currently locked by an active download or use lease."},
            {"details", {
                {"lock_file", blocking_lock_path.string()},
                {"lock", blocking_lock},
            }},
        }, k409Conflict));
        return;
    }

    // GenieX GGUF bundles share one dir across precisions — remove only this
    // .gguf and its ModelFile entry; drop the dir once none remain downloaded.
    fs::path geniex_json_path = fs::path(bundle_to_delete) / "geniex.json";
    std::error_code rm_ec;
    bool geniex_bundle = fs::exists(geniex_json_path);

    if (geniex_bundle) {
        // Remove only the specific .gguf file named in config_file
        fs::path gguf_file(m->config_file);
        if (fs::exists(gguf_file)) {
            fs::remove(gguf_file, rm_ec);
            if (rm_ec) {
                callback(errorResp(
                    "Failed to remove GGUF file: " + rm_ec.message(),
                    k500InternalServerError));
                return;
            }
            LOG_INFO << "[AdminController] Removed GGUF file: " << gguf_file;
        }

        // Update geniex.json: remove this quant key from ModelFile
        try {
            std::ifstream fi(geniex_json_path);
            json manifest = json::parse(fi);
            fi.close();

            auto& model_file = manifest["ModelFile"];
            if (model_file.is_object()) {
                // Find and remove the key whose Name matches the deleted file
                std::string fname = gguf_file.filename().string();
                for (auto it = model_file.begin(); it != model_file.end(); ++it) {
                    if (it.value().value("Name", "") == fname) {
                        // Mark not downloaded so GenieX re-downloads next
                        // time, instead of treating this as a cache hit.
                        it.value()["Downloaded"] = false;
                        break;
                    }
                }
            }

            std::ofstream fo(geniex_json_path);
            fo << manifest.dump(2);
        } catch (const std::exception& e) {
            LOG_WARN << "[AdminController] Could not update geniex.json: " << e.what();
        }

        // Check whether any downloaded precisions remain (Downloaded=true,
        // file exists).
        bool any_remaining = false;
        try {
            std::ifstream fi(geniex_json_path);
            json manifest = json::parse(fi);
            auto& mf = manifest["ModelFile"];
            if (mf.is_object()) {
                for (const auto& [k, v] : mf.items()) {
                    if (!v.value("Downloaded", false)) continue;
                    std::string fname = v.value("Name", "");
                    if (fname.empty()) continue;
                    if (fs::exists(fs::path(bundle_to_delete) / fname)) {
                        any_remaining = true;
                        break;
                    }
                }
            }
        } catch (...) {}

        if (!any_remaining) {
            fs::remove_all(bundle_to_delete, rm_ec);
            LOG_INFO << "[AdminController] Removed empty GenieX bundle: " << bundle_to_delete;
        }
    } else {
        // aihub / bare bundle — remove the whole directory as before
        fs::remove_all(bundle_to_delete, rm_ec);
    }

    if (rm_ec) {
        callback(errorResp(
            "Failed to remove model directory: " + rm_ec.message(),
            k500InternalServerError));
        return;
    }

    // Hot-reload model registry
    ModelConfigManager::getInstance().scanModelBundles();

    std::cout << "[AdminController] Deleted model: " << model_id
              << " (" << bundle_to_delete << ")\n";

    callback(jsonResp({
        {"deleted",    model_id},
        {"directory",  bundle_to_delete},
    }));
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /admin/models/versions
// ─────────────────────────────────────────────────────────────────────────────
void AdminController::listVersions(const HttpRequestPtr& req,
                                    std::function<void(const HttpResponsePtr&)>&& callback) {
    if (!checkAuth(req, callback)) return;

    try {
        auto versions = AiHubClient::fetchVersions();
        json arr = json::array();
        for (const auto& v : versions) arr.push_back(v);
        callback(jsonResp({{"versions", arr}}));
    } catch (const std::exception& e) {
        callback(errorResp(
            std::string("Failed to fetch versions: ") + e.what(),
            k502BadGateway));
    }
}
