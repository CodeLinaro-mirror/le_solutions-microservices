// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/PredictiveModelPool.h"
#include "qai_forge/backend/BackendFactory.h"
#include "qai_forge/backend/PredictiveBackendAdapter.h"
#include "qai_forge/scheduler/ScaleOutPolicy.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/managers/SystemResourceManager.h"
#include "qai_forge/utils/Logger.h"
#include <algorithm>
#include <stdexcept>

namespace scheduler {

namespace {

RuntimeCandidateState toRoutingState(ModelRuntimeState state) {
    switch (state) {
        case ModelRuntimeState::NotResident:
            return RuntimeCandidateState::NotResident;
        case ModelRuntimeState::Loading:
            return RuntimeCandidateState::Loading;
        case ModelRuntimeState::Idle:
            return RuntimeCandidateState::Idle;
        case ModelRuntimeState::Running:
            return RuntimeCandidateState::Running;
        case ModelRuntimeState::Draining:
            return RuntimeCandidateState::Draining;
        case ModelRuntimeState::Evicting:
            return RuntimeCandidateState::Evicting;
        case ModelRuntimeState::Failed:
            return RuntimeCandidateState::Failed;
        case ModelRuntimeState::Stopped:
            return RuntimeCandidateState::Stopped;
    }
    return RuntimeCandidateState::NotResident;
}

std::shared_ptr<IRequestRoutingPolicy> defaultRoutingPolicy() {
    return std::make_shared<LeastQueueDepthRoutingPolicy>();
}

void markDispatched(const PredictiveJobPtr& job) {
    job->trace.mark("dispatched");
}

void markBacklogged(const PredictiveJobPtr& job) {
    job->trace.mark("backlogged");
}

} // namespace

PredictiveModelPool::PredictiveModelPool(
    WarmModelPoolConfig config,
    PredictiveBackendFactory factory,
    ModelRuntimeEvents runtime_events,
    std::shared_ptr<ModelLoadCoordinator> load_coordinator,
    std::shared_ptr<PlacementAdmissionGateway> placement,
    std::shared_ptr<IRequestRoutingPolicy> routing_policy)
    : config_(std::move(config))
    , factory_(std::move(factory))
    , runtime_events_(std::move(runtime_events))
    , load_coordinator_(std::move(load_coordinator))
    , placement_(std::move(placement))
    , routing_policy_(routing_policy ? std::move(routing_policy)
                                     : defaultRoutingPolicy())
{
    // Use default factory if none provided
    if (!factory_) {
        factory_ = [](const std::string& model_id) {
            return BackendFactory::createPredictiveBackendForModel(model_id);
        };
    }
    if (!load_coordinator_) {
        owns_load_coordinator_ = true;
        load_coordinator_ =
            std::make_shared<ModelLoadCoordinator>(config_.memory_headroom_mb);
        load_coordinator_->start();
    }
    if (!placement_) {
        placement_ = PlacementAdmissionGateway::createDefault();
    }
    config_.max_replicas_per_model = placement_->resolveMaxReplicas(
        config_.max_replicas_per_model, config_.auto_replicas,
        config_.max_replicas_per_htp);
    if (config_.max_replicas_per_model == 0) {
        config_.max_replicas_per_model = 1;
    }

    LOG_INFO("[PredictiveModelPool] Initialized with max_active_models="
             << config_.max_active_models
             << ", idle_timeout=" << config_.idle_timeout.count() << "ms"
             << ", memory_headroom=" << config_.memory_headroom_mb << "MB"
             << ", max_replicas_per_model=" << config_.max_replicas_per_model);

    reaper_thread_ = std::thread(&PredictiveModelPool::reaperLoop, this);
}

PredictiveModelPool::~PredictiveModelPool() {
    try {
        stop(true);
    } catch (const std::exception& e) {
        LOG_ERROR("[PredictiveModelPool] Exception in destructor: " << e.what());
    }
}

void PredictiveModelPool::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }
    shutdown_requested_ = false;
    event_pending_ = true;
    started_ = true;
    event_thread_ = std::thread(&PredictiveModelPool::eventLoop, this);
    cv_.notify_one();
    LOG_INFO("[PredictiveModelPool] Started background event loop");
}

PredictiveModelRuntime* PredictiveModelPool::reserve(
    const std::string& model_id,
    qai_forge::RuntimePriority priority) {
    if (model_id.empty()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Cannot reserve a predictive runtime without model_id");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdown_requested_) {
        throw GenAIException(
            GenAIErrorCode::HARDWARE_UNAVAILABLE,
            "PredictiveModelPool is shutting down");
    }

    evictIdleModels();

    const auto* existing_replicas = replicasForModelLocked(model_id);
    if (!existing_replicas || existing_replicas->empty()) {
        evictIfNeeded(model_id);
    }

    RuntimeRecord& record = routeOrCreateRuntimeLocked(model_id, priority);
    ++record.reservation_count;
    return record.runtime.get();
}

