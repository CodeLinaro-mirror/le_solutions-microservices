// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/backend/PredictiveBackendAdapter.h"
#include "qai_forge/execution/ExecutionPlan.h"
#include "qai_forge/orchestration/PredictiveOrchestrator.h"
#include "qai_forge/scheduler/ModelLoadCoordinator.h"
#include "qai_forge/scheduler/ModelRuntime.h"
#include "qai_forge/scheduler/PlacementAdmissionGateway.h"
#include "qai_forge/scheduler/PredictiveJob.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace scheduler {

// Predictive analog of ModelRuntimeAdmissionSnapshot (ModelRuntime.h).
// batch_capacity is a SAMPLE count (not a job-slot count — see
// PredictiveModelRuntime::requestBatchSize()), since one PredictiveJob can
// itself represent more than one sample (leading shape dim > 1). Used by
// PredictiveModelPool::promoteBacklogsLocked() to size each promotion pass
// in samples rather than a flat one-job cap.
struct PredictiveAdmissionSnapshot {
    size_t batch_capacity = 1;
    size_t queued_samples = 0;
};

// Owns one predictive model's bounded FIFO and backend lifecycle. One executor
// thread performs cold load and inference serially for that model.
class PredictiveModelRuntime {
public:
    PredictiveModelRuntime(
        std::string model_id,
        std::unique_ptr<PredictiveBackendAdapter> backend,
        std::shared_ptr<PredictiveOrchestrator> orchestrator,
        std::shared_ptr<ModelLoadCoordinator> load_coordinator,
        long model_memory_mb,
        std::shared_ptr<PlacementAdmissionGateway> placement,
        ModelRuntimeEvents events = {},
        uint64_t replica_id = 0,
        qai_forge::RuntimePriority native_priority =
            qai_forge::RuntimePriority::NORMAL);
    ~PredictiveModelRuntime();

    PredictiveModelRuntime(const PredictiveModelRuntime&) = delete;
    PredictiveModelRuntime& operator=(const PredictiveModelRuntime&) = delete;
    PredictiveModelRuntime(PredictiveModelRuntime&&) = delete;
    PredictiveModelRuntime& operator=(PredictiveModelRuntime&&) = delete;

    void start();

    // Loads the model without a job, so the replica can accept work as soon
    // as it is ready. A failed load is logged and leaves the replica Failed.
    void prewarm();
    bool enqueue(PredictiveJobPtr job, size_t max_queue_depth);

    // Pops and returns every currently-queued job (FIFO order), leaving the
    // queue empty. Used by PredictiveModelPool to flush a victim replica's
    // queue into the priority backlog once, at priority-promotion time.
    // Does not notify callbacks. Mirrors ModelRuntime::drainQueuedJobs().
    // Predictive jobs are fully self-contained (TensorInferenceRequest has
    // no session/runtime affinity), so no reprepare step is needed on
    // migration.
    std::vector<PredictiveJobPtr> drainQueuedJobs();

    // PredictiveBackendAdapter cannot interrupt a running infer(), so force=true still
    // joins the executor and waits for in-flight work before backend teardown.
    void stop(bool force = false);

    ModelRuntimeSnapshot snapshot() const;
    ModelRuntimeState state() const;
    std::string modelId() const;
    const qai_forge::execution::RuntimeId& runtimeId() const noexcept {
        return runtime_id_;
    }
    std::chrono::steady_clock::time_point lastUsedAt() const;

    // Sample-count-based admission snapshot — see PredictiveAdmissionSnapshot's
    // doc comment. Used by PredictiveModelPool::promoteBacklogsLocked() to
    // size each promotion pass to actual open batch room (in samples),
    // instead of a flat one-job-per-tick cap.
    PredictiveAdmissionSnapshot admissionSnapshot() const;

    // Number of samples one TensorInferenceRequest represents (the leading
    // dimension of its first input tensor's shape, or 0/1 if that shape is
    // absent/degenerate — mirrors the anonymous-namespace helper previously
    // private to PredictiveModelRuntime.cpp's executorLoop(), now exposed so
    // PredictiveModelPool's promotion sizing can compute the same figure
    // consistently).
    static size_t requestBatchSize(const TensorInferenceRequest& request);

