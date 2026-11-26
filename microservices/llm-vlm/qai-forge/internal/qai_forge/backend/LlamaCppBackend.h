// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#ifdef QAI_FORGE_BUILD_LLAMACPP

#include "qai_forge/backend/IGenerativeBackend.h"
#include "qai_forge/decision/DecisionInference.h"
#include "qai_forge/backend/IPlacementAwareGenerativeBackend.h"
#include "qai_forge/execution/ExecutionPlan.h"
#include "qai_forge/utils/MediaUtils.h"
#include "qai_forge/worker/LlamaCppWorkerManager.h"
#include <nlohmann/json.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <functional>
#include <vector>

using json = nlohmann::ordered_json;

struct ModelConfig;  // qai_forge/managers/ModelConfigManager.h

// -----------------------------------------------------------------------------
// LlamaCppBackend — qai_forge::IGenerativeBackend for llama.cpp (direct libllama worker)
//
// Wraps LlamaCppWorkerManager to manage the llamacpp-inference-worker
// subprocess, which links libllama directly (no llama-server, no HTTP/SSE).
//
// Key design decisions:
//   - loadModel() writes a small JSON sidecar file {model_path, context_size,
//     n_gpu_layers, mmproj_path, clip_npu, flash_attn_type, tensor_split}
//     to /tmp/configs — ModelConfigManager's GGUF auto-discovery sets
//     ModelConfig::config_file to the raw .gguf path directly (there is no
//     processed-bundle step for bare .gguf files the way there is for GenIE
//     bundles), so the sidecar has to be synthesized here rather than read
//     from an existing processed config.
//   - unloadModel() always uses SIGKILL (force=true), matching GenIEBackend/
//     LiteRTLMBackend's rationale for clean resource reclamation.
//   - forceKillActiveWorker() delegates to the worker manager's native
//     support — fixes the old HTTP-based backend's inability to cancel a
//     single in-flight request without killing the whole worker.
//   - generateVlm() is left as the qai_forge::IGenerativeBackend default no-op — vision
//     support is reached through generateStructured()'s images parameter
//     instead (mirrors how this backend already bypasses generate() for
//     structured/messages-based requests), since llamacpp requests are
//     always structured, never plain-text prompts.
//
// Environment variable overrides:
//   LLAMACPP_WORKER_BINARY — path to llamacpp-inference-worker binary
//                            (default /usr/local/bin/llamacpp-inference-worker)
// -----------------------------------------------------------------------------

class LlamaCppBackend : public qai_forge::IGenerativeBackend,
                         public IPlacementAwareGenerativeBackend {
public:
    LlamaCppBackend();
    ~LlamaCppBackend() override = default;

    std::string name() const override { return "LlamaCpp"; }
    BackendCapabilities capabilities() const override;

    void loadModel(const std::string& model_id) override;
    void loadModel(
        const qai_forge::execution::RuntimeLaunchRequest& request) override;

    /**
     * Placement-aware overload. llama.cpp Hexagon endpoint selection
     * (GGML_HEXAGON_DEVICES / HTPN:0 expressions) is resolved via
     * LlamaCppLaunchOptions; wiring it into the worker's startWorker()
     * signature is a Phase E worker-protocol change.
     */
    void loadModel(
        const std::string& model_id,
        const qai_forge::execution::ExecutionPlan& plan);

    void unloadModel(bool force = false) override;

    void ensureWorkerRunning(const std::string& model_id,
                            const std::string& config_file,
                            const std::string& sampler_file) override;

    void generate(
        const std::string& event_id,
        const std::string& session_id,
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
        std::function<void(const IPCErrorEvent&)>  on_error) override;

    /**
     * Structured chat inference (messages/tools rendered via the model's own
     * embedded chat template inside the worker). Reached by
     * LlamaCppOrchestrator via dynamic_cast, mirroring
     * LiteRTLMBackend::generateStructured().
     *
     * @param media   Ordered image/audio bytes, forwarded unmodified to the
     *                worker via the shared-memory media_refs mechanism.
     */
    virtual void generateStructured(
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
        const std::vector<qai_forge::media::MediaItem>& media = {},
        bool enable_thinking = true);

    /**
     * Scores a prebuilt decision payload in one pass; reports DONE or ERROR.
     */
    virtual void decide(
        const std::string& event_id,
        const std::string& session_id,
        const DecisionInferenceRequest& decision,
        std::function<void(const IPCDoneEvent&)> on_done,
        std::function<void(const IPCErrorEvent&)> on_error);

    /**
     * No-op: the worker compares each prompt with the cached tokens, so a
     * compacted prompt just shortens the reused prefix.
     */
    void onContextCompacted() override {}

    /** True when the loaded model keeps per-session KV between turns. */
    bool kvReuseEnabled() const noexcept { return kv_reuse_; }

    /**
     * Stops the running generation of one session without killing the worker
     * (the worker polls for ABORT between decode steps), so other sessions
     * keep their KV.
     */
    bool sendAbort(const std::string& session_id) override;

    void saveKv(const std::string& name, const std::string& session_id = "")    override;
    void restoreKv(const std::string& name, const std::string& session_id = "") override;
    void resetKv(const std::string& session_id = "")                            override;

    /** Frees the session's KV slot in the worker (no-op when reuse is off). */
    void clearSession(const std::string& session_id) override;

    void terminateWorker(bool force = false) override;
    bool forceKillActiveWorker() override;

    bool isHealthy() const override;

private:
    LlamaCppBackend(const LlamaCppBackend&)            = delete;
    LlamaCppBackend& operator=(const LlamaCppBackend&) = delete;

    LlamaCppWorkerManager& worker();

    /**
     * Writes the {model_path, context_size, n_gpu_layers, mmproj_path, clip_npu,
     * flash_attn_type, tensor_split} sidecar to /tmp/configs/<model_id>.llamacpp.json
     * for the worker's loadModel() to parse.
     * @return Absolute path to the written sidecar file.
     */
    std::string writeWorkerConfigFile(const std::string& model_id,
                                      const ModelConfig& model_config);

    std::string current_model_id_;
    bool kv_reuse_ = false;
    // The current load uses NGL=auto; the layer count the worker reports is cached.
    bool ngl_auto_in_use_ = false;
    bool loaded_worker_supports_image_ = false;
    bool loaded_worker_supports_audio_ = false;
    std::unique_ptr<LlamaCppWorkerManager> worker_;
};

#endif // QAI_FORGE_BUILD_LLAMACPP