SubmitResult PredictiveModelPool::submit(
    PredictiveModelRuntime*& runtime,
    PredictiveJobPtr job) {
    if (!runtime || !job) {
        return SubmitResult{
            SubmitStatus::REJECTED_MODEL_NOT_FOUND,
            job ? job->job_id : std::string{},
            "Predictive submit is missing its job or reserved runtime",
        };
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_requested_) {
            return SubmitResult{
                SubmitStatus::REJECTED_SHUTTING_DOWN,
                job->job_id,
                "PredictiveModelPool is shutting down",
            };
        }

        auto it = runtimes_.find(runtime->runtimeId());
        if (it == runtimes_.end() || it->second.runtime.get() != runtime ||
            it->second.runtime->modelId() != job->model_id) {
            return SubmitResult{
                SubmitStatus::REJECTED_MODEL_NOT_FOUND,
                job->job_id,
                "Reserved predictive runtime does not match model '" +
                    job->model_id + "'",
            };
        }

        RuntimeRecord& record = it->second;

        // reserve() may have resolved a runtime whose tier does not match
        // what the caller requested (fallback/closest-match routing, or a
        // stale reservation pointing at a retiring_for_priority record).
        // Route those to the priority backlog instead of enqueuing on a
        // mismatched runtime. Mirrors WarmModelPool::submit()'s
        // tier-mismatch check.
        if (record.native_priority != job->runtime_priority) {
            std::deque<PredictiveJobPtr>& backlog =
                priority_backlogs_[job->model_id][job->runtime_priority];
            if (config_.max_queue_depth_per_model > 0 &&
                backlog.size() >= config_.max_queue_depth_per_model) {
                return SubmitResult{
                    SubmitStatus::REJECTED_QUEUE_FULL,
                    job->job_id,
                    "Priority backlog is full for model '" + job->model_id + "'",
                };
            }
            backlog.push_back(job);
            markBacklogged(job);
            event_pending_ = true;
            LOG_INFO("[PredictiveModelPool] Backlogged job: job=" << job->job_id
                     << " model=" << job->model_id
                     << " requested_tier="
                     << static_cast<int>(job->runtime_priority)
                     << " reserved_replica="
                     << record.runtime->runtimeId().replica_id
                     << " reserved_tier="
                     << static_cast<int>(record.native_priority));
            cv_.notify_one();
            return SubmitResult{
                SubmitStatus::QUEUED,
                job->job_id,
                "queued (priority backlog)",
            };
        }

        if (!runtime->enqueue(job, config_.max_queue_depth_per_model)) {
            // Runtime may have filled between reserve() and submit(). Retry
            // with the same priority tier the original replica used.
            const auto original_runtime_id = runtime->runtimeId();
            const qai_forge::RuntimePriority retry_priority = record.native_priority;
            RuntimeRecord& retry_record =
                routeOrCreateRuntimeLocked(job->model_id, retry_priority);
            PredictiveModelRuntime* retry_runtime = retry_record.runtime.get();
            if (retry_runtime != runtime &&
                retry_runtime->enqueue(job, config_.max_queue_depth_per_model)) {
                // Transfer the reservation to the runtime that accepted the job.
                auto original_it = runtimes_.find(original_runtime_id);
                if (original_it != runtimes_.end() &&
                    original_it->second.reservation_count > 0) {
                    --original_it->second.reservation_count;
                }
                ++retry_record.reservation_count;
                runtime = retry_runtime;
            } else {
                return SubmitResult{
                    SubmitStatus::REJECTED_QUEUE_FULL,
                    job->job_id,
                    "Predictive queue is full for model " + job->model_id,
                };
            }
        }
    }

    markDispatched(job);
    return SubmitResult{
        SubmitStatus::QUEUED,
        job->job_id,
        "queued",
    };
}

void PredictiveModelPool::releaseReservation(
    PredictiveModelRuntime* runtime) noexcept {
    if (!runtime) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : runtimes_) {
        RuntimeRecord& record = entry.second;
        if (record.runtime.get() != runtime || record.reservation_count == 0) {
            continue;
        }
        --record.reservation_count;
        break;
    }
}

ModelPoolSnapshot PredictiveModelPool::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);

    ModelPoolSnapshot snap;
    snap.max_active_models = config_.max_active_models;
    snap.runtime_count = runtimes_.size();
    snap.active_reserved_models = activeModelCount();

    for (const auto& [runtime_id, record] : runtimes_) {
        ModelPoolRuntimeSnapshot runtime_snap;
        runtime_snap.model_id = runtime_id.model_id;
        runtime_snap.runtime_id = runtime_id;
        const ModelRuntimeSnapshot detailed = record.runtime->snapshot();
        runtime_snap.state = detailed.state;
        runtime_snap.active_reserved =
            record.reservation_count > 0 ||
            detailed.queue.total() > 0 ||
            detailed.has_running_job ||
            (runtime_snap.state != ModelRuntimeState::NotResident &&
             runtime_snap.state != ModelRuntimeState::Stopped &&
             runtime_snap.state != ModelRuntimeState::Failed);
        runtime_snap.reservation_count = record.reservation_count;
        runtime_snap.queue = detailed.queue;
        runtime_snap.has_running_job = detailed.has_running_job;
        runtime_snap.running_job_id = detailed.running_job_id;
        runtime_snap.last_used_at = record.runtime->lastUsedAt();
        if (runtime_snap.state == ModelRuntimeState::Idle) {
            runtime_snap.idle_since = runtime_snap.last_used_at;
        }
        runtime_snap.healthy = detailed.healthy;
        runtime_snap.native_priority = record.native_priority;

        snap.runtimes.push_back(runtime_snap);
    }

    return snap;
}

