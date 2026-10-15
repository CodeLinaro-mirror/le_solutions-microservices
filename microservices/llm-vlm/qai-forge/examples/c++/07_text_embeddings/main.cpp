// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/QaiForge.h"
#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/managers/ModelConfigManager.h"

#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
qai_forge::EmbeddingRequest buildRequest(const std::string& model_id,
                                         const std::string& text) {
    qai_forge::EmbeddingContentPart part;
    part.type = "text";
    part.text = text;

    qai_forge::EmbeddingInput input;
    input.content.push_back(std::move(part));

    qai_forge::EmbeddingRequest request;
    request.model = model_id;
    request.inputs.push_back(std::move(input));
    request.task = "document";
    return request;
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <model-id> <text>\n";
        return 1;
    }

    try {
        qai_forge::QaiForge& forge = qai_forge::QaiForge::getInstance();
        forge.start();

        auto& models = ModelConfigManager::getInstance();
        models.scanModelBundles();
        if (!models.validateModel(argv[1])) {
            std::cerr << "Model not found: " << argv[1] << "\nAvailable models:\n";
            for (const auto& model : models.getAvailableModels()) {
                std::cerr << "  " << model.id << " (" << model.display_name << ")\n";
            }
            forge.shutdown();
            return 1;
        }

        const auto response = forge.embed(buildRequest(argv[1], argv[2]));
        if (response.data.empty()) {
            throw std::runtime_error(
                "Embedding response did not contain any vectors");
        }

        std::cout << "model: " << response.model << '\n'
                  << "dimensions: "
                  << response.data.front().embedding.size() << '\n'
                  << "prompt tokens: " << response.prompt_tokens << '\n';

        forge.shutdown();
        return 0;
    } catch (const GenAIException& error) {
        std::cerr << "Embedding failed (" << qai_forge::errors::httpStatusFor(error.code)
                  << "): " << error.what() << '\n';
    } catch (const std::exception& error) {
        std::cerr << "Unexpected failure: " << error.what() << '\n';
    }

    return 1;
}
