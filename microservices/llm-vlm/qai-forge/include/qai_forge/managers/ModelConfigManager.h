// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <optional>
#include <unordered_map>
#include <vector>
#include <shared_mutex>
#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// ModelConfig — Pure data record for a single discovered model bundle
//
// This is a plain data struct. It holds no logic, no file handles, and no
// mutable state. It is populated by ModelConfigManager during bundle scanning
// and consumed by the orchestration pipeline (Layer 2) and controllers (Layer 1).
// ─────────────────────────────────────────────────────────────────────────────

struct ModelTensorSpec {
    std::string           name;
    std::vector<int64_t>  shape;
    std::string           dtype;  // "FP32", "INT8", etc.

    // Quantization parameters from metadata.json "quantization_parameters".
    // Defaults are the identity transform (scale=1.0, zero_point=0) for
    // unquantized (e.g. FP32) tensors, so callers can apply
    // (raw - zero_point) * scale unconditionally.
    float   quant_scale      = 1.0f;
    int32_t quant_zero_point = 0;
};

struct ModelConfig {
    std::string id;                         // e.g. "qwen2.5-7b"
    std::string display_name;               // Human-readable name from metadata.json
    std::string config_file;                // Absolute path to the processed genie_config.json in /tmp/configs
    std::string sampler_config_file;        // Absolute path to the processed sampler config (if present)
    std::string bundle_path;                // Absolute path to the on-disk model bundle directory (source of truth for DELETE/lock lookup)
    std::string mmproj_path;                // Absolute path to the paired mmproj GGUF (llama.cpp VLM models), empty if none

    // Policy-driven llama.cpp VLM launch overrides from geniex.json
    // (unset defaults to CPU/disabled).
    std::optional<bool> clip_npu;           // true=CLIP on NPU, false/unset=CPU (default)
    std::string flash_attn_type;            // "auto" | "disabled" | "" (unset, defaults to disabled)
    std::optional<int> gpu_layers;          // per-model n_gpu_layers override, unset if absent
    std::vector<float> tensor_split;        // per-device split ratios, empty if absent
    // Per-session KV reuse. llama.cpp: geniex.json KvReuse / NSeqMax, off by
    // default; n_seq_max is how many sessions keep KV at once (not parallel
    // decoding), each costing a context of KV memory. GenIE LLMs: on by
    // default (metadata genie.kv_reuse = false turns it off); lanes come from
    // batching max-slots.
    bool kv_reuse = false;
    int n_seq_max = 1;

    int context_size = 4096;                // Max context window in tokens (after capping)
    int memory_requirement_mb = 4096;       // Estimated memory footprint in MB
    bool supports_vision = false;           // True for VLM models
    bool supports_audio = false;            // True for models that accept audio input
    int max_audio_duration_ms = 30000;       // Per-clip model limit
    float audio_positions_per_second = 25.0f; // Gemma 4 E4B planning profile
    int image_positions_per_item = 256;      // Preliminary planning profile
    bool supports_streaming = true;
    bool supports_thinking = false;         // True for reasoning models (e.g. DeepSeek-R1, Qwen3)
    std::string thinking_start_tag = "<think>";
    std::string thinking_end_tag = "</think>";
    int default_thinking_budget = 8192;
    json chat_template = json::object();    // Chat template config from metadata.json
    std::optional<json> vision_preprocessing; // VLM-specific preprocessing params

    // Raw Jinja2 chat template string from the bundle's tokenizer_config.json
    // "chat_template" field (standard HuggingFace schema — distinct from the
    // legacy prefix/suffix `chat_template` object above, which comes from a
    // different file with a different, GenIE-private schema; the two can and
    // do coexist in the same bundle). Empty when no tokenizer_config.json is
    // present or it has no "chat_template" field — callers fall back to the
    // legacy chat_template object in that case.
    std::string jinja_chat_template;
    // tokenizer_config.json "bos_token" (e.g. "<bos>"), passed verbatim into
    // minja::chat_template's constructor alongside jinja_chat_template.
    std::string jinja_bos_token;

    // Runtime identifier from metadata.json "runtime" field.
    // Used by BackendFactory to select the correct qai_forge::IGenerativeBackend.
    // Defaults to "genie" for backward compatibility with existing bundles
    // that already have "runtime": "genie" in their metadata.json.
    // Future values: "litert_lm", "onnxrt"
    std::string runtime = "genie";