void PredictiveModelPool::stop(bool force) {
    bool should_join_event_thread = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (shutdown_requested_) {
            return;
        }

        shutdown_requested_ = true;
        event_pending_ = true;
        should_join_event_thread =
            event_thread_.joinable() &&
            event_thread_.get_id() != std::this_thread::get_id();
    }

    if (owns_load_coordinator_) {
        load_coordinator_->shutdown();
    }
    cv_.notify_one();

    if (should_join_event_thread) {
        event_thread_.join();
    }

    // Collect runtime pointers (+ their RuntimeId, for error logging) while
    // holding the lock, then release it before calling stop() on each —
    // mirrors WarmModelPool::stop()'s pattern. This also lets the teardown
    // calls below run concurrently instead of serially: each
    // runtime->stop(force) can now take several seconds for generative
    // backends like LlamaCppBackend after InferenceWorkerManager::
    // cleanupWorker()'s wait-before-signal fix (which waits for the
    // worker's own graceful IPC-SHUTDOWN/Hexagon-DSP teardown before
    // escalating to signals). Running N resident models' teardown serially
    // would multiply that latency by N and risk exceeding the container
    // runtime's stop_grace_period under MAX_ACTIVE_MODELS > 1, causing a
    // SIGKILL fallback that reintroduces the exact DSP-leak failure mode
    // the graceful-wait fix was meant to solve.
    std::vector<std::pair<qai_forge::execution::RuntimeId, PredictiveModelRuntime*>>
        runtimes_to_stop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        LOG_INFO("[PredictiveModelPool] Stopping pool (force=" << force
                 << ", active_models=" << runtimes_.size() << ")");

        runtimes_to_stop.reserve(runtimes_.size());
        for (auto& [runtime_id, record] : runtimes_) {
            if (record.runtime) {
                runtimes_to_stop.emplace_back(runtime_id, record.runtime.get());
            }
        }
    }

    {
        std::vector<std::thread> stop_threads;
        stop_threads.reserve(runtimes_to_stop.size());
        for (auto& [runtime_id, runtime] : runtimes_to_stop) {
            stop_threads.emplace_back([runtime, runtime_id, force]() {
                try {
                    runtime->stop(force);
                } catch (const std::exception& e) {
                    LOG_ERROR("[PredictiveModelPool] Error stopping runtime for model '"
                              << runtime_id.model_id << "' replica="
                              << runtime_id.replica_id << ": " << e.what());
                }
            });
        }
        for (auto& t : stop_threads) {
            t.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        runtimes_.clear();
        replicas_by_model_.clear();
        started_ = false;
        LOG_INFO("[PredictiveModelPool] Pool stopped");
    }

    // Signal and join the reaper outside mutex_: the reaper briefly needs
    // mutex_ itself (to decrement pending_reclaims_) after tearing down each
    // queued victim, and nothing else can call reserve()/submit() once
    // shutdown_requested_ is set, so there is no reason to hold the pool
    // lock across the join.
    {
        std::lock_guard<std::mutex> lock(reaper_mutex_);
        reaper_shutdown_ = true;
    }
    reaper_cv_.notify_one();
    if (reaper_thread_.joinable()) {
        reaper_thread_.join();
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Private methods
// ─────────────────────────────────────────────────────────────────────────────

void PredictiveModelPool::evictIfNeeded(const std::string& model_id_to_load) {
    if (!ensureCapacityLocked(model_id_to_load)) {
        throw GenAIException(
            GenAIErrorCode::INSUFFICIENT_MEMORY,
            "Cannot load model '" + model_id_to_load +
                "': no idle predictive model is eligible for eviction");
    }
}

bool PredictiveModelPool::ensureCapacityLocked(
    const std::string& model_id_to_load) {
    const size_t active_count = activeModelCount();
    const long available_mb = availableMemoryMb();
    const long required_mb = modelMemoryMb(model_id_to_load);
    const bool at_model_limit =
        active_count >= config_.max_active_models;
    const bool memory_available =
        available_mb >= required_mb + config_.memory_headroom_mb;

    if (!at_model_limit && memory_available) {
        return true;
    }

    if (!at_model_limit &&
        (pending_reclaims_ > 0 || load_coordinator_->isMemoryTransitionActive())) {
        LOG_INFO("[PredictiveModelPool] Shared memory is changing; "
                 "deferring admission: model=" << model_id_to_load);
        return true;
    }

    if (at_model_limit) {
        LOG_INFO("[PredictiveModelPool] At max_active_models ("
                 << config_.max_active_models << ") — evicting LRU model");
    } else {
        LOG_INFO("[PredictiveModelPool] Insufficient memory (available="
                 << available_mb << "MB, required=" << required_mb
                 << "MB + headroom=" << config_.memory_headroom_mb
                 << "MB) — evicting models");
    }

    std::vector<std::pair<
        qai_forge::execution::RuntimeId,
        std::chrono::steady_clock::time_point>> candidates;
    for (const auto& [runtime_id, record] : runtimes_) {
        if (record.runtime->stateRelaxed() == ModelRuntimeState::Idle &&
            record.runtime->queueDepthRelaxed() == 0 &&
            record.reservation_count == 0) {
            candidates.emplace_back(runtime_id, record.runtime->lastUsedAt());
        }
    }

    if (candidates.empty()) {
        return false;
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) {
                  return a.second < b.second;
              });

    const qai_forge::execution::RuntimeId victim_id = candidates.front().first;
    LOG_INFO("[PredictiveModelPool] Evicting model '" << victim_id.model_id
             << "' replica=" << victim_id.replica_id
             << " to make room for '" << model_id_to_load << "'");

    auto it = runtimes_.find(victim_id);
    if (it != runtimes_.end()) {
        std::unique_ptr<PredictiveModelRuntime> victim =
            std::move(it->second.runtime);
        runtimes_.erase(it);
        auto bucket_it = replicas_by_model_.find(victim_id.model_id);
        if (bucket_it != replicas_by_model_.end()) {
            auto& bucket = bucket_it->second;
            bucket.erase(
                std::remove(bucket.begin(), bucket.end(), victim_id),
                bucket.end());
            if (bucket.empty()) {
                replicas_by_model_.erase(bucket_it);
            }
        }
        // Sync teardown avoids racing the new load; skip_notify avoids a
        // mutex_ re-lock deadlock (already held here, victim_id erased).
        try {
            victim->stop(false);
        } catch (const std::exception& e) {
            LOG_ERROR("[PredictiveModelPool] Error stopping evicted runtime: "
                      << e.what());
        }
        return ensureCapacityLocked(model_id_to_load);
    }
    return true;
}

void PredictiveModelPool::evictIdleModels() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<qai_forge::execution::RuntimeId> to_evict;

    for (auto& [runtime_id, record] : runtimes_) {
        if (record.runtime->stateRelaxed() != ModelRuntimeState::Idle ||
            record.runtime->queueDepthRelaxed() > 0) {
            continue;
        }

        if (record.reservation_count > 0) {
            continue;
        }

        const auto idle_duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - record.runtime->lastUsedAt());

        const auto idle_limit = record.scaled_out
            ? std::min(config_.idle_timeout, config_.extra_replica_idle_timeout)
            : config_.idle_timeout;
        if (idle_duration >= idle_limit) {
            LOG_INFO("[PredictiveModelPool] Model '" << runtime_id.model_id
                     << "' replica=" << runtime_id.replica_id
                     << " idle for " << idle_duration.count()
                     << "ms (threshold: " << config_.idle_timeout.count()
                     << "ms) — marking for eviction");
            to_evict.push_back(runtime_id);
        }
    }

    // Evict idle models
    for (const auto& runtime_id : to_evict) {
        auto it = runtimes_.find(runtime_id);
        if (it != runtimes_.end()) {
            std::unique_ptr<PredictiveModelRuntime> victim =
                std::move(it->second.runtime);
            runtimes_.erase(it);
            auto bucket_it = replicas_by_model_.find(runtime_id.model_id);
            if (bucket_it != replicas_by_model_.end()) {
                auto& bucket = bucket_it->second;
                bucket.erase(
                    std::remove(bucket.begin(), bucket.end(), runtime_id),
                    bucket.end());
                if (bucket.empty()) {
                    replicas_by_model_.erase(bucket_it);
                }
            }
            ++pending_reclaims_;
            enqueueForTeardown(std::move(victim));
        }
    }
}

