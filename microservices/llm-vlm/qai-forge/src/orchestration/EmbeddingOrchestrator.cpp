// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/orchestration/EmbeddingOrchestrator.h"

#include "qai_forge/adapters/ModelAdapter.h"
#include "qai_forge/adapters/ModelAdapterFactory.h"
#include "qai_forge/managers/ModelConfigManager.h"

#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace {

void normalize(std::vector<float>& values) {
    double norm = 0.0;
    for (float value : values) {
        norm += static_cast<double>(value) * value;
    }
    if (!std::isfinite(norm) || norm <= 0.0) {
        throw std::runtime_error("Embedding has an invalid L2 norm");
    }
    const double scale = 1.0 / std::sqrt(norm);
    for (float& value : values) {
        value = static_cast<float>(value * scale);
    }
}

void validateAndPrepare(scheduler::EmbeddingJobContext& context) {
    const auto config =
        ModelConfigManager::getInstance().getModelConfig(context.model_id);
    if (!config) {
        throw GenAIException(GenAIErrorCode::MODEL_NOT_FOUND,
                             "Model '" + context.model_id + "' not found");
    }
    if (config->model_type != "embedding") {
        throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                             "Model is not an embedding model");
    }
    if (context.request.inputs.empty() ||
        context.request.inputs.size() >
            static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                             "Invalid embedding input count");
    }
    if (!context.request.raw_images.empty()) {
        throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                             "Text embeddings do not support images");
    }
    if (context.request.dimensions) {
        const int dimensions = *context.request.dimensions;
        if (dimensions <= 0 ||
            (config->embedding_dimensions > 0 &&
             dimensions > config->embedding_dimensions)) {
            throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                 "Invalid requested embedding dimensions");
        }
    }

    const auto& adapter = ModelAdapterFactory::getAdapter(context.model_id);
    const std::string task = context.request.task.value_or("");
    for (auto& input : context.request.inputs) {
        if (input.content.empty()) {
            throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                 "Embedding input must contain text");
        }
        for (auto& part : input.content) {
            if (part.type != "text" || !part.text || part.text->empty() ||
                part.image_url) {
                throw GenAIException(
                    GenAIErrorCode::INVALID_REQUEST,
                    "Text embeddings require non-empty text parts only");
            }
            part.text = adapter.formatEmbeddingInstruction(*part.text, task);
        }
    }
}

} // namespace

scheduler::EmbeddingJobPtr EmbeddingOrchestrator::createJob(
    scheduler::EmbeddingJobContext context,
    scheduler::EmbeddingCallbacks callbacks) const {
    validateAndPrepare(context);
    auto job = std::make_shared<scheduler::EmbeddingJob>();
    job->job_id = context.job_id;
    job->model_id = context.model_id;
    job->prepared = std::move(context.request);
    job->prepared.model = context.model_id;
    job->prepared.request_id = context.job_id;
    job->callbacks = std::move(callbacks);
    return job;
}

qai_forge::EmbeddingResponse EmbeddingOrchestrator::execute(
    scheduler::EmbeddingJob& job,
    qai_forge::IEmbeddingBackend& backend) const {
    const auto config =
        ModelConfigManager::getInstance().getModelConfig(job.model_id);
    if (!config) {
        throw GenAIException(GenAIErrorCode::MODEL_NOT_FOUND,
                             "Embedding model is no longer available");
    }

    // Workers return native vectors. API dimension reduction and normalization
    // belong here, not in a runtime-specific subprocess.
    auto native_request = job.prepared;
    native_request.dimensions.reset();
    auto response = backend.embed(native_request);
    if (response.data.size() != job.prepared.inputs.size() ||
        response.prompt_tokens < 0) {
        throw std::runtime_error("Embedding backend returned invalid results");
    }
    std::size_t native_dimension = 0;
    for (std::size_t i = 0; i < response.data.size(); ++i) {
        auto& result = response.data[i];
        auto& values = result.embedding;
        if (i == 0) native_dimension = values.size();
        if (values.empty() || values.size() != native_dimension ||
            (config->embedding_dimensions > 0 &&
             values.size() != static_cast<std::size_t>(config->embedding_dimensions))) {
            throw std::runtime_error("Embedding backend returned invalid dimensions");
        }
        for (float value : values) {
            if (!std::isfinite(value)) {
                throw std::runtime_error("Embedding contains a non-finite value");
            }
        }
        const std::size_t dimensions = job.prepared.dimensions
            ? static_cast<std::size_t>(*job.prepared.dimensions)
            : native_dimension;
        if (dimensions == 0 || dimensions > native_dimension) {
            throw GenAIException(GenAIErrorCode::INVALID_REQUEST,
                                 "Requested dimensions exceed native dimensions");
        }
        if (config->normalize_embeddings) normalize(values);
        values.resize(dimensions);
        if (config->normalize_embeddings && dimensions < native_dimension) {
            normalize(values);
        }
        result.index = static_cast<int>(i);
    }
    response.model = job.model_id;
    return response;
}
