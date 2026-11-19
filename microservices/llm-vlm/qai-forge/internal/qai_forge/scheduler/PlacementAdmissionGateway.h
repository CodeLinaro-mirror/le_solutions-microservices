// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/execution/ExecutionPlan.h"
#include "qai_forge/execution/ExecutionPlanResolver.h"
#include "qai_forge/execution/ExecutionProviderRegistry.h"
#include "qai_forge/resources/ResourceManager.h"
#include "qai_forge/resources/TopologyRegistry.h"
#include "qai_forge/scheduler/HtpLoadTracker.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace scheduler {

// Move-only resource admission reservation owned by one resident runtime.
class PlacementAdmissionGateway;

class PlacementReservation {
public:
    PlacementReservation() = default;
    ~PlacementReservation() = default;

    PlacementReservation(const PlacementReservation&) = delete;
    PlacementReservation& operator=(const PlacementReservation&) = delete;
    PlacementReservation(PlacementReservation&&) noexcept = default;
    PlacementReservation& operator=(PlacementReservation&&) noexcept = default;

    explicit operator bool() const noexcept { return lease_.valid(); }
    bool valid() const noexcept { return lease_.valid(); }

    const qai_forge::execution::ExecutionPlan& plan() const noexcept {
        return plan_;
    }

    void release() noexcept { lease_.release(); }

private:
    friend class PlacementAdmissionGateway;

    PlacementReservation(
        qai_forge::execution::ExecutionPlan plan,
        qai_forge::resources::ResourceLease lease)
        : plan_(std::move(plan)), lease_(std::move(lease)) {}

    qai_forge::execution::ExecutionPlan plan_;
    qai_forge::resources::ResourceLease lease_;
};

struct PlacementAdmissionResult {
    bool granted = false;
    std::string denial_reason;
    PlacementReservation reservation;

    PlacementAdmissionResult() = default;
    PlacementAdmissionResult(PlacementAdmissionResult&&) noexcept = default;
    PlacementAdmissionResult& operator=(PlacementAdmissionResult&&) noexcept =
        default;
    PlacementAdmissionResult(const PlacementAdmissionResult&) = delete;
    PlacementAdmissionResult& operator=(const PlacementAdmissionResult&) =
        delete;
};

// Gatekeeps resource admission against the topology/provider registries.
// The granted reservation is transferred to one ModelRuntime or
// PredictiveModelRuntime, which passes the execution plan to its owned
// backend adapter.
//
// Per-provider plan construction (defaultPlan/candidatePlans) is delegated
// to the polymorphic qai_forge::execution::IExecutionProvider implementation
// resolved from providers_ — this class no longer embeds a branchy
// per-provider if/else chain (see qai_forge::execution::providers::*).
class PlacementAdmissionGateway {
public:
    static std::shared_ptr<PlacementAdmissionGateway> createDefault();

    PlacementAdmissionGateway(
        std::shared_ptr<const qai_forge::resources::TopologyRegistry> topology,
        qai_forge::execution::ExecutionProviderRegistry providers);

    PlacementAdmissionResult tryAcquire(
        const qai_forge::execution::RuntimeId& runtime_id,
        const std::string& model_id) const;

    // Selects and acquires a provider-compatible plan internally. Callers
    // do not provide a physical device ID.
    PlacementAdmissionResult tryAcquireAutomatic(
        const qai_forge::execution::RuntimeId& runtime_id,
        const std::string& model_id) const;

    const qai_forge::resources::ResourceManager& resourceManager() const noexcept {
        return *resource_manager_;
    }

    std::shared_ptr<const qai_forge::resources::TopologyRegistry> topology()
        const noexcept {
        return topology_;
    }

    // Number of HTP nodes in the topology (0 when the topology is unknown).
    size_t htpCount() const;

    // Resolves the replica cap: "auto" -> HTP count x max_replicas_per_htp
    // (1 if unknown). Warns when more than one replica is requested but the
    // topology is unknown, since placement cannot balance across HTPs then.
    size_t resolveMaxReplicas(size_t configured, bool auto_replicas,
                              size_t max_replicas_per_htp) const;

    // Pools publish replica load here; placement ranks HTPs by it.
    HtpLoadTracker& loadTracker() const noexcept { return load_tracker_; }

    // True when the model's provider can place on more than one HTP and one
    // can take another replica: no recent load failure, fewer than
    // `max_replicas_per_htp` replicas of this model, and either already
    // hosting this model or carrying no tracked work (a first replica is not
    // co-located with other models' work).
    bool hasRoomTarget(const std::string& model_id, size_t max_replicas_per_htp) const;

    // Call when a backend load failed on `plan`. Its HTPs rank last for a
    // short cooldown (a soft preference; they are still tried if nothing
    // else is left).
    void reportLoadFailure(const qai_forge::execution::ExecutionPlan& plan) const;

private:
    std::shared_ptr<qai_forge::execution::IExecutionProvider> providerFor(
        const std::string& model_id) const;

    PlacementAdmissionResult tryAcquirePlan(
        const qai_forge::execution::RuntimeId& runtime_id,
        const std::string& model_id,
        const qai_forge::execution::ExecutionPlan& plan) const;

    std::shared_ptr<const qai_forge::resources::TopologyRegistry> topology_;
    qai_forge::execution::ExecutionProviderRegistry providers_;
    std::shared_ptr<qai_forge::resources::ResourceManager> resource_manager_;
    qai_forge::execution::ExecutionPlanResolver resolver_;
    mutable HtpLoadTracker load_tracker_;
};

}  // namespace scheduler
