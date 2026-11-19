// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <algorithm>
#include <string>

// ─────────────────────────────────────────────────────────────────────────────
// RuntimePriority — public 4-level priority exposed to API callers.
//
// Baked into a replica at model-load time (not a per-turn override). Each
// backend maps this down to its own native priority primitive; backends
// without one treat it as a no-op.
// ─────────────────────────────────────────────────────────────────────────────

namespace qai_forge {

enum class RuntimePriority { LOW, NORMAL, HIGH, CRITICAL };

inline RuntimePriority runtimePriorityFromString(const std::string& value) {
    std::string lowered = value;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (lowered == "low") return RuntimePriority::LOW;
    if (lowered == "high") return RuntimePriority::HIGH;
    if (lowered == "critical") return RuntimePriority::CRITICAL;
    return RuntimePriority::NORMAL; // default, also covers "normal"/invalid
}

inline const char* runtimePriorityToString(RuntimePriority priority) {
    switch (priority) {
        case RuntimePriority::LOW: return "low";
        case RuntimePriority::HIGH: return "high";
        case RuntimePriority::CRITICAL: return "critical";
        case RuntimePriority::NORMAL: default: return "normal";
    }
}

} // namespace qai_forge
