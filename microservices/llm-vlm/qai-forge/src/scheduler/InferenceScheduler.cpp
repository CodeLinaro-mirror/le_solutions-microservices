// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/InferenceScheduler.h"

#include "qai_forge/utils/Logger.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace scheduler {

namespace {

size_t parseSizeEnv(const char* name, size_t fallback) {
    const char* value = std::getenv(name);
    if (!value || value[0] == '\0') {
        return fallback;
    }

    try {
        const unsigned long long parsed = std::stoull(value);
        if (parsed > static_cast<unsigned long long>(
                         std::numeric_limits<size_t>::max())) {
            return fallback;
        }
        return static_cast<size_t>(parsed);
    } catch (...) {
        return fallback;
    }
}

long parseLongEnv(const char* name, long fallback) {
    const char* value = std::getenv(name);
    if (!value || value[0] == '\0') {
        return fallback;
    }

    try {
        return std::stol(value);
    } catch (...) {
        return fallback;
    }
}

std::chrono::milliseconds parseSecondsEnv(
    const char* name,
    std::chrono::milliseconds fallback) {
    const long parsed = parseLongEnv(name, -1);
    return parsed > 0 ? std::chrono::seconds(parsed) : fallback;
}

InferenceSchedulerConfig configFromEnvironment() {
    InferenceSchedulerConfig config;
    const size_t max_active_models = parseSizeEnv(
        "MAX_ACTIVE_MODELS",
        config.generative_pool_config.max_active_models);
    config.generative_pool_config.max_active_models = max_active_models;
    config.predictive_pool_config.max_active_models = max_active_models;
    config.embedding_pool_config.max_active_models = max_active_models;

    const auto idle_timeout = parseSecondsEnv(
        "MODEL_IDLE_TIMEOUT_SECONDS",
        config.generative_pool_config.idle_timeout);
    config.generative_pool_config.idle_timeout = idle_timeout;
    config.predictive_pool_config.idle_timeout = idle_timeout;
    config.embedding_pool_config.idle_timeout = idle_timeout;

    const auto cold_model_fairness_wait = parseSecondsEnv(
        "COLD_MODEL_FAIRNESS_WAIT_SECONDS",
        config.generative_pool_config.cold_model_fairness_wait);
    config.generative_pool_config.cold_model_fairness_wait =
        cold_model_fairness_wait;
    config.predictive_pool_config.cold_model_fairness_wait =
        cold_model_fairness_wait;
    config.embedding_pool_config.cold_model_fairness_wait =
        cold_model_fairness_wait;

    const auto tool_timeout = parseSecondsEnv(
        "TOOL_RESPONSE_TIMEOUT_SECONDS",
        config.generative_pool_config.tool_response_timeout);
    config.generative_pool_config.tool_response_timeout = tool_timeout;
    config.predictive_pool_config.max_queue_depth_per_model = parseSizeEnv(
        "MAX_QUEUE_DEPTH_PER_MODEL",
        config.predictive_pool_config.max_queue_depth_per_model);
    config.embedding_pool_config.max_queue_depth_per_model =
        config.predictive_pool_config.max_queue_depth_per_model;

    // Generative-pool-only: maximum time a job may sit queued before being
    // proactively failed (see WarmModelPoolConfig::queue_admission_timeout
    // doc comment). 0/unset = disabled (default) — predictive jobs have no
    // enqueue_deadline field and are intentionally not covered by this
    // knob. parseSecondsEnv() only overrides when the env var is a valid
    // positive integer, so the explicit zero-default above is preserved
    // when the var is absent.
    config.generative_pool_config.queue_admission_timeout = parseSecondsEnv(
        "QUEUE_ADMISSION_TIMEOUT_SECONDS",
        config.generative_pool_config.queue_admission_timeout);

    // Maximum concurrently-resident replicas per model_id, shared across
    // both pools (see WarmModelPoolConfig::max_replicas_per_model doc
    // comment). 1 (default) preserves single-replica-per-model behavior
    // for both generative and predictive pools.
    const size_t max_replicas_per_model = parseSizeEnv(
        "MAX_REPLICAS_PER_MODEL",
        config.generative_pool_config.max_replicas_per_model);
    config.generative_pool_config.max_replicas_per_model =
        max_replicas_per_model;
    config.predictive_pool_config.max_replicas_per_model =
        max_replicas_per_model;
    // MAX_REPLICAS_PER_MODEL=auto: the pools resolve it to (HTP count x
    // replicas per HTP) once the topology is known. Replicas of a predictive
    // model overlap host work with device work, so two per HTP pay off;
    // a generative replica is device-bound, so one per HTP.
    const char* replicas_env = std::getenv("MAX_REPLICAS_PER_MODEL");
    const bool auto_replicas = replicas_env && std::string(replicas_env) == "auto";
    config.generative_pool_config.auto_replicas = auto_replicas;
    config.predictive_pool_config.auto_replicas = auto_replicas;
    config.generative_pool_config.max_replicas_per_htp = 1;
    config.predictive_pool_config.max_replicas_per_htp = 2;
    // Embedding replicas share the llama.cpp Hexagon path and each worker
    // already uses hardware_concurrency() CPU threads, so stay at one per HTP.
    config.embedding_pool_config.auto_replicas = auto_replicas;
    config.embedding_pool_config.max_replicas_per_htp = 1;

    // Max replicas created solely for priority diversity (vs. load).
    // Default 1 (see WarmModelPoolConfig::max_priority_driven_replicas_per_model);
    // 0 disables priority-driven replica creation and promotion/backlog
    // behavior entirely.
    const size_t max_priority_driven_replicas_per_model = parseSizeEnv(
        "MAX_PRIORITY_DRIVEN_REPLICAS_PER_MODEL",
        config.generative_pool_config.max_priority_driven_replicas_per_model);
    config.generative_pool_config.max_priority_driven_replicas_per_model =
        max_priority_driven_replicas_per_model;
    config.predictive_pool_config.max_priority_driven_replicas_per_model =
        max_priority_driven_replicas_per_model;
    config.embedding_pool_config.max_replicas_per_model =
        max_replicas_per_model;

    return config;
}

void validateMetadata(const std::string& job_id,
                      const std::string& model_id) {
    if (job_id.empty() || model_id.empty()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Schedule metadata requires non-empty job_id and model_id");
    }
}

} // namespace

