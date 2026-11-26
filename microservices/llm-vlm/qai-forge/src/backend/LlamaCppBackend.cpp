// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// LlamaCppBackend — qai_forge::IGenerativeBackend implementation wrapping the direct-
// libllama llamacpp-inference-worker subprocess (no llama-server, no HTTP).
// Mirrors LiteRTLMBackend's structure.
// -----------------------------------------------------------------------------

#ifdef QAI_FORGE_BUILD_LLAMACPP

#include "qai_forge/backend/LlamaCppBackend.h"
#include "qai_forge/execution/LlamaCppLaunchOptions.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/MediaUtils.h"
#include "qai_forge/utils/Logger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

// -----------------------------------------------------------------------------
// Construction
// -----------------------------------------------------------------------------

LlamaCppBackend::LlamaCppBackend() = default;

// -----------------------------------------------------------------------------
// worker() — lazy-initialize the LlamaCppWorkerManager
// -----------------------------------------------------------------------------

LlamaCppWorkerManager& LlamaCppBackend::worker() {
    if (!worker_) {
        worker_ = std::make_unique<LlamaCppWorkerManager>();
    }
    return *worker_;
}

// -----------------------------------------------------------------------------
// capabilities()
// -----------------------------------------------------------------------------

BackendCapabilities LlamaCppBackend::capabilities() const {
    auto& cfg = ModelConfigManager::getInstance();
    return BackendCapabilities{
        // Full merged message history is re-rendered every EXECUTE; with KV
        // reuse on, the worker keeps the matching prefix per session and
        // decodes only the rest (off: KV cleared at the start of each EXECUTE).
        .context_strategy             = ContextStrategy::FULL_RECOMPUTE,
        .context_window               = current_model_id_.empty()
                                            ? 4096
                                            : cfg.getContextSize(current_model_id_),
        .compaction_threshold         = 0.70f,
        // One request at a time per worker (matches today's --parallel 1).
        .concurrency_model            = ConcurrencyModel::EXCLUSIVE,
        .max_concurrent               = 1,
        .backend_filters_think_tokens = false,
        // SAVE_KV/RESTORE_KV are stubbed (ack with READY, no-op) in the MVP worker.
        .supports_kv_save_restore     = false,
    };
}

void LlamaCppBackend::loadModel(
    const qai_forge::execution::RuntimeLaunchRequest& request) {
    loadModel(request.model_id, request.execution_plan);
}

void LlamaCppBackend::loadModel(
    const std::string& model_id,
    const qai_forge::execution::ExecutionPlan& plan) {
    // Resolves the Hexagon endpoint selector encoded in the plan (e.g.
    // "HTP1:0") into {"llamacpp":{"hexagon_devices": ...}} and stashes it on
    // the worker manager; startWorker() merges it into the outgoing INIT
    // command, and the worker sets GGML_HEXAGON_DEVICES from it before
    // loading the model.
    worker().setInitOptions(
        qai_forge::execution::LlamaCppLaunchOptions::toInitOptions(plan));
    // plan.priority intentionally unused — llama.cpp/ggml-hex has no native
    // priority primitive to map to.
    loadModel(model_id);
}

// -----------------------------------------------------------------------------
// writeWorkerConfigFile() — synthesize the JSON sidecar the worker's
// loadModel() parses. ModelConfigManager's GGUF auto-discovery sets
// ModelConfig::config_file to the raw .gguf path directly (there is no
// processed-bundle step for bare .gguf files), so this backend has to
// produce the sidecar itself rather than read one written elsewhere.
// -----------------------------------------------------------------------------

