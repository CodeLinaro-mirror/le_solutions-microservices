// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"

#include <string>
#include <vector>

// ─────────────────────────────────────────────────────────────────────────────
// ImsdkCapsParser — parses IModule::Caps()'s JSON string into our own
// TensorExpectation layout shape, so IMSDK modules plug into
// PostprocessRegistry::matchLayout() unchanged.
//
// Caps JSON shape (see IMSDK's gst_ml_module_parse_capabilities):
//   { "type": "object-detection", "tensors": [
//       { "format": ["UINT8","FP32"], "dimensions": [[1,60,80,1], ...] }
//   ]}
// Each "dimensions" array entry is one layout variant for that tensor
// position; "format" lists acceptable dtypes for that tensor across all
// variants.
// ─────────────────────────────────────────────────────────────────────────────
namespace imsdk_bridge {

struct ParsedCaps {
    std::string type;  // e.g. "object-detection", "pose-estimation"
    std::vector<std::vector<TensorExpectation>> layouts;
};

// Returns type == "" on parse failure (caller logs and skips the module).
ParsedCaps parseCaps(const std::string& caps_json);

}  // namespace imsdk_bridge
