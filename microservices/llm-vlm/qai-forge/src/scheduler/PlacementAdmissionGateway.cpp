// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/scheduler/PlacementAdmissionGateway.h"

#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/resources/QnnTopologyProbe.h"
#include "qai_forge/resources/StandardTopologies.h"
#include "qai_forge/utils/Logger.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace scheduler {

namespace {

std::shared_ptr<const qai_forge::resources::TopologyRegistry> requireTopology(
    std::shared_ptr<const qai_forge::resources::TopologyRegistry> topology) {
    if (!topology) {
        throw std::invalid_argument(
            "PlacementAdmissionGateway requires a topology registry");
    }
    return topology;
}

std::shared_ptr<const qai_forge::resources::TopologyRegistry>
topologyFromEnvironment() {
    const char* platform = std::getenv("QAI_FORGE_PLATFORM");
    const std::string requested = platform ? platform : "";

    std::unique_ptr<qai_forge::resources::TopologyRegistry> registry;
    if (requested == "iq9" || requested == "IQ9" ||
        requested == "IQ9-QCS9075") {
        registry = qai_forge::resources::TopologyRegistry::create(
            qai_forge::resources::makeIQ9Topology());
    } else if (requested == "ventunoq" || requested == "VentunoQ") {
        registry = qai_forge::resources::TopologyRegistry::create(
            qai_forge::resources::makeVentunoQTopology());
    } else {
        const char* backend_lib = std::getenv("QNN_BACKEND_LIB");
        if (backend_lib && backend_lib[0] != '\0') {
            const auto probe =
                qai_forge::resources::QnnTopologyProbe::probe(backend_lib);
            if (probe.succeeded && !probe.topology.nodes.empty()) {
                registry = qai_forge::resources::TopologyRegistry::create(
                    probe.topology);
            }
        }

        if (!registry) {
            registry = qai_forge::resources::TopologyRegistry::createUnknown();
        }
    }

    return std::shared_ptr<const qai_forge::resources::TopologyRegistry>(
        std::move(registry));
}

std::string providerForModel(const std::string& model_id) {
    const std::string runtime =
        ModelConfigManager::getInstance().getRuntime(model_id);

    if (runtime == "qnn" || runtime == "qnn_context_binary") {
        return "qnn";
    }
    if (runtime == "snpe" || runtime == "snpe_dlc" ||
        runtime == "qnn_dlc") {
        return "snpe";
    }
    if (runtime == "litert" || runtime == "tflite") {
        return "litert";
    }
    if (runtime == "litert_lm") {
        return "litert_lm";
    }
    if (runtime == "embeddingllamacpp") {
        return "embeddingllamacpp";
    }
    if (runtime == "llamacpp") {
        const auto config =
            ModelConfigManager::getInstance().getModelConfig(model_id);
        return config && config->model_type == "embedding"
            ? "embeddingllamacpp" : "llamacpp";
    }

    return "genie";
}

uint32_t sharedUsersFor(
    const qai_forge::resources::ResourceSnapshot& snapshot,
    const qai_forge::resources::ResourceId& resource) {
    for (const auto& entry : snapshot.resources) {
        if (entry.resource == resource) {
            return entry.shared_users;
        }
    }
    return 0;
}

}  // namespace

std::shared_ptr<PlacementAdmissionGateway>
PlacementAdmissionGateway::createDefault() {
    auto topology = topologyFromEnvironment();
    return std::make_shared<PlacementAdmissionGateway>(
        std::move(topology),
        qai_forge::execution::ExecutionProviderRegistry::createDefault());
}

PlacementAdmissionGateway::PlacementAdmissionGateway(
    std::shared_ptr<const qai_forge::resources::TopologyRegistry> topology,
    qai_forge::execution::ExecutionProviderRegistry providers)
    : topology_(requireTopology(std::move(topology))),
      providers_(providers),
      resource_manager_(
          std::make_shared<qai_forge::resources::ResourceManager>(topology_)),
      resolver_(topology_, std::move(providers)) {}