    // Lock-free, best-effort reads of routing-relevant state. Used by
    // PredictiveModelPool's candidate selection so routing never has to take
    // this runtime's mutex_ while holding the pool-wide lock. The
    // authoritative, mutex-protected check remains enqueue().
    ModelRuntimeState stateRelaxed() const noexcept {
        return state_relaxed_.load(std::memory_order_relaxed);
    }
    size_t queueDepthRelaxed() const noexcept {
        return queue_depth_relaxed_.load(std::memory_order_relaxed);
    }
    bool hasRunningJobRelaxed() const noexcept {
        return has_running_job_relaxed_.load(std::memory_order_relaxed);
    }
    bool healthyRelaxed() const noexcept {
        return healthy_relaxed_.load(std::memory_order_relaxed);
    }
    // Samples per batch; 1 until the first computation.
    size_t batchCapacityRelaxed() const noexcept {
        const size_t cached = cached_batch_capacity_.load(std::memory_order_relaxed);
        return cached > 0 ? cached : 1;
    }

private:
    void executorLoop();
    void ensureModelLoaded();
    bool unloadBackend();
    void recoverBackend();
    void setState(ModelRuntimeState state);
    void notifyStateChanged(ModelRuntimeState state);
    void failJobs(std::deque<PredictiveJobPtr> jobs,
                  const GenAIException& error);
    // Computes and caches batch_capacity_/cached_batch_capacity_ once from
    // ModelConfigManager metadata. Safe to call multiple times (no-op after
    // the first successful computation). Called from start() so the cached
    // atomic is readable cross-thread (by PredictiveModelPool's background
    // promotion thread) before the executor thread itself needs it.
    void ensureBatchCapacityComputed();

    static void notifyComplete(const PredictiveJobPtr& job,
                               TensorInferenceResponse&& response);
    static void notifyError(const PredictiveJobPtr& job,
                            const GenAIException& error);

    struct QueuedJob {
        PredictiveJobPtr job;
        std::chrono::steady_clock::time_point enqueued_at;
    };

    const std::string model_id_;
    const qai_forge::execution::RuntimeId runtime_id_;
    std::unique_ptr<PredictiveBackendAdapter> backend_;
    std::shared_ptr<PredictiveOrchestrator> orchestrator_;
    std::shared_ptr<ModelLoadCoordinator> load_coordinator_;
    std::shared_ptr<PlacementAdmissionGateway> placement_;
    PlacementReservation placement_reservation_;
    ModelRuntimeEvents events_;
    long model_memory_mb_ = 512;
    // Patched into ExecutionPlan before initialize() — mirrors ModelRuntime.
    const qai_forge::RuntimePriority native_priority_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread executor_thread_;
    std::list<QueuedJob> queue_;
    PredictiveJobPtr running_job_;

    bool started_ = false;
    bool stop_requested_ = false;
    bool prewarm_requested_ = false;  // guarded by mutex_
    bool backend_started_ = false;
    bool use_lock_written_ = false;
    ModelRuntimeState state_ = ModelRuntimeState::NotResident;
    bool backend_healthy_ = false;
    std::chrono::steady_clock::time_point last_used_at_ =
        std::chrono::steady_clock::now();

    // Physical batch capacity derived from the model's declared input
    // shapes. Still used by executorLoop() directly (guarded by mutex_ at
    // first-computation time only — see ensureBatchCapacityComputed()).
    std::optional<size_t> batch_capacity_;
    // Cross-thread-readable mirror of batch_capacity_, populated once by
    // ensureBatchCapacityComputed() (called from start()). 0 means "not
    // yet computed" (treated as capacity 1 by callers, matching
    // executorLoop()'s own `computed = 1` default). See
    // PredictiveAdmissionSnapshot.
    std::atomic<size_t> cached_batch_capacity_{0};

    // Mirrors of state_/queue_.size()/running_job_/backend_healthy_ above,
    // kept in sync wherever those are mutated, so routing can read them
    // without taking mutex_. See the *Relaxed() accessors.
    std::atomic<ModelRuntimeState> state_relaxed_{ModelRuntimeState::NotResident};
    std::atomic<size_t> queue_depth_relaxed_{0};
    std::atomic<bool> has_running_job_relaxed_{false};
    std::atomic<bool> healthy_relaxed_{false};
};

} // namespace scheduler
