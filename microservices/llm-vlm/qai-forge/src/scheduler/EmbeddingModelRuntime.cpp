// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/EmbeddingModelRuntime.h"

#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/telemetry/TelemetryManager.h"
#include "qai_forge/utils/Logger.h"
#include "qai_forge/utils/RequestTrace.h"

#include <chrono>
#include <deque>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace scheduler {
namespace {

// Pushes job.trace spans to the exporter, subject to sampling;
// failures are always sampled. No-op if telemetry is disabled.
void exportTraceSpans(const EmbeddingJob& job, const std::string& model_id,
                      bool is_error) {
    auto& telemetry = qai_forge::telemetry::TelemetryManager::getInstance();
    if (!telemetry.shouldSample(is_error)) {
        return;
    }
    for (const auto& span : job.trace.buildSpans(
             job.trace_id, job.root_span_id, model_id, job.job_id, is_error)) {
        telemetry.exporter().exportSpan(span);
    }
}

GenAIException stoppedError(const std::string& model_id) {
    return GenAIException(
        GenAIErrorCode::HARDWARE_UNAVAILABLE,
        "Embedding runtime for model '" + model_id + "' is shutting down");
}

GenAIException executionError(
    const std::string& model_id,
    const std::exception& error) {
    return GenAIException(
        GenAIErrorCode::INFERENCE_FAILED,
        "Embedding failed for model '" + model_id + "': " + error.what());
}

}  // namespace

EmbeddingModelRuntime::EmbeddingModelRuntime(
    std::string model_id,
    std::unique_ptr<EmbeddingBackendAdapter> backend,
    std::shared_ptr<EmbeddingOrchestrator> orchestrator,
    std::shared_ptr<ModelLoadCoordinator> load_coordinator,
    long model_memory_mb,
    ModelRuntimeEvents events,
    std::shared_ptr<PlacementAdmissionGateway> placement,
    uint64_t replica_id)
    : model_id_(std::move(model_id)),
      runtime_id_{model_id_, replica_id},
      placement_(placement ? std::move(placement)
                           : PlacementAdmissionGateway::createDefault()),
      backend_(std::move(backend)),
      orchestrator_(std::move(orchestrator)),
      load_coordinator_(std::move(load_coordinator)),
      events_(std::move(events)),
      model_memory_mb_(model_memory_mb > 0 ? model_memory_mb : 512) {
    if (model_id_.empty() || !backend_ || !orchestrator_ ||
        !load_coordinator_) {
        throw std::invalid_argument(
            "EmbeddingModelRuntime requires model, backend, orchestrator, "
            "and load coordinator");
    }
}

EmbeddingModelRuntime::~EmbeddingModelRuntime() {
    stop(true);
}

void EmbeddingModelRuntime::start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) return;
        stop_requested_ = false;
        state_ = ModelRuntimeState::NotResident;
        state_relaxed_.store(state_);
        started_ = true;
        try {
            executor_thread_ =
                std::thread(&EmbeddingModelRuntime::executorLoop, this);
        } catch (...) {
            started_ = false;
            throw;
        }
    }
    notifyStateChanged(ModelRuntimeState::NotResident);
}

bool EmbeddingModelRuntime::enqueue(
    EmbeddingJobPtr job,
    std::size_t max_queue_depth) {
    if (!job) {
        throw std::invalid_argument(
            "EmbeddingModelRuntime::enqueue received null job");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || stop_requested_) return false;
        if (max_queue_depth > 0 && queuedLocked() >= max_queue_depth) {
            return false;
        }
        const auto lane = static_cast<std::size_t>(job->runtime_priority);
        lanes_[lane < kPriorityLanes ? lane : 1].push_back(std::move(job));
        queue_depth_relaxed_.store(queuedLocked());
    }
    cv_.notify_one();
    return true;
}

void EmbeddingModelRuntime::prewarm() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_requested_) return;
        prewarm_requested_ = true;
    }
    cv_.notify_one();
}

std::size_t EmbeddingModelRuntime::queuedLocked() const {
    std::size_t total = 0;
    for (const auto& lane : lanes_) total += lane.size();
    return total;
}

EmbeddingJobPtr EmbeddingModelRuntime::popNextLocked() {
    for (std::size_t i = kPriorityLanes; i-- > 0;) {
        if (lanes_[i].empty()) continue;
        EmbeddingJobPtr job = std::move(lanes_[i].front());
        lanes_[i].pop_front();
        return job;
    }
    return nullptr;
}

size_t EmbeddingModelRuntime::queueDepthAtOrAbove(
    qai_forge::RuntimePriority priority) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t total = 0;
    for (std::size_t i = static_cast<std::size_t>(priority);
         i < kPriorityLanes; ++i) {
        total += lanes_[i].size();
    }
    return total;
}

