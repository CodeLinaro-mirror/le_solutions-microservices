// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/EmbeddingBackendAdapter.h"
#include "qai_forge/orchestration/EmbeddingOrchestrator.h"
#include "qai_forge/scheduler/EmbeddingJob.h"
#include "qai_forge/scheduler/ModelLoadCoordinator.h"
#include "qai_forge/scheduler/ModelRuntime.h"
#include "qai_forge/scheduler/PlacementAdmissionGateway.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace scheduler {

class EmbeddingModelRuntime {
public:
    EmbeddingModelRuntime(
        std::string model_id,
        std::unique_ptr<EmbeddingBackendAdapter> backend,
        std::shared_ptr<EmbeddingOrchestrator> orchestrator,
        std::shared_ptr<ModelLoadCoordinator> load_coordinator,
        long model_memory_mb,
        ModelRuntimeEvents events = {},
        std::shared_ptr<PlacementAdmissionGateway> placement = {},
        uint64_t replica_id = 0);
    ~EmbeddingModelRuntime();

    EmbeddingModelRuntime(const EmbeddingModelRuntime&) = delete;
    EmbeddingModelRuntime& operator=(const EmbeddingModelRuntime&) = delete;

    void start();
    bool enqueue(EmbeddingJobPtr job, std::size_t max_queue_depth);
    void stop(bool force = false);
    // Load the model without a job so a scaled-out replica can take traffic.
    void prewarm();

    ModelRuntimeSnapshot snapshot() const;
    ModelRuntimeState state() const;
    std::string modelId() const;
    const qai_forge::execution::RuntimeId& runtimeId() const noexcept {
        return runtime_id_;
    }
    ModelRuntimeState stateRelaxed() const noexcept { return state_relaxed_.load(); }
    size_t queueDepthRelaxed() const noexcept { return queue_depth_relaxed_.load(); }
    bool hasRunningJobRelaxed() const noexcept { return has_running_job_relaxed_.load(); }
    bool healthyRelaxed() const noexcept { return healthy_relaxed_.load(); }
    std::chrono::steady_clock::time_point lastUsedAt() const;
    // Queued jobs that would be dequeued before a new job of `priority`
    // (same or higher priority lanes). Takes the runtime mutex; the pool
    // already calls snapshot() under its own lock, so the order is the same.
    size_t queueDepthAtOrAbove(qai_forge::RuntimePriority priority) const;

private:
    void executorLoop();
    void ensureModelLoaded();
    bool unloadBackend(bool force);
    void recoverBackend();
    void setState(ModelRuntimeState state);
    void notifyStateChanged(ModelRuntimeState state);
    void failJobs(std::deque<EmbeddingJobPtr> jobs,
                  const GenAIException& error);

    static void notifyComplete(
        const EmbeddingJobPtr& job,
        const qai_forge::EmbeddingResponse& response);
    static void notifyError(
        const EmbeddingJobPtr& job,
        const GenAIException& error);

    const std::string model_id_;
    const qai_forge::execution::RuntimeId runtime_id_;
    std::atomic<ModelRuntimeState> state_relaxed_{ModelRuntimeState::NotResident};
    std::atomic<size_t> queue_depth_relaxed_{0};
    std::atomic<bool> has_running_job_relaxed_{false};
    std::atomic<bool> healthy_relaxed_{false};
    std::shared_ptr<PlacementAdmissionGateway> placement_;
    PlacementReservation placement_reservation_;
    std::unique_ptr<EmbeddingBackendAdapter> backend_;
    std::shared_ptr<EmbeddingOrchestrator> orchestrator_;
    std::shared_ptr<ModelLoadCoordinator> load_coordinator_;
    ModelRuntimeEvents events_;
    long model_memory_mb_ = 512;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread executor_thread_;
    // One FIFO lane per RuntimePriority (indexed by the enum value); the
    // executor always pops the highest non-empty lane. Guarded by mutex_.
    static constexpr std::size_t kPriorityLanes = 4;
    std::array<std::deque<EmbeddingJobPtr>, kPriorityLanes> lanes_;
    std::size_t queuedLocked() const;
    EmbeddingJobPtr popNextLocked();
    EmbeddingJobPtr running_job_;

    bool started_ = false;
    bool stop_requested_ = false;
    bool prewarm_requested_ = false;
    bool backend_started_ = false;
    bool use_lock_written_ = false;
    ModelRuntimeState state_ = ModelRuntimeState::NotResident;
    bool backend_healthy_ = false;
    std::chrono::steady_clock::time_point last_used_at_ =
        std::chrono::steady_clock::now();
};

}  // namespace scheduler
