// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/worker/LlamaCppEmbeddingWorkerManager.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/Logger.h"

#include <stdexcept>
#include <cstring>
#include <cmath>
#include <utility>

LlamaCppEmbeddingWorkerManager::LlamaCppEmbeddingWorkerManager()
    : InferenceWorkerManager("llamacpp-embed") {}

LlamaCppEmbeddingWorkerManager::~LlamaCppEmbeddingWorkerManager() {
    // Join the reader while the derived dispatch state still exists.
    terminateWorker(true);
}

json LlamaCppEmbeddingWorkerManager::executeEmbeddingRequest(
    const json& command, int timeout_seconds) {
    if (timeout_seconds <= 0) {
        throw std::invalid_argument("Invalid embedding timeout");
    }
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const std::string event_id =
        "embed-" + std::to_string(next_event_id_.fetch_add(1));
    const json request = InferenceProtocol::createEmbeddingCommand(
        event_id, command.at("model").get<std::string>(), command.at("inputs"));
    auto pending = std::make_shared<std::promise<json>>();
    auto future = pending->get_future();
    {
        std::lock_guard<std::mutex> pending_lock(pending_embedding_mutex_);
        if (!pending_embedding_.emplace(event_id, pending).second) {
            throw std::runtime_error("Duplicate embedding event ID");
        }
    }
    beginCustomRequest();
    try {
        sendMessage(request);
        if (future.wait_for(std::chrono::seconds(timeout_seconds)) ==
            std::future_status::timeout) {
            forceKillActiveWorker();
            throw std::runtime_error("Embedding worker timed out");
        }
        auto response = future.get();
        if (response.value("type", "") == "ERROR") {
            // http_status 400 = caller error: INVALID_REQUEST (client 400, worker
            // kept) rather than a 500 that restarts the worker.
            const bool client_error = response.value("http_status", 500) == 400;
            throw GenAIException(
                client_error ? GenAIErrorCode::INVALID_REQUEST
                             : GenAIErrorCode::INFERENCE_FAILED,
                response.value("message", "Embedding inference failed"));
        }
        endCustomRequest();
        return response;
    } catch (...) {
        endCustomRequest();
        std::lock_guard<std::mutex> pending_lock(pending_embedding_mutex_);
        pending_embedding_.erase(event_id);
        throw;
    }
}

bool LlamaCppEmbeddingWorkerManager::dispatchCustomEvent(const json& message) {
    const auto type = message.value("type", "");
    const auto event_id = message.value("event_id", "");
    if (event_id.empty() || (type != "EMBED_RESULT" && type != "ERROR")) {
        return false;
    }
    std::shared_ptr<std::promise<json>> pending;
    {
        std::lock_guard<std::mutex> lock(pending_embedding_mutex_);
        auto it = pending_embedding_.find(event_id);
        if (it == pending_embedding_.end()) return false;
        pending = it->second;
        pending_embedding_.erase(it);
    }
    try {
        pending->set_value(message);
    } catch (...) {
        try { pending->set_exception(std::current_exception()); } catch (...) {}
    }
    return true;
}

void LlamaCppEmbeddingWorkerManager::failCustomPending(const std::string& reason) {
    std::lock_guard<std::mutex> lock(pending_embedding_mutex_);
    for (auto& [id, pending] : pending_embedding_) {
        try {
            pending->set_exception(std::make_exception_ptr(
                std::runtime_error("Worker connection lost: " + reason)));
        } catch (...) {}
    }
    pending_embedding_.clear();
}

void LlamaCppEmbeddingWorkerManager::ensureEmbeddingWorkerRunning(
    const std::string& model_id,
    const std::string& model_path,
    int context_size,
    const std::string& pooling_type,
    int threads,
    const std::string& mmproj_path,
    const json& init_options) {
    if (model_id.empty() || model_path.empty() ||
        context_size <= 0 || threads <= 0) {
        throw std::invalid_argument("Invalid embedding worker configuration");
    }

    if (!init_options.is_object()) {
        throw std::invalid_argument("Embedding launch options must be an object");
    }
    json options = init_options;
    options.update({
        {"embedding_mode", true},
        {"model_path", model_path},
        {"mmproj_path", mmproj_path},
        {"context_size", context_size},
        {"pooling_type", pooling_type},
        {"threads", threads},
        {"embedding_shm_fd", shared_memory_.fd()},
        {"embedding_shm_dir_bytes", shared_memory_.dirBytes()}
    });
    setInitOptions(options);

    const auto expected_selector = options.contains("llamacpp")
        ? options.at("llamacpp").value("hexagon_devices", "") : std::string{};
    ensureWorkerRunning(model_id, model_path, "",
        [this, expected_selector, model_id] (const json& ready) {
            if (!ready.value("embedding_mode", false) ||
                ready.value("native_dimensions", 0) <= 0) {
                throw std::runtime_error("Worker did not initialize embedding mode");
            }
            if (!expected_selector.empty() &&
                (ready.value("provider", "") != "llamacpp" ||
                 !ready.contains("llamacpp") ||
                 ready.at("llamacpp").value("hexagon_devices", "") !=
                     expected_selector)) {
                throw std::runtime_error(
                    "Embedding worker did not confirm the admitted Hexagon selector");
            }

            native_dimensions_ = ready.at("native_dimensions").get<int>();

            // Real footprint, for admitting further replicas.
            if (ready.contains("memory") && ready["memory"].is_object()) {
                const json& memory = ready["memory"];
                const int total_mb = memory.value("total_mb", 0);
                if (total_mb > 0) {
                    ModelConfigManager::getInstance().recordObservedMemoryMb(
                        model_id, total_mb);
                    LOG_INFO("[LlamaCppEmbeddingWorkerManager] Observed footprint: model="
                             << model_id << " total=" << total_mb << "MiB (model="
                             << memory.value("model_mb", 0) << " context="
                             << memory.value("kv_mb", 0) << " compute="
                             << memory.value("compute_mb", 0) << " mmproj="
                             << memory.value("mmproj_mb", 0) << ")");
                }
            }
        });
}

