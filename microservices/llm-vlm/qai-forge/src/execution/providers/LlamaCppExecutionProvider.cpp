// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/execution/providers/LlamaCppExecutionProvider.h"

#include "qai_forge/execution/LlamaCppLaunchOptions.h"

#include <algorithm>
#include <unistd.h>

namespace qai_forge {
namespace execution {

namespace {

std::string detectRawHexagonDevicesSelector() {
    static const char* kCdspNodes[] = {
        "/dev/fastrpc-cdsp", "/dev/fastrpc-cdsp1",
    };
    std::string selector;
    for (size_t i = 0; i < sizeof(kCdspNodes) / sizeof(kCdspNodes[0]); ++i) {
        if (::access(kCdspNodes[i], F_OK) == 0) {
            if (!selector.empty()) selector += ",";
            selector += "HTP" + std::to_string(i);
        }
    }
    return selector;
}

}  // namespace

ProviderCapabilities LlamaCppExecutionProvider::capabilities() const {
    ProviderCapabilities caps;
    caps.enumerates_physical_targets = false;
    caps.supports_exact_binding = true;
    caps.supports_runtime_preference = false;
    caps.supports_fallback = false;
    caps.supports_multi_target = true;
    caps.reports_effective_target = true;
    caps.requires_process_isolation = true;
    return caps;
}

ExecutionPlan LlamaCppExecutionProvider::defaultPlan(
    const std::string& /*model_id*/,
    const resources::TopologyRegistry& topology) const {
    ExecutionPlan plan;
    plan.provider = "llamacpp";

    ComponentPlacement component;
    component.role = ComponentRole::MainGraph;
    component.target.provider = "llamacpp";

    // Enumerate every HTP the topology knows about into one combined
    // LogicalEndpoint selector. Unlike qnn (one model <-> one physical HTP),
    // llama.cpp's ggml-hexagon backend addresses multiple HTPs in a single
    // process via a comma-joined GGML_HEXAGON_DEVICES selector, so this is
    // one component with every discovered endpoint rather than one
    // candidate plan per HTP.
    std::vector<std::string> endpoints;
    std::vector<const resources::ResourceNode*> htp_nodes;
    for (const auto* node : topology.byKind(resources::ResourceKind::Htp)) {
        if (!node) continue;
        const auto native_id = node->native_ids.find("llamacpp");
        if (native_id == node->native_ids.end() || native_id->second.empty()) {
            continue;
        }
        endpoints.push_back(native_id->second);
        htp_nodes.push_back(node);
    }

    if (endpoints.empty()) {
        // Unknown/unprobed topology - the component stays BackendAutomatic
        // (no claim on any specific HTP resource, since the topology has
        // none to claim), but we still try the raw /dev/fastrpc-cdsp* probe
        // as a last resort and thread it through via native_options so
        // toInitOptions() can still send a best-effort hexagon_devices hint.
        component.target.semantics = TargetSemantics::BackendAutomatic;
        component.target.discovery_mode = DiscoveryMode::BackendManaged;
        component.target.binding_strength = BindingStrength::Automatic;

        const std::string raw_probe = detectRawHexagonDevicesSelector();
        if (!raw_probe.empty()) {
            plan.native_options["hexagon_devices_fallback"] = raw_probe;
        }
    } else {
        std::string selector;
        for (size_t i = 0; i < endpoints.size(); ++i) {
            if (i != 0) selector += ",";
            selector += endpoints[i];
        }
        component.target.target_id = selector;
        component.target.semantics = TargetSemantics::LogicalEndpoint;
        component.target.discovery_mode = DiscoveryMode::Enumerated;
        component.target.binding_strength = BindingStrength::Exact;

        // Dedup claims so two HTPs sharing a parent cdsp node don't double
        // count toward ResourceManager's shared-claim accounting.
        std::vector<resources::ResourceId> claimed;
        auto pushClaimOnce = [&](const resources::ResourceId& id) {
            if (std::find(claimed.begin(), claimed.end(), id) != claimed.end()) {
                return;
            }
            component.claims.push_back(
                {id, 1, ClaimRequirement::Required, ResourceClaimMode::Shared});
            claimed.push_back(id);
        };
        for (const auto* node : htp_nodes) {
            pushClaimOnce(node->id);
            if (node->parent.has_value()) pushClaimOnce(node->parent.value());
        }
    }

    plan.components.push_back(std::move(component));
    return plan;
}

nlohmann::ordered_json LlamaCppExecutionProvider::toInitOptions(
    const ExecutionPlan& plan) const {
    return LlamaCppLaunchOptions::toInitOptions(plan);
}

}  // namespace execution
}  // namespace qai_forge