void PredictiveModelPool::enqueueForTeardown(
    std::unique_ptr<PredictiveModelRuntime> victim) {
    if (!victim) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(reaper_mutex_);
        reaper_queue_.push_back(std::move(victim));
    }
    reaper_cv_.notify_one();
}

void PredictiveModelPool::reaperLoop() {
    while (true) {
        std::unique_ptr<PredictiveModelRuntime> victim;
        {
            std::unique_lock<std::mutex> lock(reaper_mutex_);
            reaper_cv_.wait(lock, [this] {
                return reaper_shutdown_ || !reaper_queue_.empty();
            });
            if (reaper_queue_.empty()) {
                // Shutdown requested and nothing left to drain.
                return;
            }
            victim = std::move(reaper_queue_.front());
            reaper_queue_.pop_front();
        }

        try {
            victim->stop(false);
        } catch (const std::exception& e) {
            LOG_ERROR("[PredictiveModelPool] Error stopping evicted runtime: "
                      << e.what());
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_reclaims_ > 0) {
            --pending_reclaims_;
        }
    }
}

void PredictiveModelPool::publishLoadLocked() {
    constexpr auto kPublishInterval = std::chrono::milliseconds(50);
    const auto now = std::chrono::steady_clock::now();
    if (now - last_load_publish_ < kPublishInterval) {
        return;
    }
    last_load_publish_ = now;

    std::vector<HtpLoadTracker::ReplicaLoad> loads;
    loads.reserve(runtimes_.size());
    for (const auto& [runtime_id, record] : runtimes_) {
        const size_t running = record.runtime->hasRunningJobRelaxed() ? 1 : 0;
        loads.push_back({runtime_id,
                         static_cast<uint32_t>(
                             record.runtime->queueDepthRelaxed() + running)});
    }
    placement_->loadTracker().publish("predictive", std::move(loads));
}

bool PredictiveModelPool::hasCapacityWithoutEvictionLocked(
    const std::string& model_id) const {
    if (pending_reclaims_ > 0 || load_coordinator_->isMemoryTransitionActive()) {
        return false;
    }
    // The model is already active, so only memory limits another replica
    // (MAX_ACTIVE_MODELS counts distinct models, not replicas).
    return availableMemoryMb() >=
           modelMemoryMb(model_id) + config_.memory_headroom_mb;
}

void PredictiveModelPool::reapFailedScaledOutLocked() {
    std::vector<qai_forge::execution::RuntimeId> failed;
    for (const auto& [runtime_id, record] : runtimes_) {
        if (record.pool_created &&
            record.reservation_count == 0 &&
            record.runtime->stateRelaxed() == ModelRuntimeState::Failed) {
            failed.push_back(runtime_id);
        }
    }
    for (const auto& runtime_id : failed) {
        auto it = runtimes_.find(runtime_id);
        std::unique_ptr<PredictiveModelRuntime> victim =
            std::move(it->second.runtime);
        runtimes_.erase(it);
        auto bucket_it = replicas_by_model_.find(runtime_id.model_id);
        if (bucket_it != replicas_by_model_.end()) {
            auto& bucket = bucket_it->second;
            bucket.erase(std::remove(bucket.begin(), bucket.end(), runtime_id),
                         bucket.end());
            if (bucket.empty()) {
                replicas_by_model_.erase(bucket_it);
            }
        }
        LOG_WARN("[PredictiveModelPool] Dropping pool-created replica that failed "
                 "to load: model=" << runtime_id.model_id
                 << " replica=" << runtime_id.replica_id);
        ++pending_reclaims_;
        enqueueForTeardown(std::move(victim));
    }
}

void PredictiveModelPool::maybeScaleOutLocked(
    const std::string& model_id,
    qai_forge::RuntimePriority priority,
    const std::vector<RuntimeCandidate>& candidates,
    const qai_forge::execution::RuntimeId& chosen) {
    if (!config_.proactive_scale_out || config_.max_replicas_per_model < 2) {
        return;
    }
    const auto replicas_it = replicas_by_model_.find(model_id);
    if (replicas_it == replicas_by_model_.end()) {
        return;
    }

    ScaleOutInput input;
    for (const RuntimeCandidate& candidate : candidates) {
        if (candidate.runtime_id == chosen) {
            input.best = &candidate;
            break;
        }
    }
    input.replicas = replicas_it->second.size();
    input.max_replicas = config_.max_replicas_per_model;
    for (const auto& runtime_id : replicas_it->second) {
        const auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end() || !it->second.pool_created) {
            continue;
        }
        const ModelRuntimeState state = it->second.runtime->stateRelaxed();
        if (state != ModelRuntimeState::Idle &&
            state != ModelRuntimeState::Running &&
            state != ModelRuntimeState::Failed) {
            input.replica_warming = true;
        }
    }
    input.now = std::chrono::steady_clock::now();
    const auto last_it = last_scale_out_.find(model_id);
    if (last_it != last_scale_out_.end()) {
        input.last_scale_out = last_it->second;
    }
    input.cooldown = config_.scale_out_cooldown;
    input.target_available = [&] {
        return placement_->hasRoomTarget(model_id, config_.max_replicas_per_htp);
    };
    input.capacity_available = [&] { return hasCapacityWithoutEvictionLocked(model_id); };
    if (!shouldScaleOut(input)) {
        return;
    }

    const uint64_t next_replica_id = replicas_it->second.back().replica_id + 1;
    RuntimeRecord& record = createRuntimeLocked(
        qai_forge::execution::RuntimeId{model_id, next_replica_id}, priority, false);
    record.scaled_out = true;
    record.pool_created = true;
    record.runtime->prewarm();
    last_scale_out_[model_id] = input.now;
    LOG_INFO("[PredictiveModelPool] Scale-out: model=" << model_id
             << " replica=" << next_replica_id << " (replica "
             << chosen.replica_id << " has no free slot)");
}

