// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/PostprocessConfig.h"
#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"
#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
#include "qai_forge/dto/TensorDTOs.h"

// ─────────────────────────────────────────────────────────────────────────────
// postproc_convert — extension-package-side types <-> postproc_abi types.
//
// Shared by PostprocessPlugin::process() / TransformPlugin::transform()
// (extension package -> ABI, per request) and PostprocessRegistry::loadOne()
// (ABI -> extension package, once per plugin at startup) — kept in one place
// so the TensorDataType <-> postproc_abi::DataType table exists exactly once,
// not duplicated across call sites. Internal-only (not installed as a public
// header) — only PostprocessRegistry.cpp/PostprocessPlugin.cpp/
// TransformPlugin.cpp need it.
// ─────────────────────────────────────────────────────────────────────────────
namespace postproc_convert {

postproc_abi::DataType toAbi(TensorDataType dtype);
TensorDataType fromAbi(postproc_abi::DataType dtype);

// View only — the returned OutputTensor::data points at `t`'s payload (owned
// or itself a view), so it is valid only as long as `t` outlives it.
postproc_abi::OutputTensor toAbi(const OutputTensor& t);

postproc_abi::TensorSpec toAbi(const ModelTensorSpec& spec);
postproc_abi::RequestConfig toAbi(const PostprocessConfig& cfg);

TensorExpectation fromAbi(const postproc_abi::TensorExpectation& expect);
ParameterSchema fromAbi(const postproc_abi::ParameterSchema& param);

}  // namespace postproc_convert
