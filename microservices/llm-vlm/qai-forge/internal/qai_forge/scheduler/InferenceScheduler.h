// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/BackendFactory.h"
#include "qai_forge/scheduler/CancelResult.h"
#include "qai_forge/scheduler/EmbeddingModelPool.h"
#include "qai_forge/scheduler/GenerativeJob.h"
#include "qai_forge/scheduler/ModelLoadCoordinator.h"
#include "qai_forge/scheduler/PredictiveModelPool.h"
#include "qai_forge/scheduler/WarmModelPool.h"
#include "qai_forge/RuntimePriority.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace scheduler {

struct GenerativeScheduleMetadata {
    std::string job_id;
    std::string model_id;
    std::string session_id;
    JobPriority priority = JobPriority::ANY_REQUEST;
    // Native runtime priority (QNN/SNPE/GenIE/LiteRT), distinct from the
    // above software-queue priority. Selects/creates a replica at this
    // tier — see WarmModelPool::reserve().
    qai_forge::RuntimePriority runtime_priority =
        qai_forge::RuntimePriority::NORMAL;
};

struct PredictiveScheduleMetadata {
    std::string job_id;
    std::string model_id;
    qai_forge::RuntimePriority runtime_priority =
        qai_forge::RuntimePriority::NORMAL;
};

struct EmbeddingScheduleMetadata {
    std::string job_id;
    std::string model_id;
    qai_forge::RuntimePriority runtime_priority =
        qai_forge::RuntimePriority::NORMAL;
};

inline WarmModelPoolConfig defaultPredictivePoolConfig() {
    WarmModelPoolConfig config;
    config.max_queue_depth_per_model = 12;
    return config;
}

struct InferenceSchedulerConfig {
    WarmModelPoolConfig generative_pool_config;
    WarmModelPoolConfig predictive_pool_config = defaultPredictivePoolConfig();
    WarmModelPoolConfig embedding_pool_config = defaultPredictivePoolConfig();
};

class GenerativeRuntimeHandle {
public:
    GenerativeRuntimeHandle() = default;
    ~GenerativeRuntimeHandle();

    GenerativeRuntimeHandle(const GenerativeRuntimeHandle&) = delete;
    GenerativeRuntimeHandle& operator=(const GenerativeRuntimeHandle&) = delete;
    GenerativeRuntimeHandle(GenerativeRuntimeHandle&& other) noexcept;
    GenerativeRuntimeHandle& operator=(GenerativeRuntimeHandle&& other) noexcept;

    SubmitResult submit(GenerativeJobPtr job);
    bool valid() const;

private:
    friend class InferenceScheduler;

    GenerativeRuntimeHandle(WarmModelPool* pool,
                            ModelRuntime* runtime,
                            GenerativeScheduleMetadata metadata) noexcept;
    void release() noexcept;

    WarmModelPool* pool_ = nullptr;
    ModelRuntime* runtime_ = nullptr;
    GenerativeScheduleMetadata metadata_;
    bool active_ = false;
};

class EmbeddingRuntimeHandle {
public:
    EmbeddingRuntimeHandle() = default;
    ~EmbeddingRuntimeHandle();

    EmbeddingRuntimeHandle(const EmbeddingRuntimeHandle&) = delete;
    EmbeddingRuntimeHandle& operator=(const EmbeddingRuntimeHandle&) = delete;
    EmbeddingRuntimeHandle(EmbeddingRuntimeHandle&& other) noexcept;
    EmbeddingRuntimeHandle& operator=(EmbeddingRuntimeHandle&& other) noexcept;

    SubmitResult submit(EmbeddingJobPtr job);
    bool valid() const;

private:
    friend class InferenceScheduler;

    EmbeddingRuntimeHandle(EmbeddingModelPool* pool,
                           EmbeddingModelRuntime* runtime,
                           EmbeddingScheduleMetadata metadata) noexcept;
    void release() noexcept;