GenerativeRuntimeHandle::GenerativeRuntimeHandle(
    WarmModelPool* pool,
    ModelRuntime* runtime,
    GenerativeScheduleMetadata metadata) noexcept
    : pool_(pool),
      runtime_(runtime),
      metadata_(std::move(metadata)),
      active_(pool_ && runtime_) {}

GenerativeRuntimeHandle::~GenerativeRuntimeHandle() {
    release();
}

GenerativeRuntimeHandle::GenerativeRuntimeHandle(
    GenerativeRuntimeHandle&& other) noexcept
    : pool_(other.pool_),
      runtime_(other.runtime_),
      metadata_(std::move(other.metadata_)),
      active_(other.active_) {
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
}

GenerativeRuntimeHandle& GenerativeRuntimeHandle::operator=(
    GenerativeRuntimeHandle&& other) noexcept {
    if (this == &other) {
        return *this;
    }

    release();
    pool_ = other.pool_;
    runtime_ = other.runtime_;
    metadata_ = std::move(other.metadata_);
    active_ = other.active_;
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
    return *this;
}

SubmitResult GenerativeRuntimeHandle::submit(GenerativeJobPtr job) {
    if (!valid()) {
        throw std::logic_error("Generative runtime reservation is inactive");
    }
    if (!job || job->model_id != metadata_.model_id) {
        release();
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Generative job model does not match reserved runtime model '" +
                metadata_.model_id + "'");
    }

    try {
        SubmitResult result = pool_->submit(runtime_, std::move(job));
        release();
        return result;
    } catch (...) {
        release();
        throw;
    }
}

bool GenerativeRuntimeHandle::valid() const {
    return active_ && pool_ && runtime_;
}

void GenerativeRuntimeHandle::release() noexcept {
    if (!active_) {
        return;
    }
    active_ = false;
    if (pool_) {
        pool_->releaseReservation(runtime_);
    }
    pool_ = nullptr;
    runtime_ = nullptr;
}

EmbeddingRuntimeHandle::EmbeddingRuntimeHandle(
    EmbeddingModelPool* pool,
    EmbeddingModelRuntime* runtime,
    EmbeddingScheduleMetadata metadata) noexcept
    : pool_(pool),
      runtime_(runtime),
      metadata_(std::move(metadata)),
      active_(pool_ && runtime_) {}

EmbeddingRuntimeHandle::~EmbeddingRuntimeHandle() {
    release();
}