size_t PlacementAdmissionGateway::htpCount() const {
    return topology_->byKind(qai_forge::resources::ResourceKind::Htp).size();
}

size_t PlacementAdmissionGateway::resolveMaxReplicas(
    size_t configured, bool auto_replicas, size_t max_replicas_per_htp) const {
    const size_t htps = htpCount();
    if (auto_replicas) {
        if (htps == 0) {
            LOG_WARN("[PlacementAdmissionGateway] MAX_REPLICAS_PER_MODEL=auto "
                     "but the topology has no HTPs — using 1");
            return 1;
        }
        const size_t resolved = htps * std::max<size_t>(max_replicas_per_htp, 1);
        LOG_INFO("[PlacementAdmissionGateway] MAX_REPLICAS_PER_MODEL=auto -> "
                 << resolved << " (" << htps << " HTPs x "
                 << std::max<size_t>(max_replicas_per_htp, 1) << ")");
        return resolved;
    }
    if (configured > 1 && htps == 0) {
        LOG_WARN("[PlacementAdmissionGateway] MAX_REPLICAS_PER_MODEL="
                 << configured << " but the topology is unknown; replicas "
                 "will not be balanced across HTPs. Set QAI_FORGE_PLATFORM "
                 "or QNN_BACKEND_LIB.");
    }
    return configured;
}

bool PlacementAdmissionGateway::hasRoomTarget(
    const std::string& model_id, size_t max_replicas_per_htp) const {
    const auto provider = providerFor(model_id);
    if (!provider || !provider->capabilities().enumerates_physical_targets) {
        return false;
    }
    const auto candidates = provider->candidatePlans(model_id, *topology_);
    if (candidates.size() < 2) {
        return false;
    }
    const size_t per_htp = std::max<size_t>(max_replicas_per_htp, 1);
    for (const auto& plan : candidates) {
        for (const auto& claim : plan.allClaims()) {
            const auto* node = topology_->find(claim.resource);
            if (!node || node->kind != qai_forge::resources::ResourceKind::Htp) {
                continue;
            }
            const std::string& htp = claim.resource.value;
            if (load_tracker_.inCooldown(htp)) {
                continue;
            }
            const size_t hosted = load_tracker_.replicasOn(model_id, htp);
            if (hosted >= per_htp) {
                continue;
            }
            // First replica on an HTP only if it carries no other work;
            // stacking on one this model already uses is fine.
            if (hosted > 0 || load_tracker_.load(htp) == 0) {
                return true;
            }
        }
    }
    return false;
}

void PlacementAdmissionGateway::reportLoadFailure(
    const qai_forge::execution::ExecutionPlan& plan) const {
    constexpr auto kCooldown = std::chrono::seconds(30);
    for (const auto& claim : plan.allClaims()) {
        const auto* node = topology_->find(claim.resource);
        if (node && node->kind == qai_forge::resources::ResourceKind::Htp) {
            load_tracker_.noteFailure(claim.resource.value, kCooldown);
            LOG_WARN("[PlacementAdmissionGateway] Load failed on "
                     << claim.resource.value << " — ranking it last for "
                     << kCooldown.count() << "s");
        }
    }
}

std::shared_ptr<qai_forge::execution::IExecutionProvider>
PlacementAdmissionGateway::providerFor(const std::string& model_id) const {
    return providers_.get(providerForModel(model_id));
}

PlacementAdmissionResult PlacementAdmissionGateway::tryAcquire(
    const qai_forge::execution::RuntimeId& runtime_id,
    const std::string& model_id) const {
    const auto provider = providerFor(model_id);
    if (!provider) {
        PlacementAdmissionResult result;
        result.denial_reason =
            "No execution provider registered for model '" + model_id + "'";
        return result;
    }
    return tryAcquirePlan(
        runtime_id, model_id,
        provider->defaultPlan(model_id, *topology_));
}