    EmbeddingModelPool* pool_ = nullptr;
    EmbeddingModelRuntime* runtime_ = nullptr;
    EmbeddingScheduleMetadata metadata_;
    bool active_ = false;
};

class PredictiveRuntimeHandle {
public:
    PredictiveRuntimeHandle() = default;
    ~PredictiveRuntimeHandle();

    PredictiveRuntimeHandle(const PredictiveRuntimeHandle&) = delete;
    PredictiveRuntimeHandle& operator=(const PredictiveRuntimeHandle&) = delete;
    PredictiveRuntimeHandle(PredictiveRuntimeHandle&& other) noexcept;
    PredictiveRuntimeHandle& operator=(PredictiveRuntimeHandle&& other) noexcept;

    SubmitResult submit(PredictiveJobPtr job);
    bool valid() const;

private:
    friend class InferenceScheduler;

    PredictiveRuntimeHandle(PredictiveModelPool* pool,
                            PredictiveModelRuntime* runtime,
                            PredictiveScheduleMetadata metadata) noexcept;
    void release() noexcept;

    PredictiveModelPool* pool_ = nullptr;
    PredictiveModelRuntime* runtime_ = nullptr;
    PredictiveScheduleMetadata metadata_;
    bool active_ = false;
};

// Admits typed inference metadata and returns a move-only runtime reservation.
// Request payload construction and callback semantics remain in QaiForge.
class InferenceScheduler {
public:
    explicit InferenceScheduler(
        InferenceSchedulerConfig config = {},
        ModelRuntimePairFactory generative_factory = {},
        PredictiveBackendFactory predictive_factory = {},
        EmbeddingBackendFactory embedding_factory = {});
    ~InferenceScheduler();

    InferenceScheduler(const InferenceScheduler&) = delete;
    InferenceScheduler& operator=(const InferenceScheduler&) = delete;
    InferenceScheduler(InferenceScheduler&&) = delete;
    InferenceScheduler& operator=(InferenceScheduler&&) = delete;

    static InferenceScheduler& getInstance();

    void start();
    GenerativeRuntimeHandle reserve(
        const GenerativeScheduleMetadata& metadata);
    PredictiveRuntimeHandle reserve(
        const PredictiveScheduleMetadata& metadata);
    EmbeddingRuntimeHandle reserve(
        const EmbeddingScheduleMetadata& metadata);
    std::shared_ptr<ConversationMemoryCoordinator> memoryCoordinator() const;
    CancelResult cancel(const std::string& job_id);

    // Affinity-targeted when session_id has a live mapping; otherwise
    // broadcasts to every resident replica of model_id — see
    // WarmModelPool::clearSession() for the full rationale.
    void clearSession(const std::string& model_id, const std::string& session_id);

    bool openToolLease(const std::string& model_id,
                       const std::string& chain_id,
                       std::chrono::milliseconds ttl,
                       const std::string& session_id = std::string());
    bool renewToolLease(const std::string& model_id,
                        const std::string& chain_id,
                        std::chrono::milliseconds ttl,
                        const std::string& session_id = std::string());
    bool closeToolLease(const std::string& model_id,
                        const std::string& chain_id,
                        const std::string& session_id = std::string());

    void shutdown(bool force = false);
    void stop(bool force = false);

private:
    InferenceSchedulerConfig config_;

    mutable std::mutex mutex_;
    bool started_ = false;
    bool shutdown_requested_ = false;

    std::shared_ptr<ConversationMemoryCoordinator> memory_coordinator_;
    std::shared_ptr<ModelLoadCoordinator> model_load_coordinator_;
    // Shared across both pools so generative and predictive residents
    // contend for the same underlying HTP/device capacity accounting.
    std::shared_ptr<PlacementAdmissionGateway> placement_context_;
    WarmModelPool generative_pool_;
    PredictiveModelPool predictive_pool_;
    EmbeddingModelPool embedding_pool_;
};

} // namespace scheduler
