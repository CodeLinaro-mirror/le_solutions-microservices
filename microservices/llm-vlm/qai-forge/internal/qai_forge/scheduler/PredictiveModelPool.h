// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/scheduler/PredictiveModelRuntime.h"
#include "qai_forge/scheduler/PredictiveJob.h"
#include "qai_forge/scheduler/PlacementAdmissionGateway.h"
#include "qai_forge/scheduler/WarmModelPool.h"
#include "qai_forge/scheduler/IRequestRoutingPolicy.h"
#include "qai_forge/backend/BackendFactory.h"
#include "qai_forge/dto/TensorDTOs.h"
#include "qai_forge/RuntimePriority.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace scheduler {

// ─────────────────────────────────────────────────────────────────────────────
// PredictiveModelPool — Manages warm predictive model residency
//
// Similar to WarmModelPool but for predictive AI models (classification,
// detection, segmentation). Key differences:
//   - One bounded FIFO per model; public infer() remains synchronous
//   - No tool-chain leases — predictive models are stateless
//   - Simpler lifecycle — no activation/drain coordination
//
// The pool manages:
//   - Multiple PredictiveModelRuntime instances (one per loaded replica)
//   - LRU eviction when max_active_models is exceeded
//   - Idle-timeout eviction for unused models
//   - Memory headroom enforcement
//
// Replica model: mirrors WarmModelPool — one model_id may have
// 1..max_replicas_per_model concurrently-resident PredictiveModelRuntime
// instances, each identified by a distinct
// qai_forge::execution::RuntimeId{model_id, replica_id}. With the default
// max_replicas_per_model == 1 this class behaves identically to the
// single-runtime-per-model design.
//
// Priority backlog/promotion: mirrors WarmModelPool's victim-selection +
// per-(model_id, tier) backlog + capacity-aware promotion design —
// sample-based capacity instead of slot-based, no needs_reprepare step
// since TensorInferenceRequest is fully self-contained. Runs on a
// dedicated background thread (eventLoop()), since (unlike WarmModelPool)
// this pool has no other periodic driver to piggyback promotion on.
//
// Background teardown ("reaper") for evicted runtimes: separately from the
// priority event loop above, eviction hands off the slow synchronous
// stop() (worker-process unload IPC + DSP reclaim sleep) to a dedicated
// reaper thread instead of running it while mutex_ is held, so other
// models' reserve()/submit() calls are never blocked behind one model's
// eviction. This is orthogonal to the priority backlog/promotion event
// loop — one thread tears down evicted replicas asynchronously, the other
// drives priority-backlog promotion and victim retirement.
//
// Concurrency model:
//   - Different models (or replicas) run concurrently (each in its own
//     PredictiveModelRuntime)
//   - Same-replica requests are serialized by that runtime's executor thread
//
// Thread safety: All public methods are thread-safe.
// ─────────────────────────────────────────────────────────────────────────────
class PredictiveModelPool {
public:
    /**
     * Construct a pool with the given configuration.
     *
     * @param config   Pool configuration (max models, idle timeout, etc.)
     * @param factory  Optional factory for creating backend instances.
     *                 If not provided, uses BackendFactory::createPredictiveBackendForModel.
     */
    explicit PredictiveModelPool(WarmModelPoolConfig config,
                                 PredictiveBackendFactory factory = {},
                                 ModelRuntimeEvents runtime_events = {},
                                 std::shared_ptr<ModelLoadCoordinator>
                                     load_coordinator = {},
                                 std::shared_ptr<PlacementAdmissionGateway>
                                     placement = {},
                                 std::shared_ptr<IRequestRoutingPolicy>
                                     routing_policy = {});

    ~PredictiveModelPool();

    PredictiveModelPool(const PredictiveModelPool&) = delete;
    PredictiveModelPool& operator=(const PredictiveModelPool&) = delete;
    PredictiveModelPool(PredictiveModelPool&&) = delete;
    PredictiveModelPool& operator=(PredictiveModelPool&&) = delete;

    // Starts the background promotion/retirement event loop thread. Mirrors
    // WarmModelPool::start(). Must be called once before priority backlog
    // promotion (§11) or retire-watch of victim replicas will run; reserve()/
    // submit() work without calling start() but backlogged jobs will only
    // ever drain via the Idle-transition same-tier reclaim path (§4.4
    // analog), never via periodic/cross-tier promotion.
    void start();

