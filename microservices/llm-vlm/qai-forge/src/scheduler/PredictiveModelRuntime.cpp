// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/PredictiveModelRuntime.h"

#include "qai_forge/backend/PredictiveBackendAdapter.h"
#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/Logger.h"
#include "qai_forge/utils/RequestTrace.h"
#include "qai_forge/utils/UseLock.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace scheduler {

namespace {

GenAIException stoppedError(const std::string& model_id) {
    return GenAIException(
        GenAIErrorCode::HARDWARE_UNAVAILABLE,
        "Predictive runtime for model '" + model_id + "' is shutting down");
}

GenAIException executionError(const std::string& model_id,
                              const std::exception& error) {
    return GenAIException(
        GenAIErrorCode::INFERENCE_FAILED,
        "Inference failed for model '" + model_id + "': " + error.what());
}

bool canAppend(const TensorInferenceRequest& candidate,
               size_t used,
               size_t capacity) {
    const size_t candidate_batch =
        PredictiveModelRuntime::requestBatchSize(candidate);
    return candidate_batch > 0 && candidate_batch <= capacity - used;
}

std::chrono::milliseconds batchWaitDuration() {
    long value = 10;
    if (const char* env = std::getenv("PREDICTIVE_BATCH_WAIT_MS")) {
        try {
            value = std::stol(env);
        } catch (...) {
        }
    }
    return std::chrono::milliseconds(std::max(0L, value));
}

uint8_t paddingValue(const ModelTensorSpec& spec, TensorDataType dtype) {
    if (dtype == TensorDataType::UINT8) {
        return static_cast<uint8_t>(
            std::max(0, std::min(255, spec.quant_zero_point)));
    }
    if (dtype == TensorDataType::INT8) {
        const int value = std::max(-128, std::min(127, spec.quant_zero_point));
        return static_cast<uint8_t>(static_cast<int8_t>(value));
    }
    return 0;
}

void waitForDspMemoryReclaim(const std::string& model_id,
                             bool stop_requested) {
    const char* value = std::getenv("DSP_RECLAIM_DELAY_MS");
    long delay_ms = 2000;
    if (value && value[0] != '\0') {
        try {
            delay_ms = std::stol(value);
        } catch (...) {
        }
    }

    if (delay_ms <= 0 || stop_requested) {
        return;
    }

    LOG_INFO("[PredictiveModelRuntime] Waiting " << delay_ms
             << "ms after backend teardown for DSP memory reclaim: model="
             << model_id);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
}

} // namespace

PredictiveModelRuntime::PredictiveModelRuntime(
    std::string model_id,
    std::unique_ptr<PredictiveBackendAdapter> backend,
    std::shared_ptr<PredictiveOrchestrator> orchestrator,
    std::shared_ptr<ModelLoadCoordinator> load_coordinator,
    long model_memory_mb,
    std::shared_ptr<PlacementAdmissionGateway> placement,
    ModelRuntimeEvents events,
    uint64_t replica_id,
    qai_forge::RuntimePriority native_priority)
    : model_id_(model_id),
      runtime_id_{model_id, replica_id},
      backend_(std::move(backend)),
      orchestrator_(std::move(orchestrator)),
      load_coordinator_(std::move(load_coordinator)),
      placement_(std::move(placement)),
      model_memory_mb_(model_memory_mb > 0 ? model_memory_mb : 512),
      native_priority_(native_priority),
      events_(std::move(events)) {
    if (model_id_.empty()) {
        throw std::invalid_argument(
            "PredictiveModelRuntime requires a non-empty model id");
    }
    if (!backend_) {
        throw std::invalid_argument(
            "PredictiveModelRuntime requires a backend");
    }
    if (!orchestrator_) {
        throw std::invalid_argument(
            "PredictiveModelRuntime requires an orchestrator");
    }
    if (!load_coordinator_) {
        throw std::invalid_argument(
            "PredictiveModelRuntime requires a model load coordinator");
    }
    if (!placement_) {
        throw std::invalid_argument(
            "PredictiveModelRuntime requires a placement admission gateway");
    }
}

PredictiveModelRuntime::~PredictiveModelRuntime() {
    stop(true);
}

