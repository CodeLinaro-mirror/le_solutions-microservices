// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/EmbeddingModelPool.h"
#include "qai_forge/backend/BackendFactory.h"
#include "qai_forge/backend/EmbeddingBackendAdapter.h"
#include "qai_forge/scheduler/HtpLoadTracker.h"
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

} // namespace

EmbeddingModelPool::EmbeddingModelPool(
    WarmModelPoolConfig config,
    EmbeddingBackendFactory factory,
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
            return BackendFactory::createEmbeddingBackendForModel(model_id);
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

    LOG_INFO("[EmbeddingModelPool] Initialized with max_active_models="
             << config_.max_active_models
             << ", idle_timeout=" << config_.idle_timeout.count() << "ms"
             << ", memory_headroom=" << config_.memory_headroom_mb << "MB"
             << ", max_replicas_per_model=" << config_.max_replicas_per_model);
}

EmbeddingModelPool::~EmbeddingModelPool() {
    try {
        stop(true);
    } catch (const std::exception& e) {
        LOG_ERROR("[EmbeddingModelPool] Exception in destructor: " << e.what());
    }
}

EmbeddingModelRuntime* EmbeddingModelPool::reserve(
    const std::string& model_id,
    qai_forge::RuntimePriority priority) {
    if (model_id.empty()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_REQUEST,
            "Cannot reserve a embedding runtime without model_id");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdown_requested_) {
        throw GenAIException(
            GenAIErrorCode::HARDWARE_UNAVAILABLE,
            "EmbeddingModelPool is shutting down");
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

SubmitResult EmbeddingModelPool::submit(
    EmbeddingModelRuntime*& runtime,
    EmbeddingJobPtr job) {
    if (!runtime || !job) {
        return SubmitResult{
            SubmitStatus::REJECTED_MODEL_NOT_FOUND,
            job ? job->job_id : std::string{},
            "Embedding submit is missing its job or reserved runtime",
        };
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_requested_) {
            return SubmitResult{
                SubmitStatus::REJECTED_SHUTTING_DOWN,
                job->job_id,
                "EmbeddingModelPool is shutting down",
            };
        }

        auto it = runtimes_.find(runtime->runtimeId());
        if (it == runtimes_.end() || it->second.runtime.get() != runtime ||
            it->second.runtime->modelId() != job->model_id) {
            return SubmitResult{
                SubmitStatus::REJECTED_MODEL_NOT_FOUND,
                job->job_id,
                "Reserved embedding runtime does not match model '" +
                    job->model_id + "'",
            };
        }
        // Marked before the job becomes visible to the executor so the
        // trail stays in order (the runtime thread adds run_started next).
        job->trace.mark("dispatched");
        if (!runtime->enqueue(job, config_.max_queue_depth_per_model)) {
            // The runtime may have filled between reserve() and submit().
            // Re-route once under the pool lock so concurrent submissions can
            // use a newly-created replica when the cap permits it.
            const auto original_runtime_id = runtime->runtimeId();
            RuntimeRecord& retry_record =
                routeOrCreateRuntimeLocked(job->model_id,
                                           job->runtime_priority);
            EmbeddingModelRuntime* retry_runtime = retry_record.runtime.get();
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
                    "Embedding queue is full for model " + job->model_id,
                };
            }
        }
    }

    return SubmitResult{
        SubmitStatus::QUEUED,
        job->job_id,
        "queued",
    };
}

void EmbeddingModelPool::releaseReservation(
    EmbeddingModelRuntime* runtime) noexcept {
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

ModelPoolSnapshot EmbeddingModelPool::snapshot() const {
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

        snap.runtimes.push_back(runtime_snap);
    }

    return snap;
}

void EmbeddingModelPool::stop(bool force) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (shutdown_requested_) {
        return;
    }

    shutdown_requested_ = true;
    if (owns_load_coordinator_) {
        load_coordinator_->shutdown();
    }
    LOG_INFO("[EmbeddingModelPool] Stopping pool (force=" << force
             << ", active_models=" << runtimes_.size() << ")");

    // Stop all runtimes
    for (auto& [runtime_id, record] : runtimes_) {
        try {
            if (record.runtime) {
                record.runtime->stop(force);
            }
        } catch (const std::exception& e) {
            LOG_ERROR("[EmbeddingModelPool] Error stopping runtime for model '"
                      << runtime_id.model_id << "' replica="
                      << runtime_id.replica_id << ": " << e.what());
        }
    }

    runtimes_.clear();
    replicas_by_model_.clear();
    LOG_INFO("[EmbeddingModelPool] Pool stopped");
}