PredictiveModelPool::RuntimeRecord&
PredictiveModelPool::routeOrCreateRuntimeLocked(
    const std::string& model_id,
    qai_forge::RuntimePriority priority) {
    publishLoadLocked();
    reapFailedScaledOutLocked();
    auto replicas_it = replicas_by_model_.find(model_id);
    if (replicas_it == replicas_by_model_.end() ||
        replicas_it->second.empty()) {
        return createRuntimeLocked(
            qai_forge::execution::RuntimeId{model_id, 0}, priority, false);
    }

    std::vector<RuntimeCandidate> candidates;
    candidates.reserve(replicas_it->second.size());
    for (const auto& runtime_id : replicas_it->second) {
        auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end()) {
            continue;
        }
        const RuntimeRecord& record = it->second;
        if (record.retiring_for_priority) {
            continue;
        }
        const size_t queue_depth = record.runtime->queueDepthRelaxed();

        if (config_.max_queue_depth_per_model > 0 &&
            queue_depth >= config_.max_queue_depth_per_model) {
            continue;
        }
        // Queued jobs approximate samples; good enough for ranking.
        const size_t batch_capacity = record.runtime->batchCapacityRelaxed();
        candidates.push_back(RuntimeCandidate{
            runtime_id,
            toRoutingState(record.runtime->stateRelaxed()),
            queue_depth,
            record.runtime->hasRunningJobRelaxed(),
            record.runtime->healthyRelaxed(),
            record.native_priority,
            batch_capacity,
            batch_capacity > queue_depth ? batch_capacity - queue_depth : 0,
        });
    }

    // 1. Exact priority match among accepting candidates.
    PriorityAwareRoutingPolicy exact_policy(priority);
    const auto exact_chosen = exact_policy.choose(candidates);
    if (exact_chosen) {
        maybeScaleOutLocked(model_id, priority, candidates, *exact_chosen);
        auto it = runtimes_.find(*exact_chosen);
        if (it != runtimes_.end()) {
            return it->second;
        }
    }

    // Backlog-reclaim: if this exact tier already has a non-empty backlog,
    // prefer creating/claiming a dedicated replica for it now rather than
    // falling through to victim-selection or closest-match. Mirrors
    // WarmModelPool's §4.4 backlog-reclaim check.
    auto backlog_model_it = priority_backlogs_.find(model_id);
    const bool has_own_backlog =
        backlog_model_it != priority_backlogs_.end() &&
        backlog_model_it->second.count(priority) > 0 &&
        !backlog_model_it->second.at(priority).empty();

    // 2. No exact match — grow a priority-driven replica if both the
    // overall replica cap, the priority-driven sub-budget, and memory/
    // model-count capacity allow it.
    size_t priority_driven_count = 0;
    for (const auto& runtime_id : replicas_it->second) {
        auto it = runtimes_.find(runtime_id);
        if (it != runtimes_.end() && it->second.priority_driven) {
            ++priority_driven_count;
        }
    }
    if (replicas_it->second.size() < config_.max_replicas_per_model &&
        (has_own_backlog ||
         priority_driven_count < config_.max_priority_driven_replicas_per_model) &&
        ensureCapacityLocked(model_id)) {
        replicas_it = replicas_by_model_.find(model_id);
        const uint64_t next_replica_id =
            (replicas_it == replicas_by_model_.end() ||
             replicas_it->second.empty())
                ? 0
                : replicas_it->second.back().replica_id + 1;
        return createRuntimeLocked(
            qai_forge::execution::RuntimeId{model_id, next_replica_id},
            priority, true);
    }

    // A higher tier can promote by retiring one lower-priority replica of
    // this model. The running job finishes naturally; the victim's queued
    // work is flushed once into the priority backlog rather than handed
    // off pairwise. Gated behind an explicit opt-in
    // (max_priority_driven_replicas_per_model > 0) so deployments that
    // never touch priority-driven replicas see no victim/eviction
    // behavior at all, even at the single-replica default cap. Mirrors
    // WarmModelPool::routeOrCreateRuntimeLocked()'s victim-selection gate.
    if (config_.max_priority_driven_replicas_per_model > 0 &&
        (priority_driven_count >=
             config_.max_priority_driven_replicas_per_model ||
         replicas_it->second.size() >= config_.max_replicas_per_model)) {
        RuntimeRecord* victim = nullptr;
        for (const auto& runtime_id : replicas_it->second) {
            auto it = runtimes_.find(runtime_id);
            if (it == runtimes_.end()) {
                continue;
            }
            RuntimeRecord& record = it->second;
            if (static_cast<int>(record.native_priority) >=
                    static_cast<int>(priority) ||
                record.retiring_for_priority ||
                record.reservation_count != 0 ||
                record.runtime->stateRelaxed() == ModelRuntimeState::Loading ||
                record.runtime->stateRelaxed() == ModelRuntimeState::Evicting ||
                record.runtime->stateRelaxed() == ModelRuntimeState::Failed ||
                record.runtime->stateRelaxed() == ModelRuntimeState::Stopped) {
                continue;
            }
            if (!victim ||
                static_cast<int>(record.native_priority) <
                    static_cast<int>(victim->native_priority) ||
                (record.native_priority == victim->native_priority &&
                 record.runtime->lastUsedAt() < victim->runtime->lastUsedAt())) {
                victim = &record;
            }
        }

        // Check capacity before mutating the victim, so a failed call
        // doesn't strand it in retiring_for_priority forever.
        if (victim) {
            const qai_forge::execution::RuntimeId victim_runtime_id =
                victim->runtime->runtimeId();
            if (ensureCapacityLocked(model_id)) {
                // May have evicted the victim itself; re-resolve by id.
                auto victim_it = runtimes_.find(victim_runtime_id);
                if (victim_it != runtimes_.end()) {
                    RuntimeRecord& victim_record = victim_it->second;
                    const qai_forge::RuntimePriority victim_tier =
                        victim_record.native_priority;
                    std::vector<PredictiveJobPtr> drained =
                        victim_record.runtime->drainQueuedJobs();
                    if (!drained.empty()) {
                        std::deque<PredictiveJobPtr>& backlog =
                            priority_backlogs_[model_id][victim_tier];
                        for (PredictiveJobPtr& job : drained) {
                            if (!job) {
                                continue;
                            }
                            backlog.push_back(job);
                            markBacklogged(job);
                        }
                        LOG_INFO("[PredictiveModelPool] Flushed victim queue to backlog: model="
                                 << model_id
                                 << " victim_replica=" << victim_runtime_id.replica_id
                                 << " victim_tier=" << static_cast<int>(victim_tier)
                                 << " jobs=" << drained.size());
                    }
                    victim_record.retiring_for_priority = true;
                }

                replicas_it = replicas_by_model_.find(model_id);
                const uint64_t next_replica_id =
                    (replicas_it == replicas_by_model_.end() ||
                     replicas_it->second.empty())
                        ? 0
                        : replicas_it->second.back().replica_id + 1;
                RuntimeRecord& target = createRuntimeLocked(
                    qai_forge::execution::RuntimeId{model_id, next_replica_id},
                    priority, true);
                event_pending_ = true;
                cv_.notify_one();
                return target;
            }
        }
    }

    // 3. Priority-driven budget exhausted — closest-priority-match
    // fallback among existing accepting candidates.
    ClosestPriorityRoutingPolicy closest_policy(priority);
    const auto closest_chosen = closest_policy.choose(candidates);
    if (closest_chosen) {
        auto it = runtimes_.find(*closest_chosen);
        if (it != runtimes_.end()) {
            return it->second;
        }
    }

    // 4. No candidate can accept at all — fall back to today's
    // load-driven replica growth (orthogonal to the priority budget).
    if (replicas_it->second.size() < config_.max_replicas_per_model &&
        ensureCapacityLocked(model_id)) {
        replicas_it = replicas_by_model_.find(model_id);
        const uint64_t next_replica_id =
            (replicas_it == replicas_by_model_.end() ||
             replicas_it->second.empty())
                ? 0
                : replicas_it->second.back().replica_id + 1;
        return createRuntimeLocked(
            qai_forge::execution::RuntimeId{model_id, next_replica_id},
            priority, false);
    }

    RuntimeRecord* fallback = firstReplicaRecordLocked(model_id);
    if (fallback) {
        return *fallback;
    }

    return createRuntimeLocked(
        qai_forge::execution::RuntimeId{model_id, 0}, priority, false);
}