void PredictiveModelRuntime::start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) {
            return;
        }
        stop_requested_ = false;
        state_ = ModelRuntimeState::NotResident;
        started_ = true;
        try {
            executor_thread_ =
                std::thread(&PredictiveModelRuntime::executorLoop, this);
        } catch (...) {
            started_ = false;
            throw;
        }
    }
    ensureBatchCapacityComputed();
    LOG_INFO("[PredictiveModelRuntime] Started executor: model=" << model_id_
             << " replica=" << runtime_id_.replica_id);
}

void PredictiveModelRuntime::prewarm() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_requested_) {
            return;
        }
        prewarm_requested_ = true;
    }
    cv_.notify_one();
}

size_t PredictiveModelRuntime::requestBatchSize(
    const TensorInferenceRequest& request) {
    if (request.inputs.empty() || request.inputs.front().shape.empty() ||
        request.inputs.front().shape.front() <= 0) {
        return 0;
    }
    return static_cast<size_t>(request.inputs.front().shape.front());
}

void PredictiveModelRuntime::ensureBatchCapacityComputed() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (batch_capacity_.has_value()) {
            return;
        }
    }
    const auto stored_config =
        ModelConfigManager::getInstance().getModelConfig(model_id_);
    const std::optional<ModelConfig> config =
        stored_config ? std::optional<ModelConfig>(*stored_config)
                      : std::nullopt;
    size_t computed = 1;
    if (config && !config->input_specs.empty() &&
        !config->input_specs.front().shape.empty() &&
        config->input_specs.front().shape.front() > 1) {
        computed = static_cast<size_t>(
            config->input_specs.front().shape.front());
        for (const auto& spec : config->input_specs) {
            if (spec.shape.empty() || spec.shape.front() <= 0 ||
                static_cast<size_t>(spec.shape.front()) != computed) {
                computed = 1;
                break;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!batch_capacity_.has_value()) {
            batch_capacity_ = computed;
        }
    }
    cached_batch_capacity_.store(computed, std::memory_order_relaxed);
}

std::vector<PredictiveJobPtr> PredictiveModelRuntime::drainQueuedJobs() {
    std::vector<PredictiveJobPtr> drained;
    std::lock_guard<std::mutex> lock(mutex_);
    drained.reserve(queue_.size());
    for (auto& queued : queue_) {
        drained.push_back(std::move(queued.job));
    }
    queue_.clear();
    queue_depth_relaxed_.store(0, std::memory_order_relaxed);
    return drained;
}

PredictiveAdmissionSnapshot PredictiveModelRuntime::admissionSnapshot() const {
    PredictiveAdmissionSnapshot snapshot;
    size_t cached = cached_batch_capacity_.load(std::memory_order_relaxed);
    snapshot.batch_capacity = cached > 0 ? cached : 1;
    std::lock_guard<std::mutex> lock(mutex_);
    size_t total = 0;
    for (const auto& queued : queue_) {
        total += requestBatchSize(queued.job->prepared);
    }
    snapshot.queued_samples = total;
    return snapshot;
}

bool PredictiveModelRuntime::enqueue(PredictiveJobPtr job,
                                     size_t max_queue_depth) {
    if (!job) {
        throw std::invalid_argument(
            "PredictiveModelRuntime::enqueue received null job");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || stop_requested_) {
            return false;
        }
        if (max_queue_depth > 0 && queue_.size() >= max_queue_depth) {
            return false;
        }
        queue_.push_back(
            {std::move(job), std::chrono::steady_clock::now()});
        queue_depth_relaxed_.store(queue_.size(), std::memory_order_relaxed);
        const auto& queued = queue_.back().job;
        LOG_INFO("[PredictiveModelRuntime] Enqueued inference: model="
                 << model_id_ << " replica=" << runtime_id_.replica_id
                 << " request=" << queued->job_id
                 << " batch=" << requestBatchSize(queued->prepared)
                 << " queue_depth=" << queue_.size());
    }
    cv_.notify_one();
    return true;
}