std::string LlamaCppBackend::writeWorkerConfigFile(const std::string& model_id,
                                                    const ModelConfig& model_config) {
    const fs::path dir = "/tmp/configs";
    std::error_code ec;
    fs::create_directories(dir, ec);

    const fs::path sidecar_path = dir / (model_id + ".llamacpp.json");

    // Default 999 (all layers); per-model GpuLayers overrides it; the
    // GENAI_LLAMACPP_NGL number overrides both. "auto" lets the worker measure
    // (unless the model sets GpuLayers).
    int n_gpu_layers = 999;
    if (model_config.gpu_layers.has_value()) {
        n_gpu_layers = model_config.gpu_layers.value();
    }
    bool ngl_auto = false;
    bool ngl_auto_cached = false;
    const char* ngl_env = std::getenv("GENAI_LLAMACPP_NGL");
    if (ngl_env) {
        std::string ngl_text(ngl_env);
        std::transform(ngl_text.begin(), ngl_text.end(), ngl_text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ngl_text == "auto") {
            ngl_auto = !model_config.gpu_layers.has_value();
            // Reuse a layer count measured by an earlier load (skips probing).
            const int cached = ngl_auto
                ? ModelConfigManager::getInstance().getCachedGpuLayers(model_id) : 0;
            if (cached > 0) {
                n_gpu_layers = cached;
                ngl_auto_cached = true;
            }
        } else {
            try {
                n_gpu_layers = std::stoi(ngl_env);
            } catch (...) {}
        }
    }
    ngl_auto_in_use_ = ngl_auto;
    LOG_INFO("[LlamaCppBackend] writeWorkerConfigFile: model=" << model_id
             << " n_gpu_layers="
             << (ngl_auto_cached ? std::to_string(n_gpu_layers) + " (cached auto result)"
                 : ngl_auto ? std::string("auto") : std::to_string(n_gpu_layers))
             << " (GENAI_LLAMACPP_NGL=" << (ngl_env ? ngl_env : "<unset>") << ")");

    json cfg = {
        {"model_path", model_config.config_file},
        {"context_size", model_config.context_size},
        {"n_gpu_layers", n_gpu_layers},
    };
    if (ngl_auto && !ngl_auto_cached) {
        cfg["n_gpu_layers_auto"] = true;
    }
    if (model_config.model_type == "decision") {
        cfg["decision_model"] = true;
    }
    // Model-metadata overrides in llama.cpp --override-kv syntax, e.g.
    // lfm2moe.expert_used_count=int:3. Keys a model does not have are ignored.
    if (const char* kv_env = std::getenv("GENAI_LLAMACPP_KV_OVERRIDES");
        kv_env && kv_env[0] != '\0') {
        cfg["kv_overrides"] = kv_env;
        LOG_INFO("[LlamaCppBackend] KV overrides: " << kv_env);
    }
    if (!model_config.mmproj_path.empty()) {
        cfg["mmproj_path"] = model_config.mmproj_path;
        // Unset ClipNpu (bundle predates this feature) defaults to CPU.
        cfg["clip_npu"] = model_config.clip_npu.value_or(false);
        if (!model_config.flash_attn_type.empty()) {
            cfg["flash_attn_type"] = model_config.flash_attn_type;
        }
    }
    if (!model_config.tensor_split.empty()) {
        cfg["tensor_split"] = model_config.tensor_split;
    }

    // Per-session KV reuse: manifest KvReuse / NSeqMax, overridden by
    // GENAI_LLAMACPP_KV_REUSE (1 = on) and GENAI_LLAMACPP_N_SEQ_MAX.
    bool kv_reuse = model_config.kv_reuse;
    int n_seq_max = model_config.n_seq_max;
    if (const char* env = std::getenv("GENAI_LLAMACPP_KV_REUSE"); env && env[0] != '\0') {
        const std::string value(env);
        kv_reuse = value == "1";
        if (value != "1" && value != "0") {
            LOG_WARN("[LlamaCppBackend] GENAI_LLAMACPP_KV_REUSE='" << value
                     << "' is not 1 or 0; treating as off");
        }
    }
    if (const char* env = std::getenv("GENAI_LLAMACPP_N_SEQ_MAX"); env && env[0] != '\0') {
        try {
            n_seq_max = std::stoi(env);
        } catch (...) {
            LOG_WARN("[LlamaCppBackend] GENAI_LLAMACPP_N_SEQ_MAX='" << env
                     << "' is not an integer; keeping " << n_seq_max);
        }
    }
    if (n_seq_max > 16) {
        // The worker clamps kv_sessions to 16.
        LOG_WARN("[LlamaCppBackend] N_SEQ_MAX=" << n_seq_max
                 << " exceeds the worker limit of 16; it will be capped");
    }
    kv_reuse_ = kv_reuse;
    if (kv_reuse_) {
        cfg["kv_sessions"] = std::max(1, n_seq_max);
        LOG_INFO("[LlamaCppBackend] KV reuse on: model=" << model_id
                 << " sessions=" << std::max(1, n_seq_max));
    }

    std::ofstream out(sidecar_path);
    if (!out) {
        throw std::runtime_error(
            "[LlamaCppBackend] Failed to write worker config file: " + sidecar_path.string());
    }
    out << cfg.dump(2);
    out.close();

    return sidecar_path.string();
}

