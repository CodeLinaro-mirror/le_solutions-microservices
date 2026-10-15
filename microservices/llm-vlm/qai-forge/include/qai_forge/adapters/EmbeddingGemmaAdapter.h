// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/adapters/DefaultAdapter.h"

/**
 * EmbeddingGemma instruction adapter.
 *
 * EmbeddingGemma expects a task description and a content label before the
 * input text. Query and document aliases are mapped to the model's retrieval
 * prompts; an explicit non-empty task string is otherwise used verbatim.
 */
class EmbeddingGemmaAdapter final : public DefaultAdapter {
public:
    std::string formatEmbeddingInstruction(
        const std::string& text,
        const std::string& task) const override;

    std::string adapterName() const override {
        return "EmbeddingGemmaAdapter";
    }

    bool supportsToolCalling() const override {
        return false;
    }
};