PredictiveModelPool::RuntimeRecord& PredictiveModelPool::createRuntimeLocked(
    const qai_forge::execution::RuntimeId& runtime_id,
    qai_forge::RuntimePriority priority,
    bool priority_driven) {

    LOG_INFO("[PredictiveModelPool] Creating runtime for model '"
             << runtime_id.model_id << "' replica=" << runtime_id.replica_id);

    // Create backend instance
    std::unique_ptr<PredictiveBackendAdapter> backend;
    try {
        backend = factory_(runtime_id.model_id);
    } catch (const std::exception& e) {
        LOG_ERROR("[PredictiveModelPool] Failed to create backend for model '"
                  << runtime_id.model_id << "': " << e.what());
        throw;
    }

    // ModelRuntimeEvents::on_state_changed is defined in terms of model_id
    // alone. Capture this replica's full RuntimeId by value so the
    // callback can report state changes against the correct replica.
    // Mirrors WarmModelPool::getOrCreateRuntimeLocked()'s wrapping — needed
    // so handleRuntimeStateChanged() can drive same-tier backlog drain on
    // Idle transitions (§4.4 analog) and retirement watch.
    ModelRuntimeEvents events = runtime_events_;
    const qai_forge::execution::RuntimeId captured_runtime_id = runtime_id;
    events.on_state_changed =
        [this, captured_runtime_id](const std::string& /*model_id*/,
                                    ModelRuntimeState state) {
            handleRuntimeStateChanged(captured_runtime_id, state);
        };

    // The pool queries runtime state directly instead of mirroring it through
    // callbacks, which avoids callback re-entry while the pool mutex is held.
    auto runtime = std::make_unique<PredictiveModelRuntime>(
        runtime_id.model_id,
        std::move(backend),
        BackendFactory::createPredictiveOrchestrator(),
        load_coordinator_,
        modelMemoryMb(runtime_id.model_id),
        placement_,
        std::move(events),
        runtime_id.replica_id,
        priority);

    runtime->start();

    // Insert into map
    RuntimeRecord record;
    record.runtime = std::move(runtime);
    record.native_priority = priority;
    record.priority_driven = priority_driven;

    auto [it, inserted] = runtimes_.emplace(runtime_id, std::move(record));
    if (!inserted) {
        throw GenAIException(
            GenAIErrorCode::INTERNAL_ERROR,
            "Runtime for model '" + runtime_id.model_id +
                "' replica " + std::to_string(runtime_id.replica_id) +
                "' already exists");
    }

    auto& bucket = replicas_by_model_[runtime_id.model_id];
    bucket.push_back(runtime_id);
    std::sort(bucket.begin(), bucket.end(),
              [](const qai_forge::execution::RuntimeId& lhs,
                 const qai_forge::execution::RuntimeId& rhs) {
                  return lhs.replica_id < rhs.replica_id;
              });

    LOG_DEBUG("[PredictiveModelPool] Runtime created for model '"
              << runtime_id.model_id << "' replica=" << runtime_id.replica_id);
    return it->second;
}