    // Model kind: generative, predictive, decision (/v1/systemone), or embedding.
    std::string model_type = "generative";

    // Raw GGUF decision type; the worker maps it to llama.cpp enum.
    std::string decision_type;
    // Embedding model metadata.
    int embedding_dimensions = 0;
    std::string pooling_type = "mean";
    bool normalize_embeddings = true;
    bool supports_multimodal_embedding = false;

    // Tensor specs for Predictive AI models (from metadata.json)
    std::vector<ModelTensorSpec> input_specs;
    std::vector<ModelTensorSpec> output_specs;

    // GenIE continuous-batching capacity
    int max_slots = 1;

    // True when the GenIE engine configuration explicitly enables shared-engine
    // operation. Continuous batching requires this so multiple dialogs can
    // share one underlying qualla/QNN engine.
    bool shared_engine = false;

    // Owning bundle's model_id if this is one file of a split multi-file
    // predictive bundle; empty for an ordinary single-file bundle.
    std::string parent;

    // Split file's stem (e.g. "vision_encoder"); empty when parent is empty.
    std::string role;
};

// ─────────────────────────────────────────────────────────────────────────────
// ModelConfigHandle — Immutable ownership handle for a discovered model config
//
// The generation token keeps the discovery generation's on-disk artifact
// tree alive for as long as a caller retains this handle. This prevents a
// concurrent rescan from deleting files (e.g. processed GenIE config JSON)
// still in use by a resident backend or worker.
// ─────────────────────────────────────────────────────────────────────────────
class ModelConfigHandle {
public:
    ModelConfigHandle() = default;

    const ModelConfig* operator->() const noexcept { return config_.get(); }
    const ModelConfig& operator*() const noexcept { return *config_; }
    operator const ModelConfig*() const noexcept { return config_.get(); }
    explicit operator bool() const noexcept {
        return static_cast<bool>(config_);
    }

    // Keeps the immutable discovery generation alive while a caller uses
    // paths derived from this model configuration. Forwarded only to
    // runtime-artifact owners (e.g. GenieConfigMaterializer).
    std::shared_ptr<const void> generationToken() const noexcept {
        return generation_;
    }

private:
    friend class ModelConfigManager;

    ModelConfigHandle(std::shared_ptr<const ModelConfig> config,
                      std::shared_ptr<const void> generation)
        : config_(std::move(config)), generation_(std::move(generation)) {}

    std::shared_ptr<const ModelConfig> config_;
    std::shared_ptr<const void> generation_;
};

// ─────────────────────────────────────────────────────────────────────────────
// ModelConfigManager — Layer 2 Singleton
//
// Responsibilities:
//   1. Scan the models directory at startup for model bundles.
//   2. Discover bundles via metadata.json (new format) or model_config.json (legacy).
//   3. Copy JSON config files to /tmp/configs to avoid corrupting original bundles.
//   4. Patch copied configs (context capping, sampler top-k, HTP polling).
//   5. Expose a clean, read-only API for the orchestration pipeline.
//
// Design decisions:
//   - This is a pure data manager. It does NOT spawn processes or hold handles.
//   - It is thread-safe via a shared_mutex (multiple readers, single writer on reload).
//   - The ModelAdapter pattern uses this manager to resolve model-specific
//     preprocessing and tool formatting adapters.
// ─────────────────────────────────────────────────────────────────────────────
class ModelConfigManager {
public:
    static ModelConfigManager& getInstance();

    // ── Discovery ─────────────────────────────────────────────────────────────

    /**
     * Scan the models directory and populate the internal model registry.
     * Called once at server startup (before any requests are served).
     * Can be called again to hot-reload if models are added/removed.
     */
    void scanModelBundles();

    // ── Query API (thread-safe, read-only) ────────────────────────────────────