    /** @brief Reserve a predictive runtime without passing request payload.
     *  priority selects/creates a replica whose native_priority matches,
     *  subject to max_priority_driven_replicas_per_model — mirrors
     *  WarmModelPool::reserve()'s priority-aware routing (plan section 6). */
    PredictiveModelRuntime* reserve(const std::string& model_id,
                                    qai_forge::RuntimePriority priority =
                                        qai_forge::RuntimePriority::NORMAL);

    /** @brief Submit a job to the reserved runtime's bounded FIFO. */
    SubmitResult submit(PredictiveModelRuntime*& runtime,
                        PredictiveJobPtr job);

    /** @brief Release one pending runtime reservation. */
    void releaseReservation(PredictiveModelRuntime* runtime) noexcept;

    /**
     * Get a snapshot of the pool state (for monitoring/debugging).
     */
    ModelPoolSnapshot snapshot() const;

    /**
     * Stop the pool and unload all models.
     *
     * @param force  Preserved for API symmetry; predictive inference cannot be
     *               interrupted, so both modes wait for in-flight work.
     */
    void stop(bool force = false);

private:
    struct RuntimeRecord {
        std::unique_ptr<PredictiveModelRuntime> runtime;
        size_t reservation_count = 0;
        // Priority baked in at creation time (ExecutionPlan::priority) —
        // mirrors WarmModelPool::RuntimeRecord::native_priority.
        qai_forge::RuntimePriority native_priority =
            qai_forge::RuntimePriority::NORMAL;
        // True if this replica was created specifically for priority
        // diversity (counts against max_priority_driven_replicas_per_model).
        bool priority_driven = false;
        // True while this replica drains to retirement (victim of a
        // priority promotion). New tier-matching submissions no longer
        // land here. Mirrors WarmModelPool::RuntimeRecord::
        // retiring_for_priority.
        bool retiring_for_priority = false;
        // True if added by proactive scale-out (uses the shorter
        // extra_replica_idle_timeout).
        bool scaled_out = false;
        // True if the pool created and warmed this replica without a job
        // (scale-out or minimum replicas). Such a replica is dropped if its
        // warm-up fails.
        bool pool_created = false;
    };

    // Proactive scale-out: when the replica a request is routed to has no
    // free slot, warm up one more replica on an idle HTP. The request still
    // goes to the existing replica.
    void maybeScaleOutLocked(
        const std::string& model_id,
        qai_forge::RuntimePriority priority,
        const std::vector<RuntimeCandidate>& candidates,
        const qai_forge::execution::RuntimeId& chosen);
    // Room for one more replica without evicting any other model.
    bool hasCapacityWithoutEvictionLocked(const std::string& model_id) const;
    // Drops pool-created replicas whose warm-up failed.
    void reapFailedScaledOutLocked();
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>
        last_scale_out_;

    void evictIfNeeded(const std::string& model_id_to_load);
    bool ensureCapacityLocked(const std::string& model_id_to_load);
    void evictIdleModels();
    // Publishes each resident replica's queued + running load to the
    // placement gateway (throttled), so new replicas land on the least busy HTP.
    void publishLoadLocked();
    std::chrono::steady_clock::time_point last_load_publish_{};

    RuntimeRecord& routeOrCreateRuntimeLocked(
        const std::string& model_id,
        qai_forge::RuntimePriority priority = qai_forge::RuntimePriority::NORMAL);
    RuntimeRecord& createRuntimeLocked(
        const qai_forge::execution::RuntimeId& runtime_id,
        qai_forge::RuntimePriority priority = qai_forge::RuntimePriority::NORMAL,
        bool priority_driven = false);
    RuntimeRecord* firstReplicaRecordLocked(const std::string& model_id);
    const std::vector<qai_forge::execution::RuntimeId>* replicasForModelLocked(
        const std::string& model_id) const;
    size_t activeModelCount() const;
    long availableMemoryMb() const;
    long modelMemoryMb(const std::string& model_id) const;

