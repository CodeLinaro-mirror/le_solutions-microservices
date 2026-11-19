// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/IRequestRoutingPolicy.h"

#include <cstdlib>

namespace scheduler {

namespace {

bool canAcceptDispatch(RuntimeCandidateState state) {
    return state == RuntimeCandidateState::Idle ||
           state == RuntimeCandidateState::Running;
}

// Lower is better: Idle preferred over Running when queue depths tie.
int statePriority(RuntimeCandidateState state) {
    switch (state) {
        case RuntimeCandidateState::Idle:
            return 0;
        case RuntimeCandidateState::Running:
            return 1;
        default:
            return 2;
    }
}

// Shared tiebreak: least queue depth, then Idle over Running, then
// lowest replica_id. Used by both LeastQueueDepthRoutingPolicy and the
// priority-aware policies below once their priority filter narrows
// candidates down.
const RuntimeCandidate* pickLeastQueueDepth(
    const std::vector<RuntimeCandidate>& candidates,
    bool (*accepts)(const RuntimeCandidate&)) {
    const RuntimeCandidate* best = nullptr;
    for (const RuntimeCandidate& candidate : candidates) {
        if (!accepts(candidate)) {
            continue;
        }
        if (!best) {
            best = &candidate;
            continue;
        }
        if (candidate.queue_depth != best->queue_depth) {
            if (candidate.queue_depth < best->queue_depth) {
                best = &candidate;
            }
            continue;
        }
        if (statePriority(candidate.state) != statePriority(best->state)) {
            if (statePriority(candidate.state) < statePriority(best->state)) {
                best = &candidate;
            }
            continue;
        }
        if (candidate.runtime_id.replica_id < best->runtime_id.replica_id) {
            best = &candidate;
        }
    }
    return best;
}

bool acceptsAny(const RuntimeCandidate& candidate) {
    return canAcceptDispatch(candidate.state) && candidate.healthy;
}

// Signed distance between two priority tiers for closest-match ranking.
int priorityDistance(qai_forge::RuntimePriority a, qai_forge::RuntimePriority b) {
    return std::abs(static_cast<int>(a) - static_cast<int>(b));
}

} // namespace

std::optional<qai_forge::execution::RuntimeId>
LeastQueueDepthRoutingPolicy::choose(
    const std::vector<RuntimeCandidate>& candidates) const {
    const RuntimeCandidate* best = pickLeastQueueDepth(candidates, acceptsAny);
    if (!best) {
        return std::nullopt;
    }
    return best->runtime_id;
}

PriorityAwareRoutingPolicy::PriorityAwareRoutingPolicy(
    qai_forge::RuntimePriority requested_priority)
    : requested_priority_(requested_priority) {}

std::optional<qai_forge::execution::RuntimeId>
PriorityAwareRoutingPolicy::choose(
    const std::vector<RuntimeCandidate>& candidates) const {
    std::vector<RuntimeCandidate> exact_match;
    for (const RuntimeCandidate& candidate : candidates) {
        if (acceptsAny(candidate) &&
            candidate.native_priority == requested_priority_) {
            exact_match.push_back(candidate);
        }
    }
    const RuntimeCandidate* best = pickLeastQueueDepth(exact_match, acceptsAny);
    if (!best) {
        return std::nullopt;
    }
    return best->runtime_id;
}

ClosestPriorityRoutingPolicy::ClosestPriorityRoutingPolicy(
    qai_forge::RuntimePriority requested_priority)
    : requested_priority_(requested_priority) {}

std::optional<qai_forge::execution::RuntimeId>
ClosestPriorityRoutingPolicy::choose(
    const std::vector<RuntimeCandidate>& candidates) const {
    const RuntimeCandidate* best = nullptr;
    int best_distance = -1;

    for (const RuntimeCandidate& candidate : candidates) {
        if (!acceptsAny(candidate)) {
            continue;
        }
        const int distance = priorityDistance(candidate.native_priority,
                                              requested_priority_);
        if (!best) {
            best = &candidate;
            best_distance = distance;
            continue;
        }
        if (distance != best_distance) {
            if (distance < best_distance) {
                best = &candidate;
                best_distance = distance;
            }
            continue;
        }
        // Tie on distance: prefer the higher-priority replica — never
        // silently downgrade when an equally-close higher tier exists.
        if (candidate.native_priority != best->native_priority) {
            if (static_cast<int>(candidate.native_priority) >
                static_cast<int>(best->native_priority)) {
                best = &candidate;
            }
            continue;
        }
        if (candidate.queue_depth != best->queue_depth) {
            if (candidate.queue_depth < best->queue_depth) {
                best = &candidate;
            }
            continue;
        }
        if (statePriority(candidate.state) != statePriority(best->state)) {
            if (statePriority(candidate.state) < statePriority(best->state)) {
                best = &candidate;
            }
            continue;
        }
        if (candidate.runtime_id.replica_id < best->runtime_id.replica_id) {
            best = &candidate;
        }
    }

    if (!best) {
        return std::nullopt;
    }
    return best->runtime_id;
}

} // namespace scheduler