PredictiveModelPool::RuntimeRecord*
PredictiveModelPool::firstReplicaRecordLocked(const std::string& model_id) {
    const auto* replicas = replicasForModelLocked(model_id);
    if (!replicas || replicas->empty()) {
        return nullptr;
    }
    auto it = runtimes_.find(replicas->front());
    return it != runtimes_.end() ? &it->second : nullptr;
}

const std::vector<qai_forge::execution::RuntimeId>*
PredictiveModelPool::replicasForModelLocked(const std::string& model_id) const {
    auto it = replicas_by_model_.find(model_id);
    return it != replicas_by_model_.end() ? &it->second : nullptr;
}

size_t PredictiveModelPool::activeModelCount() const {
    size_t count = 0;
    for (const auto& [runtime_id, record] : runtimes_) {
        const ModelRuntimeState state = record.runtime->stateRelaxed();
        if (record.reservation_count > 0 ||
            record.runtime->queueDepthRelaxed() > 0 ||
            record.runtime->hasRunningJobRelaxed() ||
            (state != ModelRuntimeState::NotResident &&
             state != ModelRuntimeState::Stopped &&
             state != ModelRuntimeState::Failed)) {
            ++count;
        }
    }
    return count;
}

long PredictiveModelPool::availableMemoryMb() const {
    return load_coordinator_->availableMemoryMb();
}

long PredictiveModelPool::modelMemoryMb(const std::string& model_id) const {
    const auto config =
        ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!config) {
        LOG_WARN("[PredictiveModelPool] Model '" << model_id
                 << "' not found in config — assuming 512MB");
        return 512;
    }

    // Use memory_requirement_mb if available, otherwise estimate
    if (config->memory_requirement_mb > 0) {
        return config->memory_requirement_mb;
    }

    // Default estimate for predictive models
    return 512;
}

// ─────────────────────────────────────────────────────────────────────────────
// Priority backlog / promotion — background event loop
// ─────────────────────────────────────────────────────────────────────────────

void PredictiveModelPool::eventLoop() {
    std::unique_lock<std::mutex> lock(mutex_);

    while (!shutdown_requested_) {
        const auto now = std::chrono::steady_clock::now();

        const bool retired_any = retireDrainedVictimsLocked();
        if (retired_any) {
            event_pending_ = true;
            continue;
        }

        promoteBacklogsLocked(now);

        const auto next_deadline = nextPromotionDeadlineLocked(now);
        if (next_deadline == std::chrono::steady_clock::time_point::max()) {
            cv_.wait(lock, [this]() {
                return shutdown_requested_ || event_pending_;
            });
        } else {
            cv_.wait_until(lock, next_deadline, [this]() {
                return shutdown_requested_ || event_pending_;
            });
        }
        event_pending_ = false;
    }
}

bool PredictiveModelPool::retireDrainedVictimsLocked() {
    std::vector<qai_forge::execution::RuntimeId> to_retire;
    for (auto& entry : runtimes_) {
        RuntimeRecord& record = entry.second;
        if (!record.retiring_for_priority) {
            continue;
        }
        if (record.runtime->queueDepthRelaxed() == 0 &&
            !record.runtime->hasRunningJobRelaxed() &&
            record.reservation_count == 0) {
            to_retire.push_back(entry.first);
        }
    }

    for (const auto& runtime_id : to_retire) {
        auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end()) {
            continue;
        }
        LOG_INFO("[PredictiveModelPool] Retiring drained victim replica: model="
                 << runtime_id.model_id << " replica=" << runtime_id.replica_id);
        // Hand off to the reaper thread rather than calling stop()
        // synchronously here: stop() drives a state-change notification
        // (handleRuntimeStateChanged) that re-locks mutex_ on this same
        // thread, which would deadlock since eventLoop() calls this
        // function while already holding mutex_. Mirrors
        // evictIfNeeded()/evictIdleModels()'s existing erase-then-
        // enqueueForTeardown pattern.
        std::unique_ptr<PredictiveModelRuntime> victim =
            std::move(it->second.runtime);
        runtimes_.erase(it);
        auto bucket_it = replicas_by_model_.find(runtime_id.model_id);
        if (bucket_it != replicas_by_model_.end()) {
            auto& bucket = bucket_it->second;
            bucket.erase(
                std::remove(bucket.begin(), bucket.end(), runtime_id),
                bucket.end());
            if (bucket.empty()) {
                replicas_by_model_.erase(bucket_it);
            }
        }
        ++pending_reclaims_;
        enqueueForTeardown(std::move(victim));
    }

    return !to_retire.empty();
}

PredictiveModelPool::RuntimeRecord*
PredictiveModelPool::nearestResidentAboveLocked(
    const std::string& model_id,
    qai_forge::RuntimePriority tier) {
    const auto* replicas = replicasForModelLocked(model_id);
    if (!replicas) {
        return nullptr;
    }

    RuntimeRecord* best = nullptr;
    for (const auto& runtime_id : *replicas) {
        auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end()) {
            continue;
        }
        RuntimeRecord& record = it->second;
        if (record.retiring_for_priority ||
            static_cast<int>(record.native_priority) <=
                static_cast<int>(tier)) {
            continue;
        }
        const ModelRuntimeState state = record.runtime->stateRelaxed();
        if (state != ModelRuntimeState::Idle &&
            state != ModelRuntimeState::Running) {
            continue;
        }
        if (!best ||
            static_cast<int>(record.native_priority) <
                static_cast<int>(best->native_priority)) {
            best = &record;
        }
    }
    return best;
}