    /* Background teardown ("reaper") for evicted runtimes — lets eviction
     * hand off the slow synchronous stop() (worker-process unload IPC +
     * DSP reclaim sleep) to a dedicated thread instead of running it while
     * mutex_ is held, so other models' reserve()/submit() calls are never
     * blocked behind one model's eviction.
	 */
    void reaperLoop();
    void enqueueForTeardown(std::unique_ptr<PredictiveModelRuntime> victim);

    // Background event loop: retire-watch for drained
    // retiring_for_priority records, then promoteBacklogsLocked(). Mirrors
    // WarmModelPool::eventLoop()/planActionsLocked(), simplified since this
    // pool has no activate/drain lifecycle to interleave with (predictive
    // runtimes are always either loaded-on-demand inside reserve()'s
    // synchronous path, or idle-evicted — there is no separate async
    // "activate" step the way WarmModelPool's ModelRuntime has).
    void eventLoop();
    // Retires any retiring_for_priority record whose queue and running job
    // have both drained. Returns true if anything was retired (used to
    // decide whether to keep looping without sleeping).
    bool retireDrainedVictimsLocked();
    // Promotes backlogged jobs into resident tiers above them, sized by
    // each destination's open batch room (in samples — see
    // PredictiveAdmissionSnapshot). Mirrors
    // WarmModelPool::promoteBacklogsLocked().
    void promoteBacklogsLocked(std::chrono::steady_clock::time_point now);
    // Nearest resident/accepting replica whose native_priority is strictly
    // greater than `tier`, or nullptr if none exists. Mirrors
    // WarmModelPool::nearestResidentAboveLocked().
    RuntimeRecord* nearestResidentAboveLocked(const std::string& model_id,
                                              qai_forge::RuntimePriority tier);
    std::chrono::steady_clock::time_point nextPromotionDeadlineLocked(
        std::chrono::steady_clock::time_point now) const;
    void handleRuntimeStateChanged(
        const qai_forge::execution::RuntimeId& runtime_id,
        ModelRuntimeState state);

    WarmModelPoolConfig config_;
    PredictiveBackendFactory factory_;
    ModelRuntimeEvents runtime_events_;
    std::shared_ptr<ModelLoadCoordinator> load_coordinator_;
    bool owns_load_coordinator_ = false;
    std::shared_ptr<PlacementAdmissionGateway> placement_;
    std::shared_ptr<IRequestRoutingPolicy> routing_policy_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread event_thread_;
    bool started_ = false;
    bool shutdown_requested_ = false;
    bool event_pending_ = false;
    std::unordered_map<qai_forge::execution::RuntimeId, RuntimeRecord,
                       qai_forge::execution::RuntimeIdHash> runtimes_;
    // Mirrors WarmModelPool::replicas_by_model_ — see its doc comment.
    std::unordered_map<std::string, std::vector<qai_forge::execution::RuntimeId>>
        replicas_by_model_;

    /* Victims removed from runtimes_ under mutex_ but not yet torn down.
     * Counted in pending_reclaims_ (guarded by mutex_) so ensureCapacityLocked
     * can tell admission is still memory-constrained even though the OS
     * hasn't reflected the pending reclaim(s) yet.
	 */
    size_t pending_reclaims_ = 0;
    std::deque<std::unique_ptr<PredictiveModelRuntime>> reaper_queue_;
    std::mutex reaper_mutex_;
    std::condition_variable reaper_cv_;
    bool reaper_shutdown_ = false;
    std::thread reaper_thread_;

    // Per-(model_id, RuntimePriority tier) backlog of jobs whose tier has
    // no matching resident replica. Ordered high->low priority. Unlike
    // WarmModelPool's PriorityModelQueue-based backlog, predictive jobs
    // have no JobPriority lanes, so a plain FIFO deque per tier suffices.
    std::unordered_map<std::string,
                       std::map<qai_forge::RuntimePriority,
                                std::deque<PredictiveJobPtr>,
                                std::greater<qai_forge::RuntimePriority>>>
        priority_backlogs_;
    // Last time a backlog promotion ran for a given model_id. Paces the
    // periodic fairness trigger (WarmModelPoolConfig::
    // priority_backlog_promotion_interval, reused as-is).
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>
        last_promotion_time_;
};

} // namespace scheduler