// -----------------------------------------------------------------------------
// loadModel()
// -----------------------------------------------------------------------------

void LlamaCppBackend::loadModel(const std::string& model_id) {
    const auto model_config =
        ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!model_config) {
        throw GenAIException(
            GenAIErrorCode::MODEL_NOT_FOUND,
            "Model '" + model_id + "' not found. Check the model registry for available models.");
    }

    // config_file is the raw .gguf path (GGUF auto-discovery), not the
    // sidecar the worker expects — build it here.
    const std::string sidecar_path = writeWorkerConfigFile(model_id, *model_config);

    LOG_INFO("[LlamaCppBackend] loadModel: model=" << model_id
             << " gguf=" << model_config->config_file
             << " config=" << sidecar_path
             << (model_config->mmproj_path.empty()
                     ? ""
                     : " mmproj=" + model_config->mmproj_path));

    ensureWorkerRunning(model_id, sidecar_path, "");
}

// -----------------------------------------------------------------------------
// unloadModel()
//
// force=false (normal drain/eviction): graceful shutdown() sends the
// SHUTDOWN IPC command first. The worker's own exit path then calls
// llama_free()/llama_model_free(), tearing down the ggml-hex HTP0/HTP1
// sessions and releasing their FastRPC/ION REPACK buffers. Skipping this
// (plain SIGKILL) was observed to leak Hexagon DSP memory across reload
// cycles for LFM2.5-8B-A1B's MoE GGUF: a later load with a SMALLER buffer
// request failed where an earlier larger one had succeeded. shutdown()
// still falls back to SIGKILL if the worker does not exit within its
// grace period.
//
// force=true (e.g. cancelSession()'s emergency teardown): keep immediate
// SIGKILL for a guaranteed-fast teardown.
// -----------------------------------------------------------------------------

void LlamaCppBackend::unloadModel(bool force) {
    LOG_INFO("[LlamaCppBackend] unloadModel: model=" << current_model_id_
             << " force=" << (force ? "true" : "false"));

    if (worker_) {
        if (force) {
            worker_->terminateWorker(true);
        } else {
            worker_->shutdown();
        }
        worker_.reset();
    }

    current_model_id_.clear();
    kv_reuse_ = false;
    loaded_worker_supports_image_ = false;
    loaded_worker_supports_audio_ = false;
}

// -----------------------------------------------------------------------------
// ensureWorkerRunning()
// -----------------------------------------------------------------------------