// ─────────────────────────────────────────────────────────────────────────────
// Private methods
// ─────────────────────────────────────────────────────────────────────────────

void EmbeddingModelPool::evictIfNeeded(const std::string& model_id_to_load) {
    if (!ensureCapacityLocked(model_id_to_load)) {
        throw GenAIException(
            GenAIErrorCode::INSUFFICIENT_MEMORY,
            "Cannot load model '" + model_id_to_load +
                "': no idle embedding model is eligible for eviction");
    }
}

bool EmbeddingModelPool::ensureCapacityLocked(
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
        load_coordinator_->isMemoryTransitionActive()) {
        LOG_INFO("[EmbeddingModelPool] Shared memory is changing; "
                 "deferring admission: model=" << model_id_to_load);
        return true;
    }

    if (at_model_limit) {
        LOG_INFO("[EmbeddingModelPool] At max_active_models ("
                 << config_.max_active_models << ") — evicting LRU model");
    } else {
        LOG_INFO("[EmbeddingModelPool] Insufficient memory (available="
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
    LOG_INFO("[EmbeddingModelPool] Evicting model '" << victim_id.model_id
             << "' replica=" << victim_id.replica_id
             << " to make room for '" << model_id_to_load << "'");

    auto it = runtimes_.find(victim_id);
    if (it != runtimes_.end()) {
        try {
            it->second.runtime->stop(false);
        } catch (const std::exception& e) {
            LOG_ERROR("[EmbeddingModelPool] Error stopping runtime during eviction: "
                      << e.what());
        }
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
        return ensureCapacityLocked(model_id_to_load);
    }
    return true;
}

void EmbeddingModelPool::evictIdleModels() {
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
            LOG_INFO("[EmbeddingModelPool] Model '" << runtime_id.model_id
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
            try {
                it->second.runtime->stop(false);
            } catch (const std::exception& e) {
                LOG_ERROR("[EmbeddingModelPool] Error stopping idle runtime: "
                          << e.what());
            }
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
        }
    }
}

