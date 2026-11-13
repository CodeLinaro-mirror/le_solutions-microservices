// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include <drogon/drogon.h>
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/PrivilegeDrop.h"
#include "mcp/McpClientRegistry.h"
#include "mcp/NativeToolRegistry.h"
#include "tools/DateTimeTool.h"
#include "tools/CalculatorTool.h"
#include "qai_forge/QaiForge.h"
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

// ─────────────────────────────────────────────────────────────────────────────
// Graceful shutdown on SIGTERM/SIGINT — see QAIServe/src/main.cpp's
// handleTerminationSignal() for the full rationale (PID-1-ignores-unhandled-
// signals, worker-DSP-leak-on-hard-kill). drogon::app().quit() is
// async-signal-safe (sets a flag + writes to a wakeup eventfd/pipe).
// ─────────────────────────────────────────────────────────────────────────────
void handleTerminationSignal(int /*signum*/) {
    drogon::app().quit();
}

std::size_t parse_max_request_body_bytes() {
    constexpr std::size_t kMiB = 1024 * 1024;
    constexpr std::size_t kDefault = 32 * kMiB;
    constexpr std::size_t kMin = 1 * kMiB;
    constexpr std::size_t kMax = 256 * kMiB;

    const char* env = std::getenv("GENAI_MAX_REQUEST_BODY_BYTES");
    if (!env || env[0] == '\0') {
        return kDefault;
    }

    std::string value(env);
    std::size_t pos = 0;
    unsigned long long parsed = 0;
    try {
        parsed = std::stoull(value, &pos, 10);
    } catch (...) {
        throw std::runtime_error(
            "GENAI_MAX_REQUEST_BODY_BYTES must be a decimal byte count");
    }
    if (pos != value.size() || parsed < kMin || parsed > kMax ||
        parsed > std::numeric_limits<std::size_t>::max()) {
        throw std::runtime_error(
            "GENAI_MAX_REQUEST_BODY_BYTES must be between 1048576 and 268435456");
    }
    return static_cast<std::size_t>(parsed);
}

} // namespace