void LlamaCppBackend::ensureWorkerRunning(const std::string& model_id,
                                          const std::string& config_file,
                                          const std::string& sampler_file) {
    const bool model_switch = current_model_id_ != model_id;
    if (model_switch) {
        loaded_worker_supports_image_ = false;
        loaded_worker_supports_audio_ = false;
    }
    current_model_id_ = model_id;
    LOG_DEBUG("[LlamaCppBackend] ensureWorkerRunning: model=" << model_id
              << " config=" << config_file);
    try {
        worker().ensureWorkerRunning(
            model_id,
            config_file,
            sampler_file,
            [this, model_id](const json& ready) {
                loaded_worker_supports_image_ =
                    ready.value("supports_image", false);
                loaded_worker_supports_audio_ =
                    ready.value("supports_audio", false);

                // Admit later replicas against the reported footprint, not the
                // file-size estimate.
                if (ready.contains("memory") && ready["memory"].is_object()) {
                    const json& memory = ready["memory"];
                    const int total_mb = memory.value("total_mb", 0);
                    if (total_mb > 0) {
                        const int previous =
                            ModelConfigManager::getInstance().getMemoryRequirementMb(model_id);
                        ModelConfigManager::getInstance().recordObservedMemoryMb(
                            model_id, total_mb);
                        LOG_INFO("[LlamaCppBackend] Observed footprint: model=" << model_id
                                 << " total=" << total_mb << "MiB (model="
                                 << memory.value("model_mb", 0) << " kv="
                                 << memory.value("kv_mb", 0) << " compute="
                                 << memory.value("compute_mb", 0) << " mmproj="
                                 << memory.value("mmproj_mb", 0)
                                 << "), previous estimate=" << previous << "MiB");

                        // NGL=auto: remember the layer count (persisted).
                        const int gpu_layers = memory.value("n_gpu_layers", 0);
                        if (ngl_auto_in_use_ && gpu_layers > 0) {
                            ModelConfigManager::getInstance().recordAutoGpuLayers(
                                model_id, gpu_layers);
                        }
                    }
                }
            });
    } catch (...) {
        loaded_worker_supports_image_ = false;
        loaded_worker_supports_audio_ = false;
        // Drop a cached layer count that no longer loads so the retry probes.
        if (ngl_auto_in_use_) {
            ModelConfigManager::getInstance().clearCachedGpuLayers(model_id);
        }
        throw;
    }
}

// -----------------------------------------------------------------------------
// generate() — legacy plain-text path, not used by LlamaCppOrchestrator
// -----------------------------------------------------------------------------

void LlamaCppBackend::generate(
    const std::string& event_id,
    const std::string& /*session_id*/,
    const std::string& prompt,
    bool               streaming,
    int                max_tokens,
    float              temperature,
    float              top_p,
    int                top_k,
    float              presence_penalty,
    float              frequency_penalty,
    bool               use_reasoning,
    std::function<void(const IPCTokenEvent&)>  on_token,
    std::function<void(const IPCDoneEvent&)>   on_done,
    std::function<void(const IPCErrorEvent&)>  on_error) {

    // This method should not be used for llama.cpp
    // The orchestrator should use httpPostBlocking/Streaming directly
    (void)event_id; (void)prompt; (void)streaming; (void)max_tokens;
    (void)temperature; (void)top_p; (void)top_k; (void)presence_penalty;
    (void)frequency_penalty; (void)use_reasoning;
    (void)on_token; (void)on_done;

    LOG_ERROR("[LlamaCppBackend] generate() called - use LlamaCppOrchestrator instead");
    IPCErrorEvent error_event;
    error_event.event_id = event_id;
    error_event.message = "LlamaCppBackend::generate() not supported - use httpPostBlocking/Streaming";
    on_error(error_event);
}

// -----------------------------------------------------------------------------
// generateStructured() — structured chat inference
// -----------------------------------------------------------------------------