EmbeddingModelPool::RuntimeRecord&
EmbeddingModelPool::routeOrCreateRuntimeLocked(
    const std::string& model_id,
    qai_forge::RuntimePriority priority) {
    publishLoadLocked();
    reapFailedScaledOutLocked();
    auto replicas_it = replicas_by_model_.find(model_id);
    if (replicas_it == replicas_by_model_.end() ||
        replicas_it->second.empty()) {
        return createRuntimeLocked(
            qai_forge::execution::RuntimeId{model_id, 0});
    }

    std::vector<RuntimeCandidate> candidates;
    candidates.reserve(replicas_it->second.size());
    for (const auto& runtime_id : replicas_it->second) {
        auto it = runtimes_.find(runtime_id);
        if (it == runtimes_.end()) {
            continue;
        }
        const RuntimeRecord& record = it->second;
        const size_t queue_depth = record.runtime->queueDepthRelaxed();

        if (config_.max_queue_depth_per_model > 0 &&
            queue_depth >= config_.max_queue_depth_per_model) {
            continue;
        }
        // Embedding runtimes load lazily on their first job, so a replica
        // that was just created (NotResident) or is mid-load (Loading) is
        // neither Idle nor healthy yet. The routing policy only accepts
        // Idle/Running+healthy replicas, which would make a burst of
        // concurrent first requests grow a new replica (and a separate model
        // load) per request up to max_replicas_per_model. A warming replica
        // is a valid queue target -- its executor loads the model and then
        // drains the queue -- so present it to the policy as ready.
        // Failed/Stopped/Evicting replicas still go through the normal
        // mapping and are skipped.
        const ModelRuntimeState runtime_state = record.runtime->stateRelaxed();
        const bool warming = runtime_state == ModelRuntimeState::NotResident ||
                             runtime_state == ModelRuntimeState::Loading;
        // A replica added by scale-out only serves traffic once it has
        // loaded; routing to it while it warms up would just queue work
        // behind the load the busy replica is meant to relieve.
        if (record.scaled_out && warming) {
            continue;
        }
        // Rank by the work this request would actually wait behind: jobs
        // queued at its own priority or higher. A lower-priority backlog on
        // a replica does not delay it, so it must not steer a high-priority
        // request away. The full-queue check above stays on total depth.
        const size_t jobs_ahead = record.runtime->queueDepthAtOrAbove(priority);
        // An embedding replica runs one batch at a time, so it has a single
        // slot that is taken whenever it is running or has work queued. This
        // lets the routing policy prefer a free replica and lets scale-out
        // tell when the routed replica is saturated.
        const bool has_running = record.runtime->hasRunningJobRelaxed();
        const size_t slots_free = (has_running || queue_depth > 0) ? 0 : 1;
        candidates.push_back(RuntimeCandidate{
            runtime_id,
            warming ? RuntimeCandidateState::Idle
                    : toRoutingState(runtime_state),
            jobs_ahead,
            has_running,
            warming ? true : record.runtime->healthyRelaxed(),
            qai_forge::RuntimePriority::NORMAL,
            1,
            slots_free,
        });
    }

    const auto chosen = routing_policy_->choose(candidates);
    if (chosen) {
        maybeScaleOutLocked(model_id, candidates, *chosen);
        auto it = runtimes_.find(*chosen);
        if (it != runtimes_.end()) {
            return it->second;
        }
    }

    // Growing a replica still consumes a resident-runtime slot, so it must
    // respect max_active_models the same way the first replica of a model
    // does in reserve() — otherwise a hot model's replica growth can push
    // the pool past its configured capacity. If no slot can be freed, fall
    // through to the existing-replica fallback below instead of growing.
    if (replicas_it->second.size() < config_.max_replicas_per_model &&
        ensureCapacityLocked(model_id)) {
        replicas_it = replicas_by_model_.find(model_id);
        const uint64_t next_replica_id =
            (replicas_it == replicas_by_model_.end() ||
             replicas_it->second.empty())
                ? 0
                : replicas_it->second.back().replica_id + 1;
        return createRuntimeLocked(
            qai_forge::execution::RuntimeId{model_id, next_replica_id});
    }

    RuntimeRecord* fallback = firstReplicaRecordLocked(model_id);
    if (fallback) {
        return *fallback;
    }

    return createRuntimeLocked(
        qai_forge::execution::RuntimeId{model_id, 0});
}

void EmbeddingModelPool::publishLoadLocked() {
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
    placement_->loadTracker().publish("embedding", std::move(loads));
}

bool EmbeddingModelPool::hasCapacityWithoutEvictionLocked(
    const std::string& model_id) const {
    if (load_coordinator_->isMemoryTransitionActive()) {
        return false;
    }
    // The model is already resident, so only memory limits another replica.
    return availableMemoryMb() >=
           modelMemoryMb(model_id) + config_.memory_headroom_mb;
}

void EmbeddingModelPool::eraseRuntimeLocked(
    const qai_forge::execution::RuntimeId& runtime_id) {
    runtimes_.erase(runtime_id);
    auto bucket_it = replicas_by_model_.find(runtime_id.model_id);
    if (bucket_it != replicas_by_model_.end()) {
        auto& bucket = bucket_it->second;
        bucket.erase(std::remove(bucket.begin(), bucket.end(), runtime_id),
                     bucket.end());
        if (bucket.empty()) {
            replicas_by_model_.erase(bucket_it);
        }
    }
}

void EmbeddingModelPool::reapFailedScaledOutLocked() {
    std::vector<qai_forge::execution::RuntimeId> failed;
    for (const auto& [runtime_id, record] : runtimes_) {
        if (record.scaled_out && record.reservation_count == 0 &&
            record.runtime->stateRelaxed() == ModelRuntimeState::Failed) {
            failed.push_back(runtime_id);
        }
    }
    for (const auto& runtime_id : failed) {
        LOG_WARN("[EmbeddingModelPool] Dropping scaled-out replica that failed "
                 "to load: model=" << runtime_id.model_id
                 << " replica=" << runtime_id.replica_id);
        auto it = runtimes_.find(runtime_id);
        if (it != runtimes_.end()) {
            try {
                it->second.runtime->stop(false);
            } catch (const std::exception& e) {
                LOG_ERROR("[EmbeddingModelPool] Error stopping failed replica: "
                          << e.what());
            }
        }
        eraseRuntimeLocked(runtime_id);
    }
}