void PredictiveModelPool::promoteBacklogsLocked(
    std::chrono::steady_clock::time_point now) {
    for (auto& model_entry : priority_backlogs_) {
        const std::string& model_id = model_entry.first;
        auto& tiers = model_entry.second;

        // Tiers are ordered high->low (std::greater<>) so they're visited
        // highest-backlogged-tier-first for this model_id. Never stop after
        // the first successful promotion — each tier may have a different
        // destination replica with independent open capacity.
        for (auto& tier_entry : tiers) {
            const qai_forge::RuntimePriority source_tier = tier_entry.first;
            std::deque<PredictiveJobPtr>& backlog = tier_entry.second;
            if (backlog.empty()) {
                continue;
            }

            RuntimeRecord* destination =
                nearestResidentAboveLocked(model_id, source_tier);
            if (!destination) {
                // No resident tier above this backlog exists yet. Stop
                // scanning this model_id's remaining (lower) tiers this
                // pass — same rationale as WarmModelPool's analog.
                break;
            }

            const PredictiveAdmissionSnapshot admission =
                destination->runtime->admissionSnapshot();
            const size_t room = admission.batch_capacity > admission.queued_samples
                ? admission.batch_capacity - admission.queued_samples
                : 0;

            auto last_it = last_promotion_time_.find(model_id);
            const bool interval_elapsed =
                last_it == last_promotion_time_.end() ||
                now - last_it->second >=
                    config_.priority_backlog_promotion_interval;

            size_t promoted = 0;
            if (room > 0) {
                // Greedily promote from the front of this tier's backlog
                // (preserving FIFO) while each next job's own sample count
                // still fits in the remaining room. Stop at the first job
                // that doesn't fit — never skip ahead and reorder.
                size_t remaining_room = room;
                while (!backlog.empty()) {
                    const PredictiveJobPtr& front = backlog.front();
                    const size_t job_samples =
                        PredictiveModelRuntime::requestBatchSize(
                            front->prepared);
                    const size_t effective_samples =
                        job_samples > 0 ? job_samples : 1;
                    if (effective_samples > remaining_room) {
                        break;
                    }
                    PredictiveJobPtr job = backlog.front();
                    backlog.pop_front();
                    destination->runtime->enqueue(
                        job, config_.max_queue_depth_per_model);
                    markDispatched(job);
                    remaining_room -= effective_samples;
                    ++promoted;
                    LOG_INFO("[PredictiveModelPool] Promoted backlogged job: job="
                             << job->job_id
                             << " model=" << model_id
                             << " source_tier=" << static_cast<int>(source_tier)
                             << " destination_replica="
                             << destination->runtime->runtimeId().replica_id
                             << " destination_tier="
                             << static_cast<int>(destination->native_priority)
                             << " samples=" << job_samples);
                }
            } else if (interval_elapsed && !backlog.empty()) {
                // Fairness floor: destination is fully batched right now,
                // but don't let the backlog starve indefinitely — trickle
                // exactly one job on the timer.
                PredictiveJobPtr job = backlog.front();
                backlog.pop_front();
                destination->runtime->enqueue(
                    job, config_.max_queue_depth_per_model);
                markDispatched(job);
                ++promoted;
                LOG_INFO("[PredictiveModelPool] Promoted backlogged job (fairness floor): job="
                         << job->job_id
                         << " model=" << model_id
                         << " source_tier=" << static_cast<int>(source_tier)
                         << " destination_replica="
                         << destination->runtime->runtimeId().replica_id
                         << " destination_tier="
                         << static_cast<int>(destination->native_priority));
            }

            if (promoted > 0) {
                last_promotion_time_[model_id] = now;
                event_pending_ = true;
            }
        }
    }
}

std::chrono::steady_clock::time_point
PredictiveModelPool::nextPromotionDeadlineLocked(
    std::chrono::steady_clock::time_point now) const {
    auto next_deadline = std::chrono::steady_clock::time_point::max();

    for (const auto& model_entry : priority_backlogs_) {
        bool has_backlog = false;
        for (const auto& tier_entry : model_entry.second) {
            if (!tier_entry.second.empty()) {
                has_backlog = true;
                break;
            }
        }
        if (!has_backlog) {
            continue;
        }
        auto last_it = last_promotion_time_.find(model_entry.first);
        const auto base = last_it != last_promotion_time_.end()
            ? last_it->second
            : now;
        next_deadline = std::min(
            next_deadline, base + config_.priority_backlog_promotion_interval);
    }

    return next_deadline;
}

void PredictiveModelPool::handleRuntimeStateChanged(
    const qai_forge::execution::RuntimeId& runtime_id,
    ModelRuntimeState state) {
    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end()) {
            return;
        }

        RuntimeRecord& record = it->second;

        // First time this replica becomes resident (reaches Idle): if its
        // own tier already has a backlog (built up while this replica was
        // still loading — e.g. the backlog-reclaim path in
        // routeOrCreateRuntimeLocked()), drain it in one shot. Same-tier
        // backlog -> newly-resident same-tier replica is not a cross-tier
        // promotion, just the queue these jobs always belonged in becoming
        // available. Mirrors WarmModelPool's §4.4 analog.
        if (state == ModelRuntimeState::Idle) {
            auto model_it = priority_backlogs_.find(runtime_id.model_id);
            if (model_it != priority_backlogs_.end()) {
                auto tier_it = model_it->second.find(record.native_priority);
                if (tier_it != model_it->second.end() &&
                    !tier_it->second.empty()) {
                    std::deque<PredictiveJobPtr>& backlog = tier_it->second;
                    size_t drained = 0;
                    while (!backlog.empty()) {
                        PredictiveJobPtr job = backlog.front();
                        backlog.pop_front();
                        if (!record.runtime->enqueue(
                                job, config_.max_queue_depth_per_model)) {
                            // Queue full — push back and stop; remainder
                            // stays backlogged for a later promotion pass.
                            backlog.push_front(job);
                            break;
                        }
                        markDispatched(job);
                        ++drained;
                    }
                    if (drained > 0) {
                        LOG_INFO("[PredictiveModelPool] Drained same-tier backlog into newly-resident replica: model="
                                 << runtime_id.model_id
                                 << " replica=" << runtime_id.replica_id
                                 << " tier=" << static_cast<int>(record.native_priority)
                                 << " jobs=" << drained);
                    }
                }
            }
        }

        // Any state change (including a retiring_for_priority replica
        // finally draining its queue/running job) warrants waking the
        // event loop so retireDrainedVictimsLocked()/promoteBacklogsLocked()
        // can react promptly instead of waiting for the next periodic tick.
        event_pending_ = true;
        should_notify = true;
    }

    if (should_notify) {
        cv_.notify_one();
    }
}

} // namespace scheduler