void PredictiveModelRuntime::stop(bool force) {
    (void)force;
    std::deque<PredictiveJobPtr> queued;
    bool should_join = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ && state_ == ModelRuntimeState::Stopped) {
            return;
        }
        stop_requested_ = true;
        while (!queue_.empty()) {
            queued.push_back(std::move(queue_.front().job));
            queue_.pop_front();
        }
        queue_depth_relaxed_.store(0, std::memory_order_relaxed);
        should_join = executor_thread_.joinable();
    }

    cv_.notify_all();
    failJobs(std::move(queued), stoppedError(model_id_));
    if (should_join) {
        executor_thread_.join();
    }

    setState(ModelRuntimeState::Evicting);
    {
        auto reclaim = load_coordinator_->beginReclaim(model_id_);
        if (unloadBackend()) {
            waitForDspMemoryReclaim(model_id_, false);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        running_job_.reset();
    }
    has_running_job_relaxed_.store(false, std::memory_order_relaxed);
    setState(ModelRuntimeState::Stopped);
    LOG_INFO("[PredictiveModelRuntime] Stopped executor: model=" << model_id_
             << " replica=" << runtime_id_.replica_id);
}

ModelRuntimeSnapshot PredictiveModelRuntime::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ModelRuntimeSnapshot snapshot;
    snapshot.model_id = model_id_;
    snapshot.state = state_;
    snapshot.queue.any_request = queue_.size();
    snapshot.has_running_job = static_cast<bool>(running_job_);
    snapshot.running_job_id = running_job_ ? running_job_->job_id : std::string{};
    snapshot.healthy = backend_healthy_;
    return snapshot;
}

ModelRuntimeState PredictiveModelRuntime::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::string PredictiveModelRuntime::modelId() const {
    return model_id_;
}

std::chrono::steady_clock::time_point
PredictiveModelRuntime::lastUsedAt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_used_at_;
}