    ModelConfigHandle getModelConfig(const std::string& model_id) const;
    std::vector<ModelConfig> getAvailableModels() const;
    std::string getDefaultModelId() const;
    bool validateModel(const std::string& model_id) const;
    // True if model_id is a split-component fragment (parent non-empty) —
    // not independently callable; false if not found.
    bool isComponentModel(const std::string& model_id) const;
    int getContextSize(const std::string& model_id) const;
    // Memory to reserve for one more replica: the footprint a worker reported
    // after load if known, else the static file-size estimate.
    int getMemoryRequirementMb(const std::string& model_id) const;
    // Records the footprint a worker reported (ignored if <= 0).
    void recordObservedMemoryMb(const std::string& model_id, int memory_mb);
    // Observed footprint, or 0 if none yet.
    int getObservedMemoryMb(const std::string& model_id) const;
    // NGL=auto result for this model, persisted across restarts and valid only
    // for the settings it was measured under. recordAutoGpuLayers needs
    // recordObservedMemoryMb to have run first.
    void recordAutoGpuLayers(const std::string& model_id, int gpu_layers);
    int getCachedGpuLayers(const std::string& model_id) const;  // 0 = none
    void clearCachedGpuLayers(const std::string& model_id);
    bool supportsVision(const std::string& model_id) const;
    bool supportsAudio(const std::string& model_id) const;
    bool supportsThinking(const std::string& model_id) const;
    std::string getConfigFilePath(const std::string& model_id) const;
    std::optional<json> getVisionPreprocessing(const std::string& model_id) const;
    json getChatTemplate(const std::string& model_id) const;

    // Render `messages` through model_id's own Jinja chat template — the
    // same minja path GenieOrchestrator::buildContextPrompt() uses for real
    // generation — so pre-flight token-budget estimation (TokenBudgetUtils)
    // sees the same prompt shape/overhead actually sent to the model instead
    // of a generic approximation that can drift arbitrarily far from it.
    // Returns std::nullopt if model_id has no jinja_chat_template configured,
    // rendering fails, or this build has neither QAI_FORGE_BUILD_GENIE nor
    // QAI_FORGE_BUILD_LITERT_LM — callers must fall back to a plain-text
    // estimate in that case.
    // Note: Slot 1.5 (reasoning budget notification) is NOT included in the
    // pre-flight estimation, as it only affects actual generation, not token
    // count estimation. The estimation focuses on the structural overhead
    // (Slot 1/2/3/4/5) which is identical between pre-flight and generation.
    std::optional<std::string> renderJinjaPromptForEstimation(
        const std::string& model_id,
        const json& messages,
        const json& tools,
        bool enable_thinking) const;

    // Returns the GenIE continuous-batching slot capacity for a model
    int getMaxSlots(const std::string& model_id) const;

    // Returns whether the processed GenIE config enables shared-engine mode.
    bool hasSharedEngine(const std::string& model_id) const;

    // Returns the runtime identifier for a model ("genie", "litert_lm", "onnxrt").
    // Returns "genie" if the model is not found (safe default — existing behaviour).
    // Used by BackendFactory to select the correct qai_forge::IGenerativeBackend implementation.
    //
    // WARNING: Callers MUST check validateModel() or getModelConfig() first —
    // this method does not distinguish a registered "genie" model from an
    // unregistered model_id. Both cases return "genie". Do not rely on this
    // method to detect missing models; it exists purely to resolve a known-
    // valid model_id to its runtime, with "genie" as a legacy fallback for
    // backward compatibility. All current callers (BackendFactory,
    // QaiForge::validateSchedulableOrThrow()) already validate the model
    // before calling getRuntime() — any new caller must do the same.
    std::string getRuntime(const std::string& model_id) const;

    // Returns the model type ("generative" or "predictive").
    // Returns "generative" if the model is not found (safe default).
    // Used by InferenceRouter to select the correct orchestrator.
    std::string getModelType(const std::string& model_id) const;

    // Dynamic metadata update — called by LiteRTLMWorkerManager after the worker
    // sends the METADATA IPC message. Updates context_size and jinja_template
    // for the given model_id under a write lock.
    void updateLiteRTLMMetadata(const std::string& model_id,
                                 int max_context_length,
                                 const std::string& jinja_template,
                                 const std::string& tool_call_delimiter,
                                 const std::string& tool_response_delimiter);

private:
    ModelConfigManager() = default;
    ModelConfigManager(const ModelConfigManager&) = delete;
    ModelConfigManager& operator=(const ModelConfigManager&) = delete;

    // ── Internal bundle processing ─────────────────────────────────────────────

    /**
     * Process a single bundle directory:
     *   1. Copy all JSON files (except tokenizer.json) into the given
     *      generation directory, preserving relative subdirectory structure
     *   2. Apply patches to the copies (context capping, sampler, HTP polling)
     *   3. Rewrite relative file paths to absolute paths
     * Returns the path to the processed config directory.
     */
    std::string processBundle(const std::string& bundle_path,
                              const std::string& bundle_relative_path,
                              const std::string& generation_dir);

