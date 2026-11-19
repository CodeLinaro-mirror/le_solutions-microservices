// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/EvictionPolicy.h"

#include <algorithm>
#include <unordered_set>

namespace scheduler {

EvictionPolicyPlan EvictionPolicy::plan(
    const EvictionPolicyInput& input) const {
    EvictionPolicyPlan plan;
    plan.available_memory_mb = input.available_memory_mb;
    plan.memory_headroom_mb = input.config.memory_headroom_mb;

    std::unordered_set<qai_forge::execution::RuntimeId,
                       qai_forge::execution::RuntimeIdHash> planned_runtime_ids;

    auto add_action =
        [&plan, &planned_runtime_ids](
            EvictionPolicyActionType type,
            const qai_forge::execution::RuntimeId& runtime_id) {
            if (runtime_id.model_id.empty() ||
                planned_runtime_ids.count(runtime_id) > 0) {
                return;
            }
            plan.actions.push_back(EvictionPolicyAction{type, runtime_id});
            planned_runtime_ids.insert(runtime_id);
        };

    for (const auto& runtime : input.snapshot.runtimes) {
        if (planned_runtime_ids.count(runtime.runtime_id) > 0) {
            continue;
        }
        if (isIdleTimeoutExpired(runtime, input.config, input.now)) {
            add_action(EvictionPolicyActionType::Drain, runtime.runtime_id);
        }
    }

    std::vector<WaitingCandidate> waiting;
    std::vector<EvictionCandidate> evictable;
    std::vector<EvictionCandidate> fairness_evictable;
    long eventual_reclaimable_mb = 0;

    for (const auto& runtime : input.snapshot.runtimes) {
        const long model_memory_mb = modelMemoryMb(input, runtime.model_id);

        if (runtime.active_reserved && isActiveReservedState(runtime.state)) {
            eventual_reclaimable_mb += model_memory_mb;
        }

        if (isColdWaitingState(runtime.state) &&
            !runtime.active_reserved &&
            runtime.candidate.has_work) {
            waiting.push_back(WaitingCandidate{
                &runtime,
                model_memory_mb,
                model_memory_mb + input.config.memory_headroom_mb,
            });
        }

        if (planned_runtime_ids.count(runtime.runtime_id) == 0 &&
            isEvictableIdleRuntime(runtime)) {
            evictable.push_back(EvictionCandidate{&runtime, model_memory_mb});
        } else if (planned_runtime_ids.count(runtime.runtime_id) == 0 &&
                   isFairnessDrainCandidate(runtime)) {
            fairness_evictable.push_back(
                EvictionCandidate{&runtime, model_memory_mb});
        }
    }

    std::sort(waiting.begin(), waiting.end(), waitingLess);
    std::sort(evictable.begin(), evictable.end(), victimLess);
    std::sort(fairness_evictable.begin(),
              fairness_evictable.end(),
              victimLess);

    if (input.config.max_active_models == 0) {
        for (const WaitingCandidate& candidate : waiting) {
            add_action(EvictionPolicyActionType::Reject,
                       candidate.runtime->runtime_id);
        }
        return plan;
    }

    long remaining_available_mb = input.available_memory_mb;
    size_t active_reserved_count = input.snapshot.active_reserved_models;
    std::vector<WaitingCandidate> blocked_candidates;
    bool activated_candidate = false;

    for (const WaitingCandidate& candidate : waiting) {
        if (!candidate.runtime) {
            continue;
        }

        if (input.available_memory_mb + eventual_reclaimable_mb <
            candidate.required_memory_mb) {
            add_action(EvictionPolicyActionType::Reject,
                       candidate.runtime->runtime_id);
            continue;
        }

        if (active_reserved_count + 1 <= input.config.max_active_models &&
            remaining_available_mb >= candidate.required_memory_mb) {
            add_action(EvictionPolicyActionType::Activate,
                       candidate.runtime->runtime_id);
            remaining_available_mb -= candidate.required_memory_mb;
            ++active_reserved_count;
            activated_candidate = true;
            continue;
        }

        blocked_candidates.push_back(candidate);
    }

    // Activating a runtime publishes a new state and wakes the pool. Replan
    // eviction from that fresh snapshot instead of mixing load and reclaim
    // decisions based on stale capacity.
    if (activated_candidate || blocked_candidates.empty()) {
        return plan;
    }

    // No cold model currently fits. Plan eviction only for the highest-priority
    // blocked candidate; once reclaim completes, every waiting model is checked
    // again for immediate admission before another eviction is requested.
    const WaitingCandidate& candidate = blocked_candidates.front();

    const size_t count_evictions_needed =
        active_reserved_count + 1 > input.config.max_active_models
            ? active_reserved_count + 1 - input.config.max_active_models
            : 0;
    const long memory_needed_mb =
        remaining_available_mb < candidate.required_memory_mb
            ? candidate.required_memory_mb - remaining_available_mb
            : 0;

    size_t planned_eviction_count = 0;
    long planned_freed_mb = 0;
    std::vector<qai_forge::execution::RuntimeId> victims_for_candidate;

    for (const EvictionCandidate& victim : evictable) {
        if (!victim.runtime ||
            planned_runtime_ids.count(victim.runtime->runtime_id) > 0) {
            continue;
        }

        victims_for_candidate.push_back(victim.runtime->runtime_id);
        planned_freed_mb += victim.model_memory_mb;
        ++planned_eviction_count;

        if (planned_eviction_count >= count_evictions_needed &&
            planned_freed_mb >= memory_needed_mb) {
            break;
        }
    }

    if ((planned_eviction_count < count_evictions_needed ||
         planned_freed_mb < memory_needed_mb) &&
        hasWaitedPastColdModelFairnessWait(
            candidate,
            input.now,
            input.config.cold_model_fairness_wait)) {
        for (const EvictionCandidate& victim : fairness_evictable) {
            if (!victim.runtime ||
                planned_runtime_ids.count(victim.runtime->runtime_id) > 0) {
                continue;
            }

            victims_for_candidate.push_back(victim.runtime->runtime_id);
            planned_freed_mb += victim.model_memory_mb;
            ++planned_eviction_count;

            if (planned_eviction_count >= count_evictions_needed &&
                planned_freed_mb >= memory_needed_mb) {
                break;
            }
        }
    }

    if (planned_eviction_count >= count_evictions_needed &&
        planned_freed_mb >= memory_needed_mb) {
        for (const qai_forge::execution::RuntimeId& victim_runtime_id :
             victims_for_candidate) {
            add_action(EvictionPolicyActionType::Drain, victim_runtime_id);
        }
    }

    return plan;
}

bool EvictionPolicy::isActiveReservedState(ModelRuntimeState state) {
    return state == ModelRuntimeState::Loading ||
           state == ModelRuntimeState::Idle ||
           state == ModelRuntimeState::Running ||
           state == ModelRuntimeState::Draining ||
           state == ModelRuntimeState::Evicting;
}

bool EvictionPolicy::isColdWaitingState(ModelRuntimeState state) {
    return state == ModelRuntimeState::NotResident ||
           state == ModelRuntimeState::Failed;
}

bool EvictionPolicy::isIdleTimeoutExpired(
    const ModelPoolRuntimeSnapshot& runtime,
    const EvictionPolicyConfig& config,
    std::chrono::steady_clock::time_point now) {
    const auto idle_limit =
        (runtime.scaled_out && config.extra_replica_idle_timeout.count() > 0)
            ? std::min(config.idle_timeout, config.extra_replica_idle_timeout)
            : config.idle_timeout;
    return config.idle_timeout.count() > 0 &&
           runtime.state == ModelRuntimeState::Idle &&
           runtime.active_reserved &&
           runtime.reservation_count == 0 &&
           !runtime.eviction_requested &&
           !runtime.tool_lease_active &&
           runtime.queue.total() == 0 &&
           runtime.idle_since.has_value() &&
           now - runtime.idle_since.value() >= idle_limit;
}

bool EvictionPolicy::isEvictableIdleRuntime(
    const ModelPoolRuntimeSnapshot& runtime) {
    return runtime.state == ModelRuntimeState::Idle &&
           runtime.active_reserved &&
           runtime.reservation_count == 0 &&
           !runtime.eviction_requested &&
           !runtime.tool_lease_active &&
           runtime.queue.total() == 0;
}

bool EvictionPolicy::isFairnessDrainCandidate(
    const ModelPoolRuntimeSnapshot& runtime) {
    return runtime.active_reserved &&
           runtime.reservation_count == 0 &&
           !runtime.eviction_requested &&
           !runtime.tool_lease_active &&
           (runtime.state == ModelRuntimeState::Idle ||
            runtime.state == ModelRuntimeState::Running);
}

bool EvictionPolicy::hasWaitedPastColdModelFairnessWait(
    const WaitingCandidate& candidate,
    std::chrono::steady_clock::time_point now,
    std::chrono::milliseconds fairness_wait) {
    return candidate.runtime &&
           candidate.runtime->candidate.has_work &&
           fairness_wait.count() > 0 &&
           now - candidate.runtime->candidate.created_at >= fairness_wait;
}

long EvictionPolicy::modelMemoryMb(
    const EvictionPolicyInput& input,
    const std::string& model_id) {
    auto it = input.model_memory_mb.find(model_id);
    if (it == input.model_memory_mb.end() || it->second <= 0) {
        return 4096;
    }
    return it->second;
}

bool EvictionPolicy::waitingLess(
    const WaitingCandidate& lhs,
    const WaitingCandidate& rhs) {
    if (!lhs.runtime) {
        return false;
    }
    if (!rhs.runtime) {
        return true;
    }

    if (queueCandidateLess(lhs.runtime->candidate, rhs.runtime->candidate)) {
        return true;
    }
    if (queueCandidateLess(rhs.runtime->candidate, lhs.runtime->candidate)) {
        return false;
    }
    return lhs.runtime->runtime_id.key() < rhs.runtime->runtime_id.key();
}

int EvictionPolicy::priorityEvictionRank(qai_forge::RuntimePriority priority) {
    // Lower rank = evicted first. LOW/NORMAL replicas are preferred
    // eviction victims over HIGH/CRITICAL ones when otherwise tied on
    // idle duration (plan section 7).
    switch (priority) {
        case qai_forge::RuntimePriority::LOW:      return 0;
        case qai_forge::RuntimePriority::NORMAL:   return 1;
        case qai_forge::RuntimePriority::HIGH:     return 2;
        case qai_forge::RuntimePriority::CRITICAL: return 3;
    }
    return 1;
}

bool EvictionPolicy::victimLess(
    const EvictionCandidate& lhs,
    const EvictionCandidate& rhs) {
    if (!lhs.runtime) {
        return false;
    }
    if (!rhs.runtime) {
        return true;
    }

    if (lhs.runtime->last_used_at != rhs.runtime->last_used_at) {
        return lhs.runtime->last_used_at < rhs.runtime->last_used_at;
    }

    // Secondary signal: on an idle-time tie, prefer evicting the
    // lower-priority replica first — avoids reclaiming the sole HIGH/
    // CRITICAL replica when an equally-idle LOW/NORMAL one exists.
    const int lhs_rank = priorityEvictionRank(lhs.runtime->native_priority);
    const int rhs_rank = priorityEvictionRank(rhs.runtime->native_priority);
    if (lhs_rank != rhs_rank) {
        return lhs_rank < rhs_rank;
    }

    return lhs.runtime->runtime_id.key() < rhs.runtime->runtime_id.key();
}

bool EvictionPolicy::queueCandidateLess(
    const QueueAdmissionCandidate& lhs,
    const QueueAdmissionCandidate& rhs) {
    if (!lhs.has_work) {
        return false;
    }
    if (!rhs.has_work) {
        return true;
    }

    if (lhs.priority != rhs.priority) {
        return static_cast<int>(lhs.priority) < static_cast<int>(rhs.priority);
    }

    if (lhs.created_at != rhs.created_at) {
        return lhs.created_at < rhs.created_at;
    }

    return lhs.job_id < rhs.job_id;
}

} // namespace scheduler
