// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/BackendAdapter.h"
#include "qai_forge/backend/IGenerativeBackend.h"
#include "qai_forge/backend/IInferenceBackend.h"
#include "qai_forge/backend/PredictiveBackendAdapter.h"
#include "qai_forge/orchestration/OrchestratorAdapter.h"
#include "qai_forge/orchestration/PredictiveOrchestrator.h"
#include <nlohmann/json.hpp>
#include "qai_forge/backend/EmbeddingBackendAdapter.h"
#include "qai_forge/orchestration/EmbeddingOrchestrator.h"
#include <functional>
#include <memory>
#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// BackendFactory — Selects the correct qai_forge::IGenerativeBackend based on runtime
//
// The "runtime" field in metadata.json is the routing key:
//   "genie"     → GenIEBackend   (Qualcomm GenIE SDK)
//   "litert_lm" → LiteRTLMBackend (future scheduler-owned support)
//   "onnxrt"    → OnnxRTBackend   (future)
//
// Scheduler path creates backend+orchestrator pairs so each ModelRuntime can
// own its model handle, worker subprocess, and inference pipeline.
//
// Legacy path may still use singleton access until the scheduler-only cutover
// removes ChatOrchestratorImpl::handleBlocking/handleStreaming fallback.
// ─────────────────────────────────────────────────────────────────────────────

// ─────────────────────────────────────────────────────────────────────────────
// RuntimePair — Backend + Orchestrator pair owned by one ModelRuntime
//
// BackendFactory::createRuntimePair() returns one of these per model load.
// ModelRuntime takes ownership of both members.
// ─────────────────────────────────────────────────────────────────────────────
struct RuntimePair {
    std::unique_ptr<BackendAdapter> backend;
    std::shared_ptr<OrchestratorAdapter> orchestrator;
};

// Factory function type used by WarmModelPool to create RuntimePairs.
using ModelRuntimePairFactory =
    std::function<RuntimePair(const std::string& model_id)>;

// Factory function type used by PredictiveModelPool to create
// PredictiveBackendAdapter instances. Each call returns a new owned
// instance — not a singleton.
using PredictiveBackendFactory =
    std::function<std::unique_ptr<PredictiveBackendAdapter>(const std::string& model_id)>;

using EmbeddingBackendFactory =
    std::function<std::unique_ptr<EmbeddingBackendAdapter>(const std::string& model_id)>;

class BackendFactory {
public:
    // ── Generative AI backends ────────────────────────────────────────────────

    /**
     * Create a scheduler-owned backend instance for the given runtime.
     *
     * @param runtime  Runtime identifier from ModelConfig.runtime
     *                 ("genie", "litert_lm", "onnxrt")
     */
    static std::unique_ptr<BackendAdapter>
    createGenerativeBackend(const std::string& runtime);

    /**
     * Resolve a model id to its runtime and create a scheduler-owned backend.
     */
    static std::unique_ptr<BackendAdapter>
    createGenerativeBackendForModel(const std::string& model_id);

    /**
     * Create a generative orchestrator for a runtime.
     *
     * @param runtime Runtime identifier from ModelConfig.runtime.
     */
    static std::shared_ptr<OrchestratorAdapter>
    createGenerativeOrchestrator(const std::string& runtime);

    /**
     * Resolve a model ID to its runtime and create its orchestrator.
     */
    static std::shared_ptr<OrchestratorAdapter>
    createGenerativeOrchestratorForModel(const std::string& model_id);

    /**
     * Create a scheduler-owned (backend, orchestrator) pair for the given model.
     *
     * Called by WarmModelPool::getOrCreateRuntimeLocked() when a new
     * ModelRuntime is created. Each ModelRuntime owns its own pair so that
     * concurrent model loads do not share state.
     *
     * @param model_id  Model identifier from ModelConfig.
     */
    static RuntimePair createRuntimePair(const std::string& model_id);

    // ── Predictive AI backends ────────────────────────────────────────────────

    /**
     * Create a scheduler-owned predictive backend instance for the given runtime.
     *
     * Returns a new owned qai_forge::IInferenceBackend — NOT a singleton. Each
     * PredictiveModelRuntime calls this to get its own backend instance,
     * enabling multiple models of the same runtime to coexist.
     *
     * @param runtime  Runtime identifier: "qnn", "qnn_context_binary",
     *                 "snpe", "qnn_dlc", "litert", "tflite"
     * @throws GenAIException(INVALID_REQUEST) for unknown runtimes.
     */
    static std::unique_ptr<PredictiveBackendAdapter>
    createPredictiveBackend(const std::string& runtime);

    /**
     * Resolve a model id to its runtime and create a scheduler-owned
     * predictive backend instance.
     *
     * Called by PredictiveModelPool's default factory when no custom factory
     * is provided.
     *
     * @param model_id  Model identifier from ModelConfig.
     * @throws GenAIException(MODEL_NOT_FOUND) if model is unknown.
     * @throws GenAIException(INVALID_REQUEST) for unknown runtimes.
     */
    static std::unique_ptr<PredictiveBackendAdapter>
    createPredictiveBackendForModel(const std::string& model_id);

    /** @brief Create the shared predictive job preparation pipeline. */
    static std::shared_ptr<PredictiveOrchestrator>
    createPredictiveOrchestrator();

    // ── Capability discovery ──────────────────────────────────────────────────

    /**
     * Report which generative and predictive runtimes this specific build of
     * libqai_forge.so actually supports, computed from the QAI_FORGE_BUILD_*
     * compile-time macros visible inside this translation unit.
     *
     * This is the only place in the codebase that needs to enumerate every
     * QAI_FORGE_BUILD_* flag — new runtimes should add one #ifdef branch here.
     * Exposed publicly via qai_forge::QaiForge::supportedRuntimes() (C++) and
     * qai_forge_supported_runtimes() (C API) so that any consumer — in-repo
     * or a future standalone process on a shared rootfs — can introspect a
     * given .so's actual compiled-in capabilities without needing build-time
     * knowledge of which Docker stage produced it.
     *
     * @return JSON object of the form:
     *   {
     *     "generative": ["genie", "litert_lm", "llamacpp"],
     *     "predictive": ["qnn", "snpe", "litert"]
     *   }
     *   Each array only lists runtimes actually compiled into this build.
     *   "genie" is always present (GenIEBackend has no build flag — it is
     *   the one runtime with no optional-SDK dependency).
     */
    static nlohmann::ordered_json supportedRuntimes();
    // ── Embedding backends ────────────────────────────────────────────────────

    /**
     * Create a scheduler-owned embedding backend for the given runtime:
     *   "llamacpp"                      → LlamaCppEmbeddingBackend
     * @throws GenAIException(INVALID_REQUEST, 400) for unknown runtimes.
     */
    static std::unique_ptr<EmbeddingBackendAdapter>
    createEmbeddingBackend(const std::string& runtime);

    /** Resolve a model id to its runtime and create an embedding backend. */
    static std::unique_ptr<EmbeddingBackendAdapter>
    createEmbeddingBackendForModel(const std::string& model_id);

    /** @brief Create the shared embedding request preparation pipeline. */
    static std::shared_ptr<EmbeddingOrchestrator>
    createEmbeddingOrchestrator();

    // BackendFactory is a pure static utility — no instances.
    BackendFactory() = delete;
};