void PredictiveModelRuntime::executorLoop() {
    while (true) {
        std::vector<scheduler::PredictiveBatchEntry> batch;
        size_t used = 0;
        if (!batch_capacity_.has_value()) {
            // Normally already computed by start() before this thread runs
            // its first iteration; this is a defensive fallback in case the
            // thread reaches here first (benign race — both paths compute
            // and cache the identical value).
            ensureBatchCapacityComputed();
        }
        size_t capacity = batch_capacity_.has_value() ? *batch_capacity_ : 1;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return stop_requested_ || !queue_.empty() || prewarm_requested_;
            });
            if (stop_requested_) break;

            if (queue_.empty()) {
                // Warm-up only: load the model so this replica can accept work.
                prewarm_requested_ = false;
                lock.unlock();
                try {
                    ensureModelLoaded();
                } catch (const std::exception& error) {
                    LOG_WARN("[PredictiveModelRuntime] Prewarm failed: model="
                             << model_id_ << " replica=" << runtime_id_.replica_id
                             << " message=\"" << error.what() << "\"");
                }
                continue;
            }
            prewarm_requested_ = false;

            const auto anchor_enqueued_at = queue_.front().enqueued_at;
            PredictiveJobPtr first = std::move(queue_.front().job);
            queue_.pop_front();
            used = requestBatchSize(first->prepared);
            if (used == 0 || used > capacity) capacity = used ? used : 1;
            batch.push_back({first, 0, used});
            running_job_ = first;
            has_running_job_relaxed_.store(true, std::memory_order_relaxed);
            last_used_at_ = std::chrono::steady_clock::now();

            const auto deadline = anchor_enqueued_at + batchWaitDuration();
            constexpr size_t kBatchLookahead = 32;
            while (capacity > 1 && used < capacity) {
                // For the small bounded queue, subset-sum over the scanned
                // prefix finds the fullest combination while the oldest job
                // remains the mandatory anchor.
                std::vector<std::list<QueuedJob>::iterator> candidates;
                size_t inspected = 0;
                for (auto it = queue_.begin();
                     it != queue_.end() && inspected < kBatchLookahead;
                     ++it, ++inspected) {
                    if (canAppend(it->job->prepared, used, capacity)) {
                        candidates.push_back(it);
                    }
                }

                const size_t remaining = capacity - used;
                std::vector<int> previous(remaining + 1, -1);
                std::vector<int> picked_by(remaining + 1, -1);
                previous[0] = 0;
                for (size_t index = 0; index < candidates.size(); ++index) {
                    const size_t count =
                        requestBatchSize(candidates[index]->job->prepared);
                    for (size_t total = remaining; total >= count; --total) {
                        if (previous[total] == -1 &&
                            previous[total - count] != -1) {
                            previous[total] = static_cast<int>(total - count);
                            picked_by[total] = static_cast<int>(index);
                        }
                        if (total == count) break;
                    }
                }

                size_t best = remaining;
                while (best > 0 && previous[best] == -1) --best;
                const bool deadline_reached =
                    std::chrono::steady_clock::now() >= deadline;
                // Do not commit a partial combination before the deadline:
                // a later arrival may produce an exact fill with fewer dummy
                // slots. At the deadline, commit the fullest available subset.
                if (best == remaining || (deadline_reached && best > 0)) {
                    std::vector<size_t> selected;
                    for (size_t total = best; total > 0;) {
                        const int index = picked_by[total];
                        selected.push_back(static_cast<size_t>(index));
                        total = static_cast<size_t>(previous[total]);
                    }
                    std::sort(selected.begin(), selected.end());
                    std::vector<scheduler::PredictiveBatchEntry> additions;
                    additions.reserve(selected.size());
                    size_t offset = used;
                    for (const size_t index : selected) {
                        const size_t count =
                            requestBatchSize(candidates[index]->job->prepared);
                        additions.push_back(
                            {candidates[index]->job, offset, count});
                        offset += count;
                    }
                    // Erasing one std::list node does not invalidate iterators
                    // to any other node, so preserve arrival order directly.
                    for (const size_t index : selected) {
                        queue_.erase(candidates[index]);
                    }
                    batch.insert(batch.end(),
                                 additions.begin(), additions.end());
                    used = offset;
                    break;
                }

                if (deadline_reached) break;
                const size_t old_size = queue_.size();
                cv_.wait_until(lock, deadline, [this, old_size]() {
                    return stop_requested_ || queue_.size() != old_size;
                });
                if (stop_requested_) break;
                if (queue_.size() == old_size &&
                    std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
            }
            queue_depth_relaxed_.store(queue_.size(), std::memory_order_relaxed);
        }

        if (stop_requested_) {
            for (const auto& entry : batch)
                notifyError(entry.job, stoppedError(model_id_));
            break;
        }

        LOG_INFO("[PredictiveModelRuntime] Selected physical batch: model="
                 << model_id_ << " replica=" << runtime_id_.replica_id
                 << " capacity=" << capacity
                 << " samples=" << used << " requests=" << batch.size());
        for (const auto& entry : batch) {
            LOG_INFO("[PredictiveModelRuntime] Batch entry: model=" << model_id_
                     << " replica=" << runtime_id_.replica_id
                     << " request=" << entry.job->job_id
                     << " offset=" << entry.batch_offset
                     << " count=" << entry.batch_count);
        }

        auto clear_running = [this]() {
            std::lock_guard<std::mutex> lock(mutex_);
            running_job_.reset();
            last_used_at_ = std::chrono::steady_clock::now();
            has_running_job_relaxed_.store(false, std::memory_order_relaxed);
        };

        try {
            scheduler::PredictiveBatch batch_context{model_id_, capacity, batch};
            ensureModelLoaded();
            setState(ModelRuntimeState::Running);
            const auto started_at = std::chrono::steady_clock::now();
            const auto started_wall = std::chrono::system_clock::now();
            for (const auto& entry : batch) {
                entry.job->trace.mark("run_started", started_wall);
            }
            LOG_INFO("[PredictiveModelRuntime] Physical inference started: model="
                     << model_id_ << " replica=" << runtime_id_.replica_id
                     << " capacity=" << capacity
                     << " samples=" << used << " requests=" << batch.size());
            TensorInferenceResponse combined =
                orchestrator_->executeBatch(batch_context, *backend_);
            const auto finished_at = std::chrono::steady_clock::now();
            const auto finished_wall = std::chrono::system_clock::now();
            for (const auto& entry : batch) {
                entry.job->trace.mark("completed", finished_wall);
            }
            const double physical_latency_ms =
                std::chrono::duration<double, std::milli>(
                    finished_at - started_at)
                    .count();
            LOG_INFO("[PredictiveModelRuntime] Physical inference completed: model="
                     << model_id_ << " replica=" << runtime_id_.replica_id
                     << " latency_ms="
                     << physical_latency_ms
                     << " outputs=" << combined.outputs.size());
            // Take ownership of each combined output once (a move, no copy).
            // Every request's response then views its slice of that shared
            // buffer, so demux costs no per-request copy; the buffer lives
            // until the last response referencing it is released.
            std::vector<std::shared_ptr<const std::vector<uint8_t>>> buffers;
            buffers.reserve(combined.outputs.size());
            for (auto& output : combined.outputs) {
                buffers.push_back(std::make_shared<std::vector<uint8_t>>(
                    std::move(output.data)));
            }

            std::vector<TensorInferenceResponse> responses;
            responses.reserve(batch.size());
            for (const auto& entry : batch) {
                const auto& requested = entry.job->prepared.output_names;
                const std::unordered_set<std::string> wanted(
                    requested.begin(), requested.end());
                std::unordered_set<std::string> returned;
                TensorInferenceResponse response;
                response.model = entry.job->model_id;
                response.request_id = entry.job->job_id;
                response.stats.latency_ms =
                    std::chrono::duration<double, std::milli>(
                        finished_at - started_at).count();
                response.stats.backend_name = combined.stats.backend_name;
                for (size_t index = 0; index < combined.outputs.size(); ++index) {
                    const auto& output = combined.outputs[index];
                    if (!wanted.empty() && wanted.count(output.name) == 0) continue;
                    const auto& buffer = buffers[index];
                    if (output.shape.empty() ||
                        output.shape.front() != static_cast<int64_t>(capacity) ||
                        buffer->size() % capacity != 0 ||
                        entry.batch_offset > capacity ||
                        entry.batch_count > capacity - entry.batch_offset) {
                        throw std::runtime_error(
                            "Backend returned an output that cannot be demultiplexed");
                    }
                    returned.insert(output.name);
                    const size_t bytes_per_sample = buffer->size() / capacity;
                    const size_t begin_offset = entry.batch_offset * bytes_per_sample;
                    const size_t output_length = entry.batch_count * bytes_per_sample;
                    OutputTensor split;
                    split.name = output.name;
                    split.dtype = output.dtype;
                    split.shape = output.shape;
                    split.shape.front() = static_cast<int64_t>(entry.batch_count);
                    split.setView(buffer->data() + begin_offset, output_length, buffer);
                    response.outputs.push_back(std::move(split));
                }
                for (const auto& name : requested) {
                    if (!returned.count(name)) {
                        throw GenAIException(
                            GenAIErrorCode::INFERENCE_FAILED,
                            "Backend did not return requested output tensor: " + name);
                    }
                }
                LOG_INFO("[PredictiveModelRuntime] Demultiplexed response: model="
                         << model_id_ << " replica=" << runtime_id_.replica_id
                         << " request=" << entry.job->job_id
                         << " batch=" << entry.batch_count
                         << " outputs=" << response.outputs.size());
                responses.push_back(std::move(response));
            }
            clear_running();
            setState(ModelRuntimeState::Idle);
            for (size_t index = 0; index < batch.size(); ++index) {
                if (batch[index].job->callbacks.on_complete) {
                    try {
                        batch[index].job->callbacks.on_complete(
                            std::move(responses[index]));
                    } catch (...) {
                    }
                }
                LOG_INFO("[PredictiveModelRuntime] Inference succeeded: model="
                         << model_id_ << " replica=" << runtime_id_.replica_id
                         << " request=" << batch[index].job->job_id
                         << " batch=" << batch[index].batch_count);
                LOG_DEBUG("[PredictiveModelRuntime] trace model="
                          << model_id_ << " replica=" << runtime_id_.replica_id
                          << " request=" << batch[index].job->job_id << " "
                          << batch[index].job->trace.formatMarks());
            }
        } catch (const GenAIException& error) {
            LOG_ERROR("[PredictiveModelRuntime] Inference failed: model="
                      << model_id_ << " replica=" << runtime_id_.replica_id
                      << " requests=" << batch.size()
                      << " status=" << qai_forge::errors::httpStatusFor(error.code)
                      << " error=" << error.message);
            if (state() != ModelRuntimeState::Failed) {
                if (qai_forge::errors::requiresBackendRecovery(error.code)) recoverBackend();
                else setState(ModelRuntimeState::Idle);
            }
            clear_running();
            for (const auto& entry : batch) {
                LOG_DEBUG("[PredictiveModelRuntime] trace model="
                          << model_id_ << " replica=" << runtime_id_.replica_id
                          << " request=" << entry.job->job_id << " "
                          << entry.job->trace.formatMarks());
                notifyError(entry.job, error);
            }
        } catch (const std::exception& error) {
            LOG_ERROR("[PredictiveModelRuntime] Inference exception: model="
                      << model_id_ << " replica=" << runtime_id_.replica_id
                      << " requests=" << batch.size()
                      << " error=" << error.what());
            recoverBackend();
            clear_running();
            const GenAIException converted = executionError(model_id_, error);
            for (const auto& entry : batch) {
                LOG_DEBUG("[PredictiveModelRuntime] trace model="
                          << model_id_ << " replica=" << runtime_id_.replica_id
                          << " request=" << entry.job->job_id << " "
                          << entry.job->trace.formatMarks());
                notifyError(entry.job, converted);
            }
        } catch (...) {
            LOG_ERROR("[PredictiveModelRuntime] Inference failed with unknown exception: model="
                      << model_id_ << " replica=" << runtime_id_.replica_id
                      << " requests=" << batch.size());
            recoverBackend();
            clear_running();
            const GenAIException converted(
                GenAIErrorCode::INFERENCE_FAILED,
                "Inference failed for model '" + model_id_ + "'");
            for (const auto& entry : batch) {
                LOG_DEBUG("[PredictiveModelRuntime] trace model="
                          << model_id_ << " replica=" << runtime_id_.replica_id
                          << " request=" << entry.job->job_id << " "
                          << entry.job->trace.formatMarks());
                notifyError(entry.job, converted);
            }
        }
    }
}

