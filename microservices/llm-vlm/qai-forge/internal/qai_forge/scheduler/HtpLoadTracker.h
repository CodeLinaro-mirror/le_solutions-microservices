// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// HtpLoadTracker - per-resource load and load-failure signals for placement.
//
// Pools publish the current load of each resident replica; the placement
// gateway binds a replica to the resources it occupies and reads the summed
// load per resource. Only this class's own mutex is taken, so it is safe to
// call while holding a pool lock (lock order: pool -> tracker; the tracker
// never calls back out).
// -----------------------------------------------------------------------------

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "qai_forge/execution/ExecutionPlan.h"

namespace scheduler {

class HtpLoadTracker {
public:
    using Clock = std::chrono::steady_clock;

    struct ReplicaLoad {
        qai_forge::execution::RuntimeId id;
        uint32_t load = 0;  // queued + running jobs
    };

    // Records the resources a replica occupies. Overwrites a previous binding
    // for the same RuntimeId (replica ids are reused after eviction).
    void bind(const qai_forge::execution::RuntimeId& id,
              std::vector<std::string> resources) {
        std::lock_guard<std::mutex> lock(mutex_);
        bound_[id] = std::move(resources);
    }

    // Replaces all loads published by `source` (one source per pool).
    // Replicas absent from `loads` count as zero load.
    void publish(const std::string& source, std::vector<ReplicaLoad> loads) {
        std::lock_guard<std::mutex> lock(mutex_);
        published_[source] = std::move(loads);
    }

    // Summed published load of replicas bound to `resource`.
    uint32_t load(const std::string& resource) const {
        std::lock_guard<std::mutex> lock(mutex_);
        uint32_t total = 0;
        for (const auto& entry : published_) {
            for (const ReplicaLoad& replica : entry.second) {
                const auto it = bound_.find(replica.id);
                if (it == bound_.end()) continue;
                if (std::find(it->second.begin(), it->second.end(), resource) !=
                    it->second.end()) {
                    total += replica.load;
                }
            }
        }
        return total;
    }

    // Resident replicas of `model_id` bound to `resource`. Counts only
    // replicas in the latest published sets, so evicted ones drop out.
    size_t replicasOn(const std::string& model_id, const std::string& resource) const {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t count = 0;
        for (const auto& entry : published_) {
            for (const ReplicaLoad& replica : entry.second) {
                if (replica.id.model_id != model_id) continue;
                const auto it = bound_.find(replica.id);
                if (it != bound_.end() &&
                    std::find(it->second.begin(), it->second.end(), resource) !=
                        it->second.end()) {
                    ++count;
                }
            }
        }
        return count;
    }

    // Marks `resource` as having just failed a load, for `cooldown`.
    void noteFailure(const std::string& resource,
                     std::chrono::milliseconds cooldown,
                     Clock::time_point now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex_);
        failed_until_[resource] = now + cooldown;
    }

    bool inCooldown(const std::string& resource,
                    Clock::time_point now = Clock::now()) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = failed_until_.find(resource);
        return it != failed_until_.end() && now < it->second;
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<qai_forge::execution::RuntimeId,
                       std::vector<std::string>,
                       qai_forge::execution::RuntimeIdHash> bound_;
    std::unordered_map<std::string, std::vector<ReplicaLoad>> published_;
    std::unordered_map<std::string, Clock::time_point> failed_until_;
};

}  // namespace scheduler