qai_forge::EmbeddingResponse LlamaCppEmbeddingWorkerManager::embed(
    const qai_forge::EmbeddingRequest& request) {
    if (request.model.empty() || request.inputs.empty()) {
        throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                             "Embedding transport requires model and text inputs");
    }

    json inputs = json::array();
    std::size_t image_offset = 0;

    for (const auto& input : request.inputs) {
        if (input.content.empty()) {
            throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                 "Embedding input requires text parts");
        }

        json parts = json::array();

        for (const auto& part : input.content) {
            if (part.type == "image_url" && part.image_url && !part.text) {
                const auto& reference = *part.image_url;
                const std::string prefix = "raw_image://";

                if (reference.compare(0, prefix.size(), prefix) != 0) {
                    throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                         "Embedding images must be resolved to raw bytes");
                }

                const auto index_text = reference.substr(prefix.size());

                if (index_text.empty() ||
                    index_text.find_first_not_of("0123456789") != std::string::npos ||
                    index_text.size() > 9) {
                    throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                         "Invalid image reference");
                }

                const auto index = std::stoul(index_text);

                if (index >= request.raw_images.size()) {
                    throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                         "Image reference out of range");
                }

                const auto& image = request.raw_images[index];

                if (image.empty() || image.size() > 8u * 1024u * 1024u ||
                    image.size() > shared_memory_.dirBytes() - image_offset) {
                    throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                         "Embedding image capacity exceeded");
                }

                std::memcpy(shared_memory_.data() + image_offset, image.data(), image.size());
                parts.push_back({{"image_offset", image_offset}, {"image_bytes", image.size()}});
                image_offset += image.size();

                continue;
            }

            if (part.type != "text" || !part.text || part.text->empty() ||
                part.image_url) {
                throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                     "llama.cpp embeddings support text only");
            }

            parts.push_back(*part.text);
        }

        inputs.push_back(std::move(parts));
    }
    const auto result = executeEmbeddingRequest(
        {{"model", request.model}, {"inputs", std::move(inputs)}});
    if (result.at("model").get<std::string>() != request.model) {
        throw std::runtime_error("Embedding worker returned the wrong model");
    }
    const auto count = result.at("count").get<std::size_t>();
    const auto dimensions = result.at("dimensions").get<std::size_t>();
    const auto offset = result.at("output_offset").get<std::size_t>();
    const auto bytes = result.at("output_bytes").get<std::size_t>();
    if (count != request.inputs.size() || native_dimensions_ <= 0 ||
        dimensions != static_cast<std::size_t>(native_dimensions_) ||
        offset != shared_memory_.dirBytes() ||
        dimensions > shared_memory_.dirBytes() / sizeof(float) ||
        count > shared_memory_.dirBytes() / sizeof(float) / dimensions ||
        bytes != count * dimensions * sizeof(float)) {
        throw std::runtime_error("Embedding worker returned invalid shared-memory bounds");
    }
    std::vector<std::vector<float>> vectors(count, std::vector<float>(dimensions));
    for (std::size_t i = 0; i < count; ++i) {
        std::memcpy(vectors[i].data(),
                    shared_memory_.data() + offset + i * dimensions * sizeof(float),
                    dimensions * sizeof(float));
        for (float value : vectors[i]) {
            if (!std::isfinite(value)) {
                throw std::runtime_error("Embedding worker returned non-finite values");
            }
        }
    }
    qai_forge::EmbeddingResponse response;
    response.model = request.model;
    response.prompt_tokens = result.at("prompt_tokens").get<int>();
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        response.data.push_back({static_cast<int>(i), std::move(vectors[i])});
    }
    return response;
}