void PredictiveModelRuntime::ensureModelLoaded() {
    bool needs_cleanup = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_requested_) {
            throw stoppedError(model_id_);
        }
        if (state_ == ModelRuntimeState::Idle && backend_healthy_ &&
            backend_->isHealthy()) {
            return;
        }
        needs_cleanup = backend_started_;
    }

    if (needs_cleanup) {
        setState(ModelRuntimeState::Evicting);
        auto reclaim = load_coordinator_->beginReclaim(model_id_);
        if (unloadBackend()) {
            waitForDspMemoryReclaim(model_id_, false);
        }
    }

    const auto config =
        ModelConfigManager::getInstance().getModelConfig(model_id_);
    if (!config) {
        setState(ModelRuntimeState::Failed);
        throw GenAIException(
            GenAIErrorCode::MODEL_NOT_FOUND,
            "Model '" + model_id_ + "' not found in ModelConfigManager");
    }

    constexpr size_t kMaxLoadAttempts = 2;
    for (size_t attempt = 1; attempt <= kMaxLoadAttempts; ++attempt) {
        ModelLoadCoordinator::LoadReservation reservation;
        try {
            reservation =
                load_coordinator_->acquire(model_id_, model_memory_mb_);
        } catch (const GenAIException&) {
            setState(ModelRuntimeState::Failed);
            throw;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_) {
                reservation.release();
                throw stoppedError(model_id_);
            }
        }
        setState(ModelRuntimeState::Loading);

        auto cleanup_failed_attempt = [this, &reservation]() {
            setState(ModelRuntimeState::Evicting);
            auto reclaim = load_coordinator_->beginReclaim(
                model_id_,
                std::move(reservation));
            if (unloadBackend()) {
                bool stopping = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stopping = stop_requested_;
                }
                waitForDspMemoryReclaim(model_id_, stopping);
            }
        };

        try {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                backend_started_ = true;
            }
            LOG_INFO("[PredictiveModelRuntime] Loading backend: model="
                     << model_id_ << " replica=" << runtime_id_.replica_id
                     << " attempt=" << attempt
                     << "/" << kMaxLoadAttempts);
            auto placement_admission =
                placement_->tryAcquireAutomatic(runtime_id_, model_id_);
            if (!placement_admission.granted) {
                throw GenAIException(
                    GenAIErrorCode::HARDWARE_UNAVAILABLE,
                    "Placement admission denied for model '" + model_id_ +
                        "': " + placement_admission.denial_reason);
            }
            // Placement is priority-agnostic; patch in the replica's priority.
            qai_forge::execution::ExecutionPlan plan =
                placement_admission.reservation.plan();
            plan.priority = native_priority_;
            qai_forge::execution::RuntimeLaunchRequest launch_request{
                runtime_id_, model_id_, plan};
            try {
                backend_->initialize(launch_request);
            } catch (...) {
                placement_->reportLoadFailure(plan);
                throw;
            }
            placement_reservation_ = std::move(placement_admission.reservation);
            if (!backend_->isHealthy()) {
                throw std::runtime_error(
                    "Backend health check failed after initialization");
            }

            reservation.release();
            qai_forge::writeUseLock(model_id_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                use_lock_written_ = true;
                backend_healthy_ = true;
                last_used_at_ = std::chrono::steady_clock::now();
            }
            healthy_relaxed_.store(true, std::memory_order_relaxed);
            setState(ModelRuntimeState::Idle);
            LOG_INFO("[PredictiveModelRuntime] Backend loaded: model="
                     << model_id_ << " replica=" << runtime_id_.replica_id
                     << " backend=" << backend_->name());
            return;
        } catch (const GenAIException&) {
            cleanup_failed_attempt();
            if (attempt == kMaxLoadAttempts) {
                setState(ModelRuntimeState::Failed);
                throw;
            }
        } catch (const std::exception& error) {
            cleanup_failed_attempt();
            if (attempt == kMaxLoadAttempts) {
                setState(ModelRuntimeState::Failed);
                throw GenAIException(
                    GenAIErrorCode::INTERNAL_ERROR,
                    "Failed to load model '" + model_id_ + "': " + error.what());
            }
        }
    }
}