EmbeddingRuntimeHandle::EmbeddingRuntimeHandle(
    EmbeddingRuntimeHandle&& other) noexcept
    : pool_(other.pool_),
      runtime_(other.runtime_),
      metadata_(std::move(other.metadata_)),
      active_(other.active_) {
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
}

EmbeddingRuntimeHandle& EmbeddingRuntimeHandle::operator=(
    EmbeddingRuntimeHandle&& other) noexcept {
    if (this == &other) return *this;
    release();
    pool_ = other.pool_;
    runtime_ = other.runtime_;
    metadata_ = std::move(other.metadata_);
    active_ = other.active_;
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
    return *this;
}

SubmitResult EmbeddingRuntimeHandle::submit(EmbeddingJobPtr job) {
    if (!valid()) {
        throw std::logic_error("Embedding runtime reservation is inactive");
    }
    if (!job || job->model_id != metadata_.model_id) {
        release();
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Embedding job model does not match reserved runtime model '" +
                metadata_.model_id + "'");
    }
    try {
        SubmitResult result = pool_->submit(runtime_, std::move(job));
        release();
        return result;
    } catch (...) {
        release();
        throw;
    }
}

bool EmbeddingRuntimeHandle::valid() const {
    return active_ && pool_ && runtime_;
}

void EmbeddingRuntimeHandle::release() noexcept {
    if (!active_) return;
    active_ = false;
    if (pool_) pool_->releaseReservation(runtime_);
    pool_ = nullptr;
    runtime_ = nullptr;
}

PredictiveRuntimeHandle::PredictiveRuntimeHandle(
    PredictiveModelPool* pool,
    PredictiveModelRuntime* runtime,
    PredictiveScheduleMetadata metadata) noexcept
    : pool_(pool),
      runtime_(runtime),
      metadata_(std::move(metadata)),
      active_(pool_ && runtime_) {}

PredictiveRuntimeHandle::~PredictiveRuntimeHandle() {
    release();
}

PredictiveRuntimeHandle::PredictiveRuntimeHandle(
    PredictiveRuntimeHandle&& other) noexcept
    : pool_(other.pool_),
      runtime_(other.runtime_),
      metadata_(std::move(other.metadata_)),
      active_(other.active_) {
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
}

PredictiveRuntimeHandle& PredictiveRuntimeHandle::operator=(
    PredictiveRuntimeHandle&& other) noexcept {
    if (this == &other) {
        return *this;
    }

    release();
    pool_ = other.pool_;
    runtime_ = other.runtime_;
    metadata_ = std::move(other.metadata_);
    active_ = other.active_;
    other.pool_ = nullptr;
    other.runtime_ = nullptr;
    other.active_ = false;
    return *this;
}

SubmitResult PredictiveRuntimeHandle::submit(PredictiveJobPtr job) {
    if (!valid()) {
        throw std::logic_error("Predictive runtime reservation is inactive");
    }
    if (!job || job->model_id != metadata_.model_id) {
        release();
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Predictive job model does not match reserved runtime model '" +
                metadata_.model_id + "'");
    }

    try {
        SubmitResult result = pool_->submit(runtime_, std::move(job));
        release();
        return result;
    } catch (...) {
        release();
        throw;
    }
}

bool PredictiveRuntimeHandle::valid() const {
    return active_ && pool_ && runtime_;
}

void PredictiveRuntimeHandle::release() noexcept {
    if (!active_) {
        return;
    }
    active_ = false;
    if (pool_) {
        pool_->releaseReservation(runtime_);
    }
    pool_ = nullptr;
    runtime_ = nullptr;
}

InferenceScheduler::InferenceScheduler(
    InferenceSchedulerConfig config,
    ModelRuntimePairFactory generative_factory,
    PredictiveBackendFactory predictive_factory,
    EmbeddingBackendFactory embedding_factory)
    : config_(std::move(config)),
      memory_coordinator_(
          std::make_shared<ConversationMemoryCoordinator>()),
      model_load_coordinator_(std::make_shared<ModelLoadCoordinator>(
          std::max(
              config_.generative_pool_config.memory_headroom_mb,
              std::max(
                  config_.predictive_pool_config.memory_headroom_mb,
                  config_.embedding_pool_config.memory_headroom_mb)))),
      placement_context_(PlacementAdmissionGateway::createDefault()),
      generative_pool_(
          config_.generative_pool_config,
          std::move(generative_factory),
          {},
          memory_coordinator_,
          model_load_coordinator_,
          placement_context_),
      predictive_pool_(
          config_.predictive_pool_config,
          std::move(predictive_factory),
          {},
          model_load_coordinator_,
          placement_context_),
      embedding_pool_(
          config_.embedding_pool_config,
          std::move(embedding_factory),
          {},
          model_load_coordinator_,
          placement_context_) {
    LOG_INFO("[InferenceScheduler] Configured shared model load coordinator and placement context");
}

