// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "admin/ModelFetchJob.h"

#include <chrono>
#include <iterator>
#include <mutex>
#include <random>
#include <sstream>
#include <iomanip>

namespace {

bool isActive(FetchStatus status) {
    return status == FetchStatus::PENDING ||
           status == FetchStatus::DOWNLOADING ||
           status == FetchStatus::EXTRACTING;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// ModelFetchJobRegistry — Singleton
// ─────────────────────────────────────────────────────────────────────────────

ModelFetchJobRegistry& ModelFetchJobRegistry::getInstance() {
    static ModelFetchJobRegistry instance;
    return instance;
}

// ─────────────────────────────────────────────────────────────────────────────
// generateJobId — produce a short random hex ID
// ─────────────────────────────────────────────────────────────────────────────
std::string ModelFetchJobRegistry::generateJobId() {
    // Use current time + random bytes for uniqueness
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    std::mt19937_64 rng(static_cast<uint64_t>(now));
    std::uniform_int_distribution<uint64_t> dist;
    uint64_t val = dist(rng);

    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << val;
    return oss.str();
}

// ─────────────────────────────────────────────────────────────────────────────
// create — allocate and register a new job
// ─────────────────────────────────────────────────────────────────────────────
std::shared_ptr<ModelFetchJob> ModelFetchJobRegistry::create(
    const std::string& model,
    const std::string& runtime,
    const std::string& precision,
    const std::string& version,
    const std::string& chipset,
    const std::string& source)
{
    auto job = std::make_shared<ModelFetchJob>();
    job->model     = model;
    job->runtime   = runtime;
    job->precision = precision;
    job->version   = version;
    job->chipset   = chipset;
    job->source    = source;

    std::unique_lock lock(mutex_);
    do {
        job->job_id = generateJobId();
    } while (jobs_.count(job->job_id) > 0);
    jobs_[job->job_id] = job;
    return job;
}

// ─────────────────────────────────────────────────────────────────────────────
// createIfBelowLimit — atomically enforce active download limit
// ─────────────────────────────────────────────────────────────────────────────
std::shared_ptr<ModelFetchJob> ModelFetchJobRegistry::createIfBelowLimit(
    const std::string& model,
    const std::string& runtime,
    const std::string& precision,
    const std::string& version,
    const std::string& chipset,
    const std::string& source,
    size_t max_active,
    size_t& active_count)
{
    auto job = std::make_shared<ModelFetchJob>();
    job->model     = model;
    job->runtime   = runtime;
    job->precision = precision;
    job->version   = version;
    job->chipset   = chipset;
    job->source    = source;

    std::unique_lock lock(mutex_);
    do {
        job->job_id = generateJobId();
    } while (jobs_.count(job->job_id) > 0);
    active_count = 0;
    for (const auto& entry : jobs_) {
        if (isActive(entry.second->status.load())) ++active_count;
    }
    if (active_count >= max_active) return nullptr;

    jobs_[job->job_id] = job;
    return job;
}

// ─────────────────────────────────────────────────────────────────────────────
// get — look up a job by ID
// ─────────────────────────────────────────────────────────────────────────────
std::shared_ptr<ModelFetchJob> ModelFetchJobRegistry::get(const std::string& job_id) const {
    std::shared_lock lock(mutex_);
    auto it = jobs_.find(job_id);
    return (it != jobs_.end()) ? it->second : nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// pruneOldJobs — remove terminal jobs whose completed_at is past max_age
// ─────────────────────────────────────────────────────────────────────────────
void ModelFetchJobRegistry::pruneOldJobs(int max_age_seconds) {
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::unique_lock lock(mutex_);
    for (auto it = jobs_.begin(); it != jobs_.end(); ) {
        FetchStatus s = it->second->status.load();
        int64_t completed_at = it->second->completed_at.load();
        bool expired = (s == FetchStatus::DONE || s == FetchStatus::FAILED) &&
                       completed_at > 0 &&
                       (now - completed_at) >= max_age_seconds;
        it = expired ? jobs_.erase(it) : std::next(it);
    }
}
