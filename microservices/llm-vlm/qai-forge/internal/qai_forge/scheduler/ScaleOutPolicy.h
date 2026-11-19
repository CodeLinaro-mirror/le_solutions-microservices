// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// ScaleOutPolicy - decides when a pool should add a replica proactively.
//
// A replica is added when the replica a request is routed to has no free slot,
// the model has room for another replica, none is already warming up, and an
// HTP can take another replica. The request itself still goes to the existing replica;
// the new one only serves traffic once it has loaded.
// -----------------------------------------------------------------------------

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>

#include "qai_forge/scheduler/IRequestRoutingPolicy.h"

namespace scheduler {

// True when the replica has no free slot. Replicas that do not report
// capacity (max_concurrent == 0) are never treated as saturated.
inline bool isSaturated(const RuntimeCandidate& c) {
    return c.max_concurrent > 0 && c.available_capacity == 0;
}

struct ScaleOutInput {
    // Replica this request is routed to (null if none).
    const RuntimeCandidate* best = nullptr;
    size_t replicas = 0;       // resident replicas of this model
    size_t max_replicas = 1;
    bool replica_warming = false;  // a scaled-out replica is still loading
    std::chrono::steady_clock::time_point now{};
    std::chrono::steady_clock::time_point last_scale_out{};
    std::chrono::milliseconds cooldown{0};
    // Evaluated last, only when every cheap check has passed.
    std::function<bool()> target_available;
    std::function<bool()> capacity_available;
};

inline bool shouldScaleOut(const ScaleOutInput& in) {
    if (!in.best || !isSaturated(*in.best)) return false;
    if (in.replicas >= in.max_replicas) return false;
    if (in.replica_warming) return false;
    if (in.now - in.last_scale_out < in.cooldown) return false;
    if (!in.target_available || !in.target_available()) return false;
    return in.capacity_available && in.capacity_available();
}

}  // namespace scheduler