PlacementAdmissionResult PlacementAdmissionGateway::tryAcquireAutomatic(
    const qai_forge::execution::RuntimeId& runtime_id,
    const std::string& model_id) const {
    PlacementAdmissionResult result;
    if (runtime_id.model_id.empty() || model_id.empty() ||
        runtime_id.model_id != model_id) {
        result.denial_reason =
            "Automatic placement requires matching non-empty runtime and model IDs";
        return result;
    }

    const auto provider = providerFor(model_id);
    if (!provider) {
        result.denial_reason =
            "No execution provider registered for model '" + model_id + "'";
        return result;
    }

    // Providers without physical-target enumeration (snpe/litert/litert_lm)
    // return their single defaultPlan() from candidatePlans() — handled
    // uniformly below rather than requiring a special case here.
    std::vector<qai_forge::execution::ExecutionPlan> candidates =
        provider->candidatePlans(model_id, *topology_);

    if (candidates.empty()) {
        result.denial_reason =
            "Automatic " + provider->id() +
            " placement produced no candidates";
        return result;
    }

    // Rank candidates, best first: plans with a physical claim (automatic
    // plans carry no load signal and go last), then HTPs that did not just
    // fail a load, then least busy (queued + running work), then fewest
    // resident replicas. Ties keep topology order (stable sort).
    const auto snapshot = resource_manager_->snapshot();
    using Score = std::tuple<int, int, uint32_t, uint32_t>;
    std::vector<Score> scores;
    scores.reserve(candidates.size());
    for (const auto& plan : candidates) {
        uint32_t shared = 0;
        uint32_t busy = 0;
        int recently_failed = 0;
        bool have_resource = false;
        for (const auto& component : plan.components) {
            for (const auto& claim : component.claims) {
                have_resource = true;
                shared += sharedUsersFor(snapshot, claim.resource);
                busy += load_tracker_.load(claim.resource.value);
                if (load_tracker_.inCooldown(claim.resource.value)) {
                    recently_failed = 1;
                }
            }
        }
        scores.emplace_back(have_resource ? 0 : 1, recently_failed, busy, shared);
    }
    std::vector<size_t> order(candidates.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t lhs, size_t rhs) { return scores[lhs] < scores[rhs]; });

    std::string last_denial;
    for (const size_t index : order) {
        const auto& candidate = candidates[index];
        PlacementAdmissionResult candidate_result =
            tryAcquirePlan(runtime_id, model_id, candidate);
        if (candidate_result.granted) {
            return candidate_result;
        }
        last_denial = candidate_result.denial_reason;
    }

    result.denial_reason =
        "Automatic " + provider->id() + " placement could not acquire a candidate";
    if (!last_denial.empty()) {
        result.denial_reason += ": " + last_denial;
    }
    return result;
}

PlacementAdmissionResult PlacementAdmissionGateway::tryAcquirePlan(
    const qai_forge::execution::RuntimeId& runtime_id,
    const std::string& model_id,
    const qai_forge::execution::ExecutionPlan& plan) const {
    PlacementAdmissionResult result;
    if (runtime_id.model_id.empty() || model_id.empty() ||
        runtime_id.model_id != model_id) {
        result.denial_reason =
            "Placement admission requires matching non-empty runtime and model IDs";
        return result;
    }

    const auto validation = resolver_.resolve(plan);
    if (!validation.valid) {
        result.denial_reason = validation.error;
        return result;
    }

    auto lease_result =
        resource_manager_->tryAcquire(runtime_id,
                                      validation.normalized_plan.allClaims());
    if (!lease_result.granted) {
        result.denial_reason = lease_result.denial_reason;
        return result;
    }

    std::vector<std::string> occupied;
    for (const auto& claim : validation.normalized_plan.allClaims()) {
        occupied.push_back(claim.resource.value);
    }
    load_tracker_.bind(runtime_id, std::move(occupied));

    result.granted = true;
    result.reservation = PlacementReservation(
        validation.normalized_plan, std::move(lease_result.lease));
    return result;
}

}  // namespace scheduler