void LlamaCppBackend::generateStructured(
    const std::string& event_id,
    const std::string& session_id,
    const json& messages,
    const json& tools,
    bool streaming,
    int max_tokens,
    float temperature,
    float top_p,
    int top_k,
    float presence_penalty,
    float frequency_penalty,
    float repetition_penalty,
    std::function<void(const IPCTokenEvent&)> on_token,
    std::function<void(const IPCDoneEvent&)> on_done,
    std::function<void(const IPCErrorEvent&)> on_error,
    const std::vector<qai_forge::media::MediaItem>& media,
    bool enable_thinking) {
    const bool has_audio = std::any_of(
        media.begin(), media.end(), [](const auto& item) {
            return item.kind == qai_forge::media::MediaKind::Audio;
        });
    if (has_audio && !loaded_worker_supports_audio_) {
        IPCErrorEvent error;
        error.event_id = event_id;
        error.session_id = session_id;
        error.message = "Loaded llama.cpp worker does not support audio input.";
        error.code = "unsupported_modality";
        on_error(error);
        return;
    }

    worker().executeStructuredRequest(
        event_id,
        session_id,
        messages,
        tools,
        streaming,
        max_tokens,
        temperature,
        top_p,
        top_k,
        presence_penalty,
        frequency_penalty,
        repetition_penalty,
        std::move(on_token),
        std::move(on_done),
        std::move(on_error),
        media,
        enable_thinking);
}

void LlamaCppBackend::decide(
    const std::string& event_id,
    const std::string& session_id,
    const DecisionInferenceRequest& decision,
    std::function<void(const IPCDoneEvent&)> on_done,
    std::function<void(const IPCErrorEvent&)> on_error) {
    worker().executeDecisionRequest(
        event_id, session_id, decision,
        std::move(on_done), std::move(on_error));
}

// -----------------------------------------------------------------------------
// KV cache operations — RESET is the only meaningful one (MVP: no save/restore)
// -----------------------------------------------------------------------------

void LlamaCppBackend::saveKv(const std::string& name, const std::string& /*session_id*/) {
    LOG_WARN("[LlamaCppBackend] saveKv('" << name << "') not supported (MVP)");
}

void LlamaCppBackend::restoreKv(const std::string& name, const std::string& /*session_id*/) {
    LOG_WARN("[LlamaCppBackend] restoreKv('" << name << "') not supported (MVP)");
}

void LlamaCppBackend::resetKv(const std::string& session_id) {
    try {
        worker().sendReset(session_id);
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppBackend] resetKv failed: " << e.what());
    }
}

// -----------------------------------------------------------------------------
// terminateWorker() / forceKillActiveWorker()
// -----------------------------------------------------------------------------

void LlamaCppBackend::clearSession(const std::string& session_id) {
    // An empty id would make the worker clear every session's KV.
    if (!kv_reuse_ || session_id.empty() || !worker_ || !worker_->isWorkerRunning()) {
        return;
    }
    try {
        worker_->sendReset(session_id);
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppBackend] clearSession failed: session=" << session_id
                 << " error=" << e.what());
    }
}

bool LlamaCppBackend::sendAbort(const std::string& session_id) {
    if (!worker_ || !worker_->isWorkerRunning()) {
        return false;
    }
    try {
        return worker_->sendAbort(session_id);
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppBackend] sendAbort failed: " << e.what());
        return false;
    }
}

void LlamaCppBackend::terminateWorker(bool force) {
    if (worker_) {
        worker_->terminateWorker(force);
    }
    current_model_id_.clear();
    kv_reuse_ = false;
    loaded_worker_supports_image_ = false;
    loaded_worker_supports_audio_ = false;
}

bool LlamaCppBackend::forceKillActiveWorker() {
    // Delegates to the worker manager's native support, fixing the old
    // HTTP-based backend's inability to cancel one in-flight request
    // without killing the whole worker.
    return worker_ && worker_->forceKillActiveWorker();
}

// -----------------------------------------------------------------------------
// isHealthy()
// -----------------------------------------------------------------------------

bool LlamaCppBackend::isHealthy() const {
    return worker_ && worker_->isWorkerRunning();
}

#endif // QAI_FORGE_BUILD_LLAMACPP