void EmbeddingModelRuntime::stop(bool force) {
    std::deque<EmbeddingJobPtr> queued;
    bool join = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ && state_ == ModelRuntimeState::Stopped) return;
        stop_requested_ = true;
        for (std::size_t i = kPriorityLanes; i-- > 0;) {
            for (auto& queued_job : lanes_[i]) {
                queued.push_back(std::move(queued_job));
            }
            lanes_[i].clear();
        }
        queue_depth_relaxed_.store(0);
        join = executor_thread_.joinable();
    }
    cv_.notify_all();
    failJobs(std::move(queued), stoppedError(model_id_));
    if (join) executor_thread_.join();

    setState(ModelRuntimeState::Evicting);
    {
        auto reclaim = load_coordinator_->beginReclaim(model_id_);
        unloadBackend(force);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        running_job_.reset();
        has_running_job_relaxed_.store(false);
    }
    setState(ModelRuntimeState::Stopped);
}

ModelRuntimeSnapshot EmbeddingModelRuntime::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ModelRuntimeSnapshot value;
    value.model_id = model_id_;
    value.state = state_;
    value.queue.any_request = queuedLocked();
    value.has_running_job = static_cast<bool>(running_job_);
    value.running_job_id =
        running_job_ ? running_job_->job_id : std::string{};
    value.healthy = backend_healthy_;
    return value;
}

ModelRuntimeState EmbeddingModelRuntime::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::string EmbeddingModelRuntime::modelId() const {
    return model_id_;
}

std::chrono::steady_clock::time_point
EmbeddingModelRuntime::lastUsedAt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_used_at_;
}

void EmbeddingModelRuntime::executorLoop() {
    while (true) {
        EmbeddingJobPtr job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return stop_requested_ || prewarm_requested_ ||
                       queuedLocked() > 0;
            });
            if (stop_requested_) break;
            if (queuedLocked() == 0) {
                // Warm-up only: load the model so this replica can accept work.
                prewarm_requested_ = false;
                lock.unlock();
                try {
                    ensureModelLoaded();
                } catch (const std::exception& error) {
                    LOG_WARN("[EmbeddingModelRuntime] Prewarm failed: model="
                             << model_id_ << " replica="
                             << runtime_id_.replica_id
                             << " message=\"" << error.what() << "\"");
                    // ensureModelLoaded() already released the worker and
                    // placement; Failed lets the pool drop this replica.
                    setState(ModelRuntimeState::Failed);
                }
                continue;
            }
            prewarm_requested_ = false;
            job = popNextLocked();
            queue_depth_relaxed_.store(queuedLocked());
            running_job_ = job;
            has_running_job_relaxed_.store(true);
            last_used_at_ = std::chrono::steady_clock::now();
        }

        try {
            ensureModelLoaded();
            setState(ModelRuntimeState::Running);
            job->trace.mark("run_started");
            job->trace.mark("backend_execute_start");
            auto response =
                orchestrator_->execute(*job, backend_->publicBackend());
            job->trace.mark("backend_execute_end");
            job->trace.mark("completed");
            LOG_INFO("[EmbeddingModelRuntime] Embedding succeeded: model="
                     << model_id_ << " replica=" << runtime_id_.replica_id
                     << " request=" << job->job_id
                     << " inputs=" << job->prepared.inputs.size());
            LOG_DEBUG("[EmbeddingModelRuntime] trace model=" << model_id_
                      << " replica=" << runtime_id_.replica_id
                      << " request=" << job->job_id << " "
                      << job->trace.formatMarks());
            exportTraceSpans(*job, model_id_, /*is_error=*/false);
            notifyComplete(job, response);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                backend_healthy_ = backend_->isHealthy();
                healthy_relaxed_.store(backend_healthy_);
            }
            setState(ModelRuntimeState::Idle);
        } catch (const GenAIException& error) {
            // As in ModelRuntime: force-unload only when the error may mean a
            // corrupted backend; client errors keep the healthy worker (a
            // forced kill skips Hexagon session cleanup).
            bool backend_loaded = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                backend_loaded = backend_started_ && backend_healthy_;
            }
            // 4xx is the caller's mistake: log as a warning, not an outage.
            const int http_status = qai_forge::errors::httpStatusFor(error.code);
            std::ostringstream failure;
            failure << "[EmbeddingModelRuntime] Embedding failed: model="
                    << model_id_ << " replica=" << runtime_id_.replica_id
                    << " request=" << job->job_id
                    << " status=" << http_status
                    << " error=" << error.message;
            if (http_status >= 500) {
                LOG_ERROR(failure.str());
            } else {
                LOG_WARN(failure.str());
            }
            LOG_DEBUG("[EmbeddingModelRuntime] trace model=" << model_id_
                      << " replica=" << runtime_id_.replica_id
                      << " request=" << job->job_id << " "
                      << job->trace.formatMarks());
            exportTraceSpans(*job, model_id_, /*is_error=*/true);
            notifyError(job, error);
            if (backend_loaded &&
                !qai_forge::errors::requiresBackendRecovery(error.code)) {
                setState(ModelRuntimeState::Idle);
            } else {
                recoverBackend();
            }
        } catch (const std::exception& error) {
            LOG_ERROR("[EmbeddingModelRuntime] Embedding exception: model="
                      << model_id_ << " replica=" << runtime_id_.replica_id
                      << " request=" << job->job_id
                      << " error=" << error.what());
            LOG_DEBUG("[EmbeddingModelRuntime] trace model=" << model_id_
                      << " replica=" << runtime_id_.replica_id
                      << " request=" << job->job_id << " "
                      << job->trace.formatMarks());
            exportTraceSpans(*job, model_id_, /*is_error=*/true);
            notifyError(job, executionError(model_id_, error));
            recoverBackend();
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            running_job_.reset();
            has_running_job_relaxed_.store(false);
            last_used_at_ = std::chrono::steady_clock::now();
        }
    }
}