    /**
     * Parse a metadata.json file into one or more ModelConfigs — a
     * multi-file predictive bundle splits into one per file.
     */
    std::vector<ModelConfig> parseMetadataJson(const json& metadata, const std::string& bundle_path,
                                  const std::string& processed_config_dir);

    /**
     * Parse a geniex.json manifest (written by the GenieX SDK) into a ModelConfig.
     * GenieX bundles may report plugin runtimes like "qairt"; these are
     * normalized to scheduler runtimes while entry files still resolve directly
     * within the bundle directory (no /tmp/configs processing needed).
     * The config id follows the same "{model_id}-{runtime}" convention.
     */
    std::vector<ModelConfig> parseGenieXJson(const json& manifest, const std::string& bundle_path);

    /**
     * Generate a synthetic genie_config.json for VLM models.
     * Matches the structure expected by vlm-service.cpp.
     * Returns the path to the generated file.
     */
    std::string generateVlmGenieConfig(const json& metadata, const json& genie,
                                       const json& pipeline_nodes,
                                       const std::string& bundle_path,
                                       const std::string& processed_config_dir);

    /**
     * Calculate memory requirement from .bin file sizes in the bundle.
     * Returns total_bytes * 1.25 in MB.
     */
    int calculateMemoryFromBinFiles(const std::string& bundle_path, const json& model_files) const;

    /**
     * Recursively rewrite relative file paths in a JSON object to absolute paths.
     * JSON files → point to the copy in processed_config_dir.
     * Binary/other files → point to the original bundle_path.
     * tokenizer.json → always points to the original bundle_path.
     */
    json rewritePaths(const json& data, const std::string& bundle_path,
                      const std::string& processed_config_dir) const;

    /**
     * Patch dialog.sampler.top-k: if top-k == 1, set to 2.
     * GenIE latches greedy mode at construction when top-k == 1, preventing
     * runtime sampling overrides from taking effect.
     */
    static void patchDialogSamplerConfig(json& data, const std::string& bundle_name,
                                         const std::string& filename);

    /**
     * Apply GENAI_CONTEXT_CAPPING env var to context.size fields.
     * Ensures the model never exceeds the configured context window cap.
     */
    static void applyContextCapping(json& data, const std::string& bundle_name,
                                    const std::string& filename);

    /**
     * Patch QnnHtp backend config to set poll: false.
     * Prevents worker threads from busy-waiting and consuming 100% CPU while idle.
     */
    static void patchHtpPollingConfig(json& data, const std::string& bundle_name,
                                      const std::string& filename);

    /**
     * Rewrite legacy "positional-encoding" + "local-positional-encoding" object
     * pair into the single "positional-encoding" array-with-"prefix" shape
     * QAIRT's GenieDialog SDK expects.
     */
    static void patchPositionalEncodingConfig(json& data, const std::string& bundle_name,
                                              const std::string& filename);

    /**
     * Drop a VLM image-encoder's "vision-param" override when height*width
     * cannot possibly match the bundle's own declared pixel_values shape
     * (data-driven — never touches a bundle where the field is actually needed).
     */
    static void patchVlmImageEncoderVisionParam(
        const json& metadata, const json& pipeline_nodes,
        const std::string& bundle_name, const std::string& processed_config_dir);

    // ── State ──────────────────────────────────────────────────────────────────
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const ModelConfig>> models_;
    // model_id -> footprint reported by a worker. Survives rescans and is
    // persisted to <models dir>/.locks/qaiserve.observed_memory.json; a restored
    // entry is reused only while static_estimate_mb, context_size and the
    // settings key still match.
    struct ObservedMemory {
        int total_mb = 0;
        int static_estimate_mb = 0;
        int context_size = 0;
        std::string settings_key;  // llama.cpp env settings (llamaCppSettingsKey)
        int gpu_layers = 0;        // NGL=auto result (999 = all), 0 = none
    };
    std::unordered_map<std::string, ObservedMemory> observed_memory_;
    std::string observedMemoryPath() const;
    void persistObservedMemory(const std::unordered_map<std::string, ObservedMemory>& snapshot) const;
    void restoreObservedMemory();
    std::shared_ptr<const void> current_generation_;
    uint64_t next_generation_id_ = 1;
    std::string default_model_id_;
    std::string models_dir_ = "/mnt/work/models";
    std::string tmp_config_dir_ = "/tmp/qai-forge/discovery";
};
