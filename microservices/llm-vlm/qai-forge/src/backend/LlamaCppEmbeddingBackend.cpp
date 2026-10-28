// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/backend/LlamaCppEmbeddingBackend.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/execution/LlamaCppLaunchOptions.h"
#include "qai_forge/worker/LlamaCppEmbeddingWorkerManager.h"

#include <algorithm>
#include <thread>

LlamaCppEmbeddingBackend::LlamaCppEmbeddingBackend()
    : worker_(std::make_unique<LlamaCppEmbeddingWorkerManager>()) {}

LlamaCppEmbeddingBackend::~LlamaCppEmbeddingBackend() {
    try { terminateWorker(true); } catch (...) {}
}

std::string LlamaCppEmbeddingBackend::name() const {
    return "llamacpp";
}

void LlamaCppEmbeddingBackend::loadModel(const std::string& model_id) {
    loadModelWithOptions(model_id, nlohmann::ordered_json::object());
}

void LlamaCppEmbeddingBackend::loadModel(
    const qai_forge::execution::RuntimeLaunchRequest& request) {
    if (request.model_id.empty() ||
        request.runtime_id.model_id != request.model_id) {
        throw std::invalid_argument(
            "Embedding launch requires matching runtime and model IDs");
    }
    loadModelWithOptions(
        request.model_id,
        qai_forge::execution::LlamaCppLaunchOptions::toInitOptions(
            request.execution_plan));
}

void LlamaCppEmbeddingBackend::loadModelWithOptions(
    const std::string& model_id,
    const nlohmann::ordered_json& init_options) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto config =
        ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!config ||
        (config->runtime != "llamacpp" && config->runtime != "embeddingllamacpp") ||
        config->model_type != "embedding" || config->config_file.empty()) {
        throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                             "Model is not a llama.cpp embedding model");
    }

    worker_->ensureEmbeddingWorkerRunning(
        model_id, config->config_file, std::max(1, config->context_size),
        config->pooling_type,
        static_cast<int>(std::max(1U, std::thread::hardware_concurrency())),
        config->supports_multimodal_embedding ? config->mmproj_path : "",
        init_options);
    model_id_ = model_id;
}

qai_forge::EmbeddingResponse LlamaCppEmbeddingBackend::embed(
    const qai_forge::EmbeddingRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (model_id_.empty() || request.model != model_id_ ||
        !worker_->isWorkerRunning()) {
        throw std::runtime_error("Embedding model is not loaded");
    }
    return worker_->embed(request);
}

bool LlamaCppEmbeddingBackend::isHealthy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !model_id_.empty() && worker_->isWorkerRunning();
}

void LlamaCppEmbeddingBackend::terminateWorker(bool force) {
    // Kill before taking the request mutex so forced shutdown unblocks embed().
    if (force) worker_->forceKillActiveWorker();
    std::lock_guard<std::mutex> lock(mutex_);
    worker_->terminateWorker(force);
    model_id_.clear();
}