void EmbeddingModelPool::maybeScaleOutLocked(
    const std::string& model_id,
    const std::vector<RuntimeCandidate>& candidates,
    const qai_forge::execution::RuntimeId& chosen) {
    if (!config_.proactive_scale_out || config_.max_replicas_per_model < 2) {
        return;
    }
    const auto replicas_it = replicas_by_model_.find(model_id);
    if (replicas_it == replicas_by_model_.end()) {
        return;
    }

    // A replica that is still loading its first model is busy only because
    // of that load; adding another copy now would load the model twice.
    const auto chosen_it = runtimes_.find(chosen);
    if (chosen_it == runtimes_.end()) {
        return;
    }
    const ModelRuntimeState chosen_state =
        chosen_it->second.runtime->stateRelaxed();
    if (chosen_state != ModelRuntimeState::Idle &&
        chosen_state != ModelRuntimeState::Running) {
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
        if (it == runtimes_.end() || !it->second.scaled_out) {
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
    input.capacity_available = [&] {
        return hasCapacityWithoutEvictionLocked(model_id);
    };
    if (!shouldScaleOut(input)) {
        return;
    }

    const uint64_t next_replica_id = replicas_it->second.back().replica_id + 1;
    RuntimeRecord& record = createRuntimeLocked(
        qai_forge::execution::RuntimeId{model_id, next_replica_id});
    record.scaled_out = true;
    record.runtime->prewarm();
    last_scale_out_[model_id] = input.now;
    LOG_INFO("[EmbeddingModelPool] Scale-out: model=" << model_id
             << " replica=" << next_replica_id << " (replica "
             << chosen.replica_id << " has no free slot)");
}

EmbeddingModelPool::RuntimeRecord& EmbeddingModelPool::createRuntimeLocked(
    const qai_forge::execution::RuntimeId& runtime_id) {

    LOG_INFO("[EmbeddingModelPool] Creating runtime for model '"
             << runtime_id.model_id << "' replica=" << runtime_id.replica_id);

    // Create backend instance
    std::unique_ptr<EmbeddingBackendAdapter> backend;
    try {
        backend = factory_(runtime_id.model_id);
    } catch (const std::exception& e) {
        LOG_ERROR("[EmbeddingModelPool] Failed to create backend for model '"
                  << runtime_id.model_id << "': " << e.what());
        throw;
    }

    // The pool queries runtime state directly instead of mirroring it through
    // callbacks, which avoids callback re-entry while the pool mutex is held.
    auto runtime = std::make_unique<EmbeddingModelRuntime>(
        runtime_id.model_id,
        std::move(backend),
        BackendFactory::createEmbeddingOrchestrator(),
        load_coordinator_,
        modelMemoryMb(runtime_id.model_id),
        runtime_events_,
        placement_,
        runtime_id.replica_id);

    runtime->start();

    // Insert into map
    RuntimeRecord record;
    record.runtime = std::move(runtime);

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

    LOG_DEBUG("[EmbeddingModelPool] Runtime created for model '"
              << runtime_id.model_id << "' replica=" << runtime_id.replica_id);
    return it->second;
}

EmbeddingModelPool::RuntimeRecord*
EmbeddingModelPool::firstReplicaRecordLocked(const std::string& model_id) {
    const auto* replicas = replicasForModelLocked(model_id);
    if (!replicas || replicas->empty()) {
        return nullptr;
    }
    auto it = runtimes_.find(replicas->front());
    return it != runtimes_.end() ? &it->second : nullptr;
}

const std::vector<qai_forge::execution::RuntimeId>*
EmbeddingModelPool::replicasForModelLocked(const std::string& model_id) const {
    auto it = replicas_by_model_.find(model_id);
    return it != replicas_by_model_.end() ? &it->second : nullptr;
}

size_t EmbeddingModelPool::activeModelCount() const {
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

long EmbeddingModelPool::availableMemoryMb() const {
    return load_coordinator_->availableMemoryMb();
}

long EmbeddingModelPool::modelMemoryMb(const std::string& model_id) const {
    const auto config =
        ModelConfigManager::getInstance().getModelConfig(model_id);
    if (!config) {
        LOG_WARN("[EmbeddingModelPool] Model '" << model_id
                 << "' not found in config — assuming 512MB");
        return 512;
    }

    // Use memory_requirement_mb if available, otherwise estimate
    if (config->memory_requirement_mb > 0) {
        return config->memory_requirement_mb;
    }

    // Default estimate for embedding models
    return 512;
}

} // namespace scheduler
