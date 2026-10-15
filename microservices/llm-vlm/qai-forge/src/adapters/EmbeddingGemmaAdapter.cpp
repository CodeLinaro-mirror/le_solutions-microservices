// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/adapters/EmbeddingGemmaAdapter.h"

#include <algorithm>
#include <cctype>

namespace {

std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    return value;
}

}  // namespace

std::string EmbeddingGemmaAdapter::formatEmbeddingInstruction(
    const std::string& text,
    const std::string& task) const {
    const std::string normalized = lowercase(task);

    if (normalized.empty() || normalized == "query" ||
        normalized == "search_query" || normalized == "retrieval_query") {
        return "task: search result | query: " + text;
    }

    if (normalized == "document" || normalized == "passage" ||
        normalized == "search_document" ||
        normalized == "retrieval_document") {
        return "title: none | text: " + text;
    }

    return "task: " + task + " | query: " + text;
}
