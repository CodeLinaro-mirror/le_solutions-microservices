// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// Example 07: Native SDK-Level Priority Scheduling
//
// Demonstrates CreateChatCompletionRequest::priority — baked into the
// replica at model-load time (not a per-turn override). Each backend maps
// it to its own native SDK priority primitive (GenIE/QNN/SNPE/LiteRT).
//
// Model selection (checked in order):
//   1. argv[1]              e.g. ./07_priority qwen2.5-7b
//   2. QAI_FORGE_MODEL env var
//   3. Fallback default: "qwen2.5-7b"
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/QaiForge.h"
#include "qai_forge/RuntimePriority.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/InternalDTOs.h"
#include <iostream>
#include <string>
#include <cstdlib>

namespace {

std::string resolveModelId(int argc, char* argv[], const std::string& fallback) {
    if (argc > 1 && argv[1][0] != '\0') {
        return argv[1];
    }
    if (const char* env = std::getenv("QAI_FORGE_MODEL")) {
        if (env[0] != '\0') return env;
    }
    return fallback;
}

} // namespace

int main(int argc, char* argv[]) {
    const std::string model_id = resolveModelId(argc, argv, "qwen2.5-7b");

    std::cout << "=== qai-forge Example 07: Priority Scheduling ===\n\n";
    std::cout << "Model: " << model_id
               << " (override with argv[1] or QAI_FORGE_MODEL env var)\n\n";

    qai_forge::QaiForge::getInstance().start();
    ModelConfigManager::getInstance().scanModelBundles();

    if (!ModelConfigManager::getInstance().validateModel(model_id)) {
        std::cerr << "ERROR: Model '" << model_id << "' not found.\n";
        qai_forge::QaiForge::getInstance().shutdown();
        return 1;
    }

    // priority is set once, at request construction time — it is baked
    // into the replica when the model loads, not changeable per-turn. The
    // backend maps it to its own native SDK priority primitive (e.g.
    // QNN_PRIORITY_HIGH, GenieDialog_Priority HIGH, etc).
    CreateChatCompletionRequest request;
    request.model = model_id;
    request.stream = false;
    request.priority = qai_forge::RuntimePriority::HIGH;
    request.messages = {
        {{"role", "user"}, {"content", "Say hello in one short sentence."}}
    };
    request.max_completion_tokens = 64;

    std::cout << "Requested priority: "
               << qai_forge::runtimePriorityToString(request.priority) << "\n";
    std::cout << "Running inference...\n\n";

    int exit_code = 0;
    try {
        StandardResponse response =
            qai_forge::QaiForge::getInstance().generate(request);

        std::cout << "─── Response ───────────────────────────────────────────\n";
        std::cout << response.content.value_or("(no content)") << "\n";
        std::cout << "────────────────────────────────────────────────────────\n";

    } catch (const GenAIException& e) {
        std::cerr << "GenAI error (code " << static_cast<int>(e.code) << "): " << e.message << "\n";
        exit_code = 1;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        exit_code = 1;
    }

    qai_forge::QaiForge::getInstance().shutdown();
    return exit_code;
}
