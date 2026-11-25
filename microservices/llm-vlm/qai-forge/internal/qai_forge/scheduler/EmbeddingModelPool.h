// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/scheduler/EmbeddingModelRuntime.h"
#include "qai_forge/scheduler/EmbeddingJob.h"
#include "qai_forge/scheduler/PlacementAdmissionGateway.h"
#include "qai_forge/scheduler/WarmModelPool.h"
#include "qai_forge/scheduler/IRequestRoutingPolicy.h"
#include "qai_forge/backend/BackendFactory.h"
#include "qai_forge/dto/EmbeddingDTOs.h"
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace scheduler {

// ─────────────────────────────────────────────────────────────────────────────
// EmbeddingModelPool — Manages warm embedding model residency
//
// Similar to WarmModelPool but for embedding AI models (classification,
// detection, segmentation). Key differences:
//   - One bounded FIFO per model; public infer() remains synchronous
//   - No tool-chain leases — embedding models are stateless
//   - Simpler lifecycle — no activation/drain coordination
//
// The pool manages:
//   - Multiple EmbeddingModelRuntime instances (one per loaded replica)
//   - LRU eviction when max_active_models is exceeded
//   - Idle-timeout eviction for unused models
//   - Memory headroom enforcement
//
// Replica model: mirrors WarmModelPool — one model_id may have
// 1..max_replicas_per_model concurrently-resident EmbeddingModelRuntime
// instances, each identified by a distinct
// qai_forge::execution::RuntimeId{model_id, replica_id}. With the default
// max_replicas_per_model == 1 this class behaves identically to the
// single-runtime-per-model design.
//
// Concurrency model:
//   - Different models (or replicas) run concurrently (each in its own
//     EmbeddingModelRuntime)
//   - Same-replica requests are serialized by that runtime's executor thread
//
// Thread safety: All public methods are thread-safe.
// ─────────────────────────────────────────────────────────────────────────────
class EmbeddingModelPool {
public:
    /**
     * Construct a pool with the given configuration.
     *
     * @param config   Pool configuration (max models, idle timeout, etc.)
     * @param factory  Optional factory for creating backend instances.
     *                 If not provided, uses BackendFactory::createEmbeddingBackendForModel.
     */
    explicit EmbeddingModelPool(WarmModelPoolConfig config,
                                 EmbeddingBackendFactory factory = {},
                                 ModelRuntimeEvents runtime_events = {},
                                 std::shared_ptr<ModelLoadCoordinator>
                                     load_coordinator = {},
                                 std::shared_ptr<PlacementAdmissionGateway>
                                     placement = {},
                                 std::shared_ptr<IRequestRoutingPolicy>
                                     routing_policy = {});

    ~EmbeddingModelPool();

    EmbeddingModelPool(const EmbeddingModelPool&) = delete;
    EmbeddingModelPool& operator=(const EmbeddingModelPool&) = delete;
    EmbeddingModelPool(EmbeddingModelPool&&) = delete;
    EmbeddingModelPool& operator=(EmbeddingModelPool&&) = delete;

    /** @brief Reserve a embedding runtime without passing request payload. */
    EmbeddingModelRuntime* reserve(
        const std::string& model_id,
        qai_forge::RuntimePriority priority =
            qai_forge::RuntimePriority::NORMAL);

    /** @brief Submit a job to the reserved runtime's bounded FIFO. */
    SubmitResult submit(EmbeddingModelRuntime*& runtime,
                        EmbeddingJobPtr job);

    /** @brief Release one pending runtime reservation. */
    void releaseReservation(EmbeddingModelRuntime* runtime) noexcept;

    /**
     * Get a snapshot of the pool state (for monitoring/debugging).
     */
    ModelPoolSnapshot snapshot() const;

    /**
     * Stop the pool and unload all models.
     *
     * @param force  Preserved for API symmetry; embedding inference cannot be
     *               interrupted, so both modes wait for in-flight work.
     */
    void stop(bool force = false);

private:
    struct RuntimeRecord {
        std::unique_ptr<EmbeddingModelRuntime> runtime;
        size_t reservation_count = 0;
        // Added by proactive scale-out rather than by the first request.
        // Such replicas are not routed to until loaded, are dropped if the
        // load fails, and use extra_replica_idle_timeout.
        bool scaled_out = false;
    };

    // Same roles as in PredictiveModelPool/WarmModelPool: publish this
    // pool's replica load to the shared HtpLoadTracker, add a replica when
    // the routed one is busy, and drop scaled-out replicas that failed.
    void publishLoadLocked();
    void maybeScaleOutLocked(
        const std::string& model_id,
        const std::vector<RuntimeCandidate>& candidates,
        const qai_forge::execution::RuntimeId& chosen);
    void reapFailedScaledOutLocked();
    bool hasCapacityWithoutEvictionLocked(const std::string& model_id) const;
    void eraseRuntimeLocked(const qai_forge::execution::RuntimeId& runtime_id);

    void evictIfNeeded(const std::string& model_id_to_load);
    bool ensureCapacityLocked(const std::string& model_id_to_load);
    void evictIdleModels();
    RuntimeRecord& routeOrCreateRuntimeLocked(
        const std::string& model_id,
        qai_forge::RuntimePriority priority);
    RuntimeRecord& createRuntimeLocked(
        const qai_forge::execution::RuntimeId& runtime_id);
    RuntimeRecord* firstReplicaRecordLocked(const std::string& model_id);
    const std::vector<qai_forge::execution::RuntimeId>* replicasForModelLocked(
        const std::string& model_id) const;
    size_t activeModelCount() const;
    long availableMemoryMb() const;
    long modelMemoryMb(const std::string& model_id) const;

    WarmModelPoolConfig config_;
    EmbeddingBackendFactory factory_;
    ModelRuntimeEvents runtime_events_;
    std::shared_ptr<ModelLoadCoordinator> load_coordinator_;
    bool owns_load_coordinator_ = false;
    std::shared_ptr<PlacementAdmissionGateway> placement_;
    std::shared_ptr<IRequestRoutingPolicy> routing_policy_;
    mutable std::mutex mutex_;
    bool shutdown_requested_ = false;
    std::unordered_map<qai_forge::execution::RuntimeId, RuntimeRecord,
                       qai_forge::execution::RuntimeIdHash> runtimes_;
    // Mirrors WarmModelPool::replicas_by_model_ — see its doc comment.
    std::unordered_map<std::string, std::vector<qai_forge::execution::RuntimeId>>
        replicas_by_model_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>
        last_scale_out_;
    std::chrono::steady_clock::time_point last_load_publish_{};
};

} // namespace scheduler
