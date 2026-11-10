// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// PipelineSpecJson — JSON (de)serialization for PipelineSpec/PipelineInputs/
// PipelineResponse.
//
// This is purely a syntax-level parser: it builds a PipelineSpec tree from a
// JSON document (or throws PipelineSpecError on structurally malformed
// input), but performs NO dependency extraction, edge-visibility checking,
// or topological sorting — that is PipelineGraphBuilder's job (internal/).
// Keeping parsing and compilation separate means a syntactically valid but
// semantically invalid spec (e.g. referencing an unknown edge) fails at
// PipelineGraphBuilder::build() time with a precise error, not here.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/extensions/pipelines/PipelineDTOs.h"

#include <nlohmann/json.hpp>

#include <string>

namespace qai_forge::pipelines {

// Example JSON shape (see PipelineDTOs.h for full stage semantics):
//
// {
//   "name": "detect_and_crop",
//   "inputs": ["image"],
//   "stages": [
//     { "id": "detect", "kind": "model",
//       "model": { "model": "yolov8", "inputs": { "pixel_values": "image" } },
//       "outputs": ["detections_raw"] },
//     { "id": "decode", "kind": "transform",
//       "transform": { "transform": "postprocess-yolov8",
//                       "inputs": { "raw": "detections_raw" } },
//       "outputs": ["detections_json"] }
//   ],
//   "outputs": ["detections_json"]
// }
class PipelineSpecJson {
public:
    // Throws PipelineSpecError on malformed/incomplete JSON (missing
    // required fields, unknown "kind", wrong value types, etc).
    static PipelineSpec parse(const nlohmann::json& doc);
    static PipelineSpec parse(const std::string& text);

    static nlohmann::json toJson(const PipelineSpec& spec);

    // PipelineInputs/PipelineResponse (de)serialization — splits each named
    // edge into either the JSON map or the tensor map based on the wire
    // representation (tensor edges are KFServing-v2-shaped {datatype, shape,
    // data} objects; everything else is treated as a plain JSON value).
    static PipelineInputs parseInputs(const nlohmann::json& doc);
    static nlohmann::json toJson(const PipelineResponse& response);
};

} // namespace qai_forge::pipelines
