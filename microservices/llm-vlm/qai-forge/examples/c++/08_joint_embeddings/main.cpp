// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/QaiForge.h"
#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/managers/ModelConfigManager.h"

#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

std::vector<std::uint8_t> readImage(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("Failed to open image: " + path);
    }
    return {
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>()};
}

qai_forge::EmbeddingRequest buildRequest(const std::string& model_id,
                                         const std::string& image_path,
                                         const std::string* text_value) {
    qai_forge::EmbeddingRequest request;
    request.model = model_id;
    request.raw_images.push_back(readImage(image_path));

    qai_forge::EmbeddingContentPart image;
    image.type = "image_url";
    image.image_url = "raw_image://0";

    qai_forge::EmbeddingInput input;
    input.content.push_back(std::move(image));
    if (text_value) {
        qai_forge::EmbeddingContentPart text;
        text.type = "text";
        text.text = *text_value;
        input.content.push_back(std::move(text));
    }
    request.inputs.push_back(std::move(input));
    return request;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 3 && argc != 4) {
        std::cerr << "Usage: " << argv[0]
                  << " <model-id> <image.png|image.jpg> [text]\n";
        return 1;
    }

    try {
        auto& forge = qai_forge::QaiForge::getInstance();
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
        const std::string text_value = argc == 4 ? argv[3] : "";
        const auto response = forge.embed(buildRequest(
            argv[1], argv[2], argc == 4 ? &text_value : nullptr));
        forge.shutdown();

        if (response.data.size() != 1 ||
            response.data.front().embedding.empty()) {
            throw std::runtime_error("No joint embedding returned");
        }

        std::cout << "model: " << response.model << '\n'
                  << "dimensions: "
                  << response.data.front().embedding.size() << '\n'
                  << "prompt tokens: " << response.prompt_tokens << '\n';
        return 0;
    } catch (const GenAIException& error) {
        std::cerr << "Embedding failed (" << qai_forge::errors::httpStatusFor(error.code)
                  << "): " << error.what() << '\n';
    } catch (const std::exception& error) {
        std::cerr << "Unexpected failure: " << error.what() << '\n';
    }
    return 1;
}