int main() {
    // Install the SIGTERM/SIGINT handler before anything else starts.
    // See handleTerminationSignal()'s comment above for the full rationale.
    ::signal(SIGTERM, handleTerminationSignal);
    ::signal(SIGINT, handleTerminationSignal);

    // Step 1: Drop privileges before any threads or sockets are opened.
    // Discovers host GIDs for DSP/DMA devices, sets 0666 permissions on them,
    // deploys the fastrpc DSP config, and drops from root to the models-dir owner.
    // Child processes (genai-inference-worker, MCP servers) will inherit these privileges.
    qai_forge::utils::drop_privileges_and_bind_devices();

    // Step 2: Read port from environment variable (default 9002)
    const char* port_env = std::getenv("RESPONSES_PORT");
    int port = port_env ? std::stoi(port_env) : 9002;
    const std::size_t max_request_body_bytes = parse_max_request_body_bytes();

    // Read max body size from env (bytes). Default 16 MB — large enough for
    // base64-encoded image inputs on the vision-model endpoints.
    const char* body_size_env = std::getenv("RESPONSES_MAX_BODY_SIZE");
    size_t max_body_size = body_size_env ? std::stoull(body_size_env) : 16ULL * 1024 * 1024;

    std::cout << "[main] Starting GenAI Responses API server on port " << port << std::endl;

    // Step 3: Configure and run the Drogon HTTP server
    // Log to stdout — standard practice for containerised services.
    drogon::app()
        .setLogLevel(trantor::Logger::kInfo)
        .addListener("0.0.0.0", port)
        .setClientMaxBodySize(max_request_body_bytes)
        .setCustomErrorHandler([](drogon::HttpStatusCode status,
                                  const drogon::HttpRequestPtr&) {
            if (status == drogon::k413RequestEntityTooLarge) {
                Json::Value error;
                error["error"]["message"] =
                    "Request body exceeds the configured size limit.";
                error["error"]["type"] = "invalid_request_error";
                error["error"]["code"] = "request_too_large";

                auto response = drogon::HttpResponse::newHttpJsonResponse(
                    std::move(error));
                response->setStatusCode(status);
                response->addHeader("Access-Control-Allow-Origin", "*");
                return response;
            }

            // Preserve Drogon's default response semantics for unrelated
            // framework errors.
            auto response = drogon::HttpResponse::newHttpResponse();
            response->setStatusCode(status);
            return response;
        })
        .setThreadNum(4)
        .setMaxConnectionNum(1000)
        .setClientMaxBodySize(max_body_size)
        .registerBeginningAdvice([]() {
            // ── Step 3a: Scan model bundles ───────────────────────────────────
            // ModelConfigManager is a lazy singleton — validateModel() always
            // returns false until scanModelBundles() is called at least once.
            ModelConfigManager::getInstance().scanModelBundles();
            std::cout << "[main] Model bundles scanned." << std::endl;

            qai_forge::QaiForge::getInstance().start();
            std::cout << "[main] Model scheduler started." << std::endl;

            // ── Step 3b: Register built-in native tools ───────────────────────
            // Native tools run in-process (no subprocess, no network).
            // They are automatically injected into every request so the model
            // always knows what built-in capabilities are available.
            //
            // To add a new native tool:
            //   1. Implement ITool in include/tools/MyTool.h + src/tools/MyTool.cpp
            //   2. Add one line below: native_registry.registerTool(...)
            //   3. Add the source file to CMakeLists.txt SERVER_SOURCES
            auto& native_registry = NativeToolRegistry::getInstance();
            native_registry.registerTool(std::make_unique<DateTimeTool>());
            native_registry.registerTool(std::make_unique<CalculatorTool>());
            std::cout << "[main] Registered " << native_registry.toolCount()
                      << " native tool(s): ";
            for (const auto& t : native_registry.listTools()) {
                std::cout << t.name << " ";
            }
            std::cout << std::endl;

            // ── Step 3c: Load and connect MCP servers ─────────────────────────
            // Determine config file path:
            //   1. RESPONSES_MCP_CONFIG env var (explicit path)
            //   2. ./mcp_servers.json (same directory as binary)
            //   3. /etc/qai-responses/mcp_servers.json (system-wide config)
            auto& mcp_registry = McpClientRegistry::getInstance();

            // Always register the "native" virtual server so McpClientRegistry
            // can route "native__<tool>" calls to McpNativeClient → NativeToolRegistry.
            // This must happen AFTER native tools are registered above.
            {
                McpServerConfig native_cfg;
                native_cfg.name      = "native";
                native_cfg.transport = "native";
                mcp_registry.registerServer(native_cfg);
            }

            const char* mcp_config_env = std::getenv("RESPONSES_MCP_CONFIG");
            std::string mcp_config_path;

            if (mcp_config_env && mcp_config_env[0] != '\0') {
                mcp_config_path = mcp_config_env;
            } else {
                // Try local path first, then system path
                mcp_config_path = "./mcp_servers.json";
            }

            mcp_registry.loadConfig(mcp_config_path);

            if (mcp_registry.serverCount() > 0) {
                std::cout << "[main] Connecting " << mcp_registry.serverCount()
                          << " MCP server(s)..." << std::endl;
                mcp_registry.connectAll();
                std::cout << "[main] MCP servers connected." << std::endl;
            } else {
                std::cout << "[main] No MCP servers configured "
                          << "(set RESPONSES_MCP_CONFIG or create ./mcp_servers.json "
                          << "to enable MCP tool support)." << std::endl;
            }

            std::cout << "[main] Responses API server started." << std::endl;
        })
        .run();

    // Cleanup: stop scheduler infrastructure and disconnect MCP servers on shutdown.
    qai_forge::QaiForge::getInstance().shutdown();
    McpClientRegistry::getInstance().disconnectAll();

    return 0;
}