bool PredictiveModelRuntime::unloadBackend() {
    bool should_unload = false;
    bool remove_use_lock = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        should_unload = backend_started_;
        remove_use_lock = use_lock_written_;
        backend_started_ = false;
        use_lock_written_ = false;
        backend_healthy_ = false;
    }
    healthy_relaxed_.store(false, std::memory_order_relaxed);
    // Release any resource lease regardless of whether the backend actually
    // started — a failed load attempt after placement admission but before
    // backend_started_ was observably true must not leak the lease either.
    placement_reservation_.release();
    if (!should_unload) {
        return false;
    }

    try {
        backend_->shutdown();
    } catch (const std::exception& error) {
        LOG_ERROR("[PredictiveModelRuntime] Backend shutdown failed: model="
                  << model_id_ << " replica=" << runtime_id_.replica_id
                  << " message=\"" << error.what() << "\"");
    }
    if (remove_use_lock) {
        qai_forge::removeUseLock(model_id_);
    }
    return true;
}

void PredictiveModelRuntime::recoverBackend() {
    setState(ModelRuntimeState::Evicting);
    {
        auto reclaim = load_coordinator_->beginReclaim(model_id_);
        if (unloadBackend()) {
            bool stopping = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stopping = stop_requested_;
            }
            waitForDspMemoryReclaim(model_id_, stopping);
        }
    }
    setState(ModelRuntimeState::Failed);
}

