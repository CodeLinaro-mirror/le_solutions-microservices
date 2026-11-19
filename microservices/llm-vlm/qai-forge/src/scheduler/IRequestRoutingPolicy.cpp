// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/IRequestRoutingPolicy.h"

#include <algorithm>
#include <cstdint>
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

// Capacity not reported (max_concurrent == 0) counts as "has room".
bool hasFreeSlot(const RuntimeCandidate& c) {
    return c.max_concurrent == 0 || c.available_capacity > 0;
}

size_t occupiedSlots(const RuntimeCandidate& c) {
    return c.max_concurrent > c.available_capacity
        ? c.max_concurrent - c.available_capacity
        : 0;
}

// True if `a` is a better target than `b` on load alone: a replica with a
// free slot, then fewer queued jobs, then lower occupancy (busy/slots, so
// load spreads across replicas), then Idle over Running, then lowest
// replica_id.
bool lessLoaded(const RuntimeCandidate& a, const RuntimeCandidate& b) {
    const bool a_free = hasFreeSlot(a);
    const bool b_free = hasFreeSlot(b);
    if (a_free != b_free) {
        return a_free;
    }
    if (a.queue_depth != b.queue_depth) {
        return a.queue_depth < b.queue_depth;
    }
    // Compare occupied_a/max_a < occupied_b/max_b without division.
    const uint64_t a_max = std::max<size_t>(a.max_concurrent, 1);
    const uint64_t b_max = std::max<size_t>(b.max_concurrent, 1);
    const uint64_t a_cross = occupiedSlots(a) * b_max;
    const uint64_t b_cross = occupiedSlots(b) * a_max;
    if (a_cross != b_cross) {
        return a_cross < b_cross;
    }
    if (statePriority(a.state) != statePriority(b.state)) {
        return statePriority(a.state) < statePriority(b.state);
    }
    return a.runtime_id.replica_id < b.runtime_id.replica_id;
}

// Best accepting candidate by lessLoaded(). Used by LeastQueueDepthRoutingPolicy
// and by the priority-aware policies once their priority filter has narrowed
// the candidates.
const RuntimeCandidate* pickLeastLoaded(
    const std::vector<RuntimeCandidate>& candidates,
    bool (*accepts)(const RuntimeCandidate&)) {
    const RuntimeCandidate* best = nullptr;
    for (const RuntimeCandidate& candidate : candidates) {
        if (!accepts(candidate)) {
            continue;
        }
        if (!best || lessLoaded(candidate, *best)) {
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
    const RuntimeCandidate* best = pickLeastLoaded(candidates, acceptsAny);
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
    const RuntimeCandidate* best = pickLeastLoaded(exact_match, acceptsAny);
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
        if (lessLoaded(candidate, *best)) {
            best = &candidate;
        }
    }

    if (!best) {
        return std::nullopt;
    }
    return best->runtime_id;
}

} // namespace scheduler
