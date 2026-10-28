// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/execution/providers/LlamaCppExecutionProvider.h"

namespace qai_forge {
namespace execution {

// Separate scheduler identity for the embedding lane. Both lanes use the same
// ggml-hexagon endpoints, resource claims and llama.cpp worker INIT options.
class LlamaCppEmbeddingExecutionProvider : public LlamaCppExecutionProvider {
public:
    std::string id() const override { return "embeddingllamacpp"; }
};

}  // namespace execution
}  // namespace qai_forge