void PredictiveModelRuntime::setState(ModelRuntimeState state) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == state) {
            return;
        }
        state_ = state;
    }
    state_relaxed_.store(state, std::memory_order_relaxed);
    notifyStateChanged(state);
}

void PredictiveModelRuntime::notifyStateChanged(ModelRuntimeState state) {
    if (!events_.on_state_changed) {
        return;
    }
    try {
        events_.on_state_changed(model_id_, state);
    } catch (...) {
    }
}

void PredictiveModelRuntime::failJobs(
    std::deque<PredictiveJobPtr> jobs,
    const GenAIException& error) {
    while (!jobs.empty()) {
        PredictiveJobPtr job = std::move(jobs.front());
        jobs.pop_front();
        notifyError(job, error);
    }
}

void PredictiveModelRuntime::notifyComplete(
    const PredictiveJobPtr& job,
    TensorInferenceResponse&& response) {
    if (!job || !job->callbacks.on_complete) {
        return;
    }
    try {
        job->callbacks.on_complete(std::move(response));
    } catch (...) {
    }
}

void PredictiveModelRuntime::notifyError(const PredictiveJobPtr& job,
                                         const GenAIException& error) {
    if (!job || !job->callbacks.on_error) {
        return;
    }
    try {
        job->callbacks.on_error(error);
    } catch (...) {
    }
}

} // namespace scheduler