void EmbeddingModelRuntime::ensureModelLoaded() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (backend_started_ && backend_healthy_ &&
            backend_->isHealthy()) {
            return;
        }
    }

    setState(ModelRuntimeState::Loading);
    ModelLoadCoordinator::LoadReservation load =
        load_coordinator_->acquire(model_id_, model_memory_mb_);

    try {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_) throw stoppedError(model_id_);
        }
        auto admission = placement_->tryAcquireAutomatic(runtime_id_, model_id_);
        if (!admission.granted) {
            throw GenAIException(
                GenAIErrorCode::HARDWARE_UNAVAILABLE,
                "Embedding placement denied: " + admission.denial_reason);
        }
        placement_reservation_ = std::move(admission.reservation);
        const qai_forge::execution::RuntimeLaunchRequest launch_request{
            runtime_id_, model_id_, placement_reservation_.plan()};
        try {
            backend_->loadModel(launch_request);
        } catch (...) {
            // Rank this HTP last for a short cooldown so the next replica
            // placement prefers another one.
            placement_->reportLoadFailure(placement_reservation_.plan());
            throw;
        }
        if (!backend_->isHealthy()) {
            throw std::runtime_error(
                "Embedding backend is unhealthy after model load");
        }
        std::lock_guard<std::mutex> lock(mutex_);
        backend_started_ = true;
        backend_healthy_ = true;
        healthy_relaxed_.store(true);
    } catch (...) {
        auto reclaim =
            load_coordinator_->beginReclaim(model_id_, std::move(load));
        try {
            backend_->terminateWorker(true);
        } catch (...) {
        }
        placement_reservation_.release();
        throw;
    }
    setState(ModelRuntimeState::Idle);
}

bool EmbeddingModelRuntime::unloadBackend(bool force) {
    bool loaded = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        loaded = backend_started_;
        backend_started_ = false;
        backend_healthy_ = false;
        healthy_relaxed_.store(false);
    }
    if (loaded) {
        try {
            backend_->unloadModel(force);
        } catch (const std::exception& error) {
            LOG_ERROR("[EmbeddingModelRuntime] Backend unload failed: "
                      << error.what());
        }
    }
    placement_reservation_.release();
    return loaded;
}

void EmbeddingModelRuntime::recoverBackend() {
    setState(ModelRuntimeState::Failed);
    auto reclaim = load_coordinator_->beginReclaim(model_id_);
    unloadBackend(true);
}

void EmbeddingModelRuntime::setState(ModelRuntimeState value) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = value;
        state_relaxed_.store(value);
    }
    notifyStateChanged(value);
}

void EmbeddingModelRuntime::notifyStateChanged(
    ModelRuntimeState value) {
    if (events_.on_state_changed) {
        events_.on_state_changed(model_id_, value);
    }
}

void EmbeddingModelRuntime::failJobs(
    std::deque<EmbeddingJobPtr> jobs,
    const GenAIException& error) {
    while (!jobs.empty()) {
        if (jobs.front()) {
            exportTraceSpans(*jobs.front(), model_id_, /*is_error=*/true);
        }
        notifyError(jobs.front(), error);
        jobs.pop_front();
    }
}

void EmbeddingModelRuntime::notifyComplete(
    const EmbeddingJobPtr& job,
    const qai_forge::EmbeddingResponse& response) {
    if (job && job->callbacks.on_complete) {
        job->callbacks.on_complete(response);
    }
}

void EmbeddingModelRuntime::notifyError(
    const EmbeddingJobPtr& job,
    const GenAIException& error) {
    if (job && job->callbacks.on_error) {
        job->callbacks.on_error(error);
    }
}

}  // namespace scheduler
