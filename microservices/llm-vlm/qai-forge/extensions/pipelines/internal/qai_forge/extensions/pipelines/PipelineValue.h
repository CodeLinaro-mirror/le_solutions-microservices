// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineValue — internal tagged value flowing along a compiled pipeline
// graph's edges during execution.
//
// Not part of the public API — PipelineResponse (public, PipelineDTOs.h)
// is built from the root scope's final PipelineValue map once execution
// completes.
//
// Ownership rules:
//   - Json values are owned by the pipeline execution scope.
//   - Tensor values are owned OutputTensor instances. A transform-produced
//     tensor that is merely a borrowed view into the plugin's internal
//     buffer (postproc_abi::ITransform's contract) MUST be copied into an
//     owned OutputTensor before being stored here — see
//     PipelineTransformResolver.h's contract — so that a later call into
//     the same transform instance can never invalidate a value already
//     sitting on an edge.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/dto/TensorDTOs.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <variant>

namespace qai_forge::pipelines::internal {

enum class PipelineValueKind {
    Json,
    Tensor,
};

class PipelineValue {
public:
    PipelineValue() = default;

    static PipelineValue fromJson(nlohmann::json value) {
        PipelineValue v;
        v.kind_ = PipelineValueKind::Json;
        v.json_ = std::move(value);
        return v;
    }

    static PipelineValue fromTensor(OutputTensor tensor) {
        PipelineValue v;
        v.kind_ = PipelineValueKind::Tensor;
        v.tensor_ = std::move(tensor);
        return v;
    }

    PipelineValueKind kind() const { return kind_; }
    bool isJson() const { return kind_ == PipelineValueKind::Json; }
    bool isTensor() const { return kind_ == PipelineValueKind::Tensor; }

    const nlohmann::json& asJson() const {
        if (kind_ != PipelineValueKind::Json) {
            throw std::runtime_error("PipelineValue: expected JSON value");
        }
        return json_;
    }

    const OutputTensor& asTensor() const {
        if (kind_ != PipelineValueKind::Tensor) {
            throw std::runtime_error("PipelineValue: expected tensor value");
        }
        return tensor_;
    }

private:
    PipelineValueKind kind_ = PipelineValueKind::Json;
    nlohmann::json json_ = nlohmann::json(nullptr);
    OutputTensor tensor_;
};

} // namespace qai_forge::pipelines::internal