InferenceScheduler::~InferenceScheduler() {
    shutdown(false);
}

InferenceScheduler& InferenceScheduler::getInstance() {
    static InferenceScheduler instance(configFromEnvironment());
    return instance;
}

void InferenceScheduler::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }
    shutdown_requested_ = false;
    model_load_coordinator_->setCapacityChangedCallback([this]() {
        generative_pool_.checkpoint();
    });
    model_load_coordinator_->start();
    generative_pool_.start();
    predictive_pool_.start();
    started_ = true;
    LOG_INFO("[InferenceScheduler] Started");
}

GenerativeRuntimeHandle InferenceScheduler::reserve(
    const GenerativeScheduleMetadata& metadata) {
    validateMetadata(metadata.job_id, metadata.model_id);
    GenerativeScheduleMetadata stored_metadata = metadata;
    ModelRuntime* runtime = generative_pool_.reserve(
        metadata.model_id, metadata.session_id, metadata.runtime_priority);
    return GenerativeRuntimeHandle(
        &generative_pool_,
        runtime,
        std::move(stored_metadata));
}

PredictiveRuntimeHandle InferenceScheduler::reserve(
    const PredictiveScheduleMetadata& metadata) {
    validateMetadata(metadata.job_id, metadata.model_id);
    PredictiveScheduleMetadata stored_metadata = metadata;
    PredictiveModelRuntime* runtime = predictive_pool_.reserve(
        metadata.model_id, metadata.runtime_priority);
    return PredictiveRuntimeHandle(
        &predictive_pool_,
        runtime,
        std::move(stored_metadata));
}

EmbeddingRuntimeHandle InferenceScheduler::reserve(
    const EmbeddingScheduleMetadata& metadata) {
    validateMetadata(metadata.job_id, metadata.model_id);
    EmbeddingScheduleMetadata stored_metadata = metadata;
    EmbeddingModelRuntime* runtime = embedding_pool_.reserve(
        metadata.model_id, metadata.runtime_priority);
    return EmbeddingRuntimeHandle(
        &embedding_pool_,
        runtime,
        std::move(stored_metadata));
}

std::shared_ptr<ConversationMemoryCoordinator>
InferenceScheduler::memoryCoordinator() const {
    return memory_coordinator_;
}

CancelResult InferenceScheduler::cancel(const std::string& job_id) {
    return generative_pool_.cancel(job_id);
}

void InferenceScheduler::clearSession(const std::string& model_id,
                                       const std::string& session_id) {
    generative_pool_.clearSession(model_id, session_id);
}

bool InferenceScheduler::openToolLease(
    const std::string& model_id,
    const std::string& chain_id,
    std::chrono::milliseconds ttl,
    const std::string& session_id) {
    return generative_pool_.openToolLease(model_id, chain_id, ttl, session_id);
}

bool InferenceScheduler::renewToolLease(
    const std::string& model_id,
    const std::string& chain_id,
    std::chrono::milliseconds ttl,
    const std::string& session_id) {
    return generative_pool_.renewToolLease(model_id, chain_id, ttl, session_id);
}

bool InferenceScheduler::closeToolLease(const std::string& model_id,
                                        const std::string& chain_id,
                                        const std::string& session_id) {
    return generative_pool_.closeToolLease(model_id, chain_id, session_id);
}

void InferenceScheduler::shutdown(bool force) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_requested_ = true;
    }
    model_load_coordinator_->shutdown();

    generative_pool_.stop(force);
    predictive_pool_.stop(force);
    embedding_pool_.stop(force);
    model_load_coordinator_->setCapacityChangedCallback({});
    memory_coordinator_->cancelPending();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
    }
    LOG_INFO("[InferenceScheduler] Stopped force="
             << (force ? "true" : "false"));
}

void InferenceScheduler::stop(bool force) {
    shutdown(force);
}

} // namespace scheduler
