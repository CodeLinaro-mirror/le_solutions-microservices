// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include <drogon/drogon.h>
#include <nlohmann/json.hpp>
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/PrivilegeDrop.h"
#include "qai_forge/QaiForge.h"
#include "shm/SharedMemoryManager.h"
#include "mcp/McpClientRegistry.h"
#include "mcp/NativeToolRegistry.h"
#ifdef QAISERVE_ENABLE_POSTPROCESS
#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"
#endif
#include "tools/DateTimeTool.h"
#include "tools/CalculatorTool.h"
#include "grpc/ChatServiceImpl.h"
#include "grpc/InferServiceImpl.h"
#include "admin/ModelAssetLock.h"
#include <grpcpp/grpcpp.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

// ─────────────────────────────────────────────────────────────────────────────
// Graceful shutdown on SIGTERM/SIGINT
//
// Without an explicit handler, this process (qaiserve, running as PID 1 of
// its container's PID namespace per the Dockerfile's bare ENTRYPOINT with no
// init wrapper) is IMMUNE to the default, process-terminating disposition of
// SIGTERM/SIGINT (see `man 7 signal` — PID 1 ignores any signal for which it
// has not installed a handler, except SIGKILL/SIGSTOP). Concretely, this
// means `docker stop`/`docker compose down`/a Kubernetes pod termination
// previously went completely unnoticed by this process until the
// `stop_grace_period` expired and the container runtime escalated to
// SIGKILL — at which point the process died instantly with NONE of the
// cleanup below main()'s drogon::app()....run() call ever executing
// (grpc_server->Shutdown(), QaiForge::shutdown() → every backend's graceful
// worker unload, McpClientRegistry::disconnectAll()). That in turn means
// every active llama.cpp/etc. worker subprocess was hard-killed by the
// container runtime tearing down the whole PID namespace, bypassing
// InferenceWorkerManager's own graceful IPC-SHUTDOWN protocol entirely and
// reproducing the Hexagon-DSP-session-leak failure mode on every single
// container stop/restart/rolling-deploy.
//
// drogon::app().quit() is the documented, safe way to stop a running Drogon
// app from a signal handler: it ultimately calls trantor::EventLoop::quit(),
// which only sets an internal flag and writes to a wakeup eventfd/pipe (via
// write(), which is async-signal-safe) to unblock the event loop's
// epoll_wait() — no locking, allocation, or other non-reentrant work happens
// in the handler itself. Once quit() unblocks the loop, .run() below returns
// on the main thread and the normal post-run() cleanup sequence executes.
// ─────────────────────────────────────────────────────────────────────────────
static std::atomic<bool> g_termination_requested{false};

static void handleTerminationSignal(int /*signum*/) {
    g_termination_requested.store(true);  // lock-free, async-signal-safe
    drogon::app().quit();
}

// quit() returns control to main() only after in-flight requests finish, so a
// long request can outlast the container's stop grace period and get its worker
// killed (leaking NPU buffers). After SIGTERM this watcher waits
// GENAI_STOP_DRAIN_MS (default 10000), then aborts requests and stops the
// workers via QaiForge::shutdown(force=true).
class TerminationWatcher {
public:
    // Started after the privilege drop (no threads before it).
    void start() { thread_ = std::thread([this] { run(); }); }
    ~TerminationWatcher() { finish(); }
    void finish() {
        done_.store(true);
        if (thread_.joinable()) thread_.join();
    }
    bool forcedShutdown() const { return forced_.load(); }

private:
    void run() {
        using namespace std::chrono;
        while (!done_.load() && !g_termination_requested.load()) {
            std::this_thread::sleep_for(milliseconds(100));
        }
        if (done_.load()) return;
        long drain_ms = 10000;
        if (const char* env = std::getenv("GENAI_STOP_DRAIN_MS"); env && env[0] != '\0') {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 0) drain_ms = parsed;
        }
        const auto deadline = steady_clock::now() + milliseconds(drain_ms);
        while (!done_.load() && steady_clock::now() < deadline) {
            std::this_thread::sleep_for(milliseconds(100));
        }
        if (done_.load()) return;
        std::cout << "[main] Stop drain window elapsed; aborting in-flight requests" << std::endl;
        qai_forge::QaiForge::getInstance().shutdown(/*force=*/true);
        forced_.store(true);
    }

    std::atomic<bool> done_{false};
    std::atomic<bool> forced_{false};
    std::thread thread_;
};

#ifdef QAISERVE_ENABLE_POSTPROCESS
// Default postprocess plugins dirs, overridable via env vars. Built-ins now
// live under qai-forge's extensions/postprocess install tree.
static const char* kDefaultBuiltinPluginsDir = "/usr/lib/qai-forge/extensions/postprocess/plugins";
static const char* kDefaultClientPluginsDir = "/mnt/work/plugins";
// IMSDK-bridged modules (libml-postprocess-*.so) — no-op if the directory
// is absent, so this is safe to leave at its default on platforms without
// IMSDK installed/mounted.
static const char* kDefaultImsdkModulesDir = "/opt/imsdk/usr/lib/imsdk/qtimlpostprocess/modules";
#endif

// Parses an env var with the given numeric-parsing function, falling back
// to `fallback` and logging a warning instead of letting an invalid value
// (e.g. non-numeric) throw out of main() and crash the whole process.
template <typename T, typename ParseFn>
static T parseEnvOr(const char* value, T fallback, const char* var_name, ParseFn&& parse) {
    if (!value) return fallback;
    try {
        return parse(value);
    } catch (const std::exception& e) {
        std::cerr << "[main] WARNING: invalid value for " << var_name
                  << " (\"" << value << "\"): " << e.what()
                  << " -- falling back to default" << std::endl;
        return fallback;
    }
}

int main() {
    // Install the SIGTERM/SIGINT handler before anything else starts (event
    // loop, listeners, worker subprocesses) so there is no startup window
    // during which a termination signal would still fall through to the
    // default (ignored-for-PID-1 / process-killing-otherwise) disposition.
    // See handleTerminationSignal()'s comment above for the full rationale.
    ::signal(SIGTERM, handleTerminationSignal);
    ::signal(SIGINT, handleTerminationSignal);
    TerminationWatcher termination_watcher;

    // Step 1: Drop privileges before any threads or sockets are opened.
    // Discovers host GIDs for DSP/DMA devices, sets 0666 permissions on them,
    // deploys the fastrpc DSP config, and drops from root to the models-dir owner.
    // Child processes (genai-inference-worker, MCP servers, qnn/snpe workers) will inherit these privileges.
    qai_forge::utils::drop_privileges_and_bind_devices();
    termination_watcher.start();
    // run() replaces the ::signal() handlers above with Drogon's own, so the
    // watcher's flag has to be set through Drogon's hooks.
    drogon::app().setTermSignalHandler([] { handleTerminationSignal(SIGTERM); });
    drogon::app().setIntSignalHandler([] { handleTerminationSignal(SIGINT); });

    // Step 2: Read port from environment variable (default 9002)
    const char* port_env = std::getenv("QAISERVE_PORT");
    if (!port_env) port_env = std::getenv("RESPONSES_PORT"); // fallback
    int port = parseEnvOr(port_env, 9002, "QAISERVE_PORT/RESPONSES_PORT",
                          [](const char* s) { return std::stoi(s); });

    // Read max body size from env (bytes). Default 16 MB.
    // Set higher for models with large input tensors.
    const char* body_size_env = std::getenv("QAISERVE_MAX_BODY_SIZE");
    size_t max_body_size = parseEnvOr(body_size_env, 16ULL * 1024 * 1024,
                                       "QAISERVE_MAX_BODY_SIZE",
                                       [](const char* s) { return std::stoull(s); });

    // Log admin token status (never log the token value itself)
    const char* admin_token = std::getenv("QAISERVE_ADMIN_TOKEN");
    if (admin_token && admin_token[0] != '\0') {
        std::cout << "[main] Admin model management: ENABLED (X-Admin-Token required)" << std::endl;
    } else {
        std::cout << "[main] Admin model management: DISABLED "
                  << "(set QAISERVE_ADMIN_TOKEN to enable /admin/models/* endpoints)" << std::endl;
    }

    // Client-facing shared memory (/v2/systemsharedmemory + shm-referenced
    // /infer and /generate inputs). Same-host trust boundary — a client with
    // a valid region name can make the server shm_open() any key it names —
    // so this is gated independently of QAISERVE_ADMIN_TOKEN.
    const char* allow_shm_env = std::getenv("QAISERVE_ALLOW_CLIENT_SHM");
    bool allow_client_shm = allow_shm_env && std::string(allow_shm_env) == "1";
    SharedMemoryManager::getInstance().setAllowClientShm(allow_client_shm);
    if (allow_client_shm) {
        std::cout << "[main] Client shared memory: ENABLED (/v2/systemsharedmemory)" << std::endl;
    } else {
        std::cout << "[main] Client shared memory: DISABLED "
                  << "(set QAISERVE_ALLOW_CLIENT_SHM=1 to enable /v2/systemsharedmemory)" << std::endl;
    }

    std::cout << "[main] Starting QAIServe unified inference server on port " << port
              << "  max_body=" << (max_body_size) << "B" << std::endl;

    // Read gRPC listener port from environment variable (default 50051).
    const char* grpc_port_env = std::getenv("GRPC_SERVER_PORT");
    int grpc_port = parseEnvOr(grpc_port_env, 50051, "GRPC_SERVER_PORT",
                                [](const char* s) { return std::stoi(s); });

    // gRPC server + ChatService live for the duration of main() — started
    // inside registerBeginningAdvice (once Drogon's event loop is up) and
    // torn down after drogon::app()....run() returns below. Declared here,
    // not inside the advice lambda, so they outlive that one-shot callback.
    ChatServiceImpl chat_service;
    InferServiceImpl infer_service;
    std::unique_ptr<grpc::Server> grpc_server;
    std::thread grpc_thread;

    // Step 3: Configure and run the Drogon HTTP server
    // Log to stdout — standard practice for containerised services.
    // Return JSON for oversized requests; preserve all other HTTP error handling.
    const auto fallback_error_handler = drogon::app().getCustomErrorHandler();
    drogon::app().setCustomErrorHandler(
        [fallback_error_handler](drogon::HttpStatusCode status,
                                 const drogon::HttpRequestPtr& request) {
            if (status != drogon::k413RequestEntityTooLarge) {
                return fallback_error_handler(status, request);
            }
            nlohmann::ordered_json body = {{"error", {
                {"message", "Request body exceeds the configured size limit."},
                {"type", "invalid_request_error"}, {"code", "request_too_large"}}}};
            auto response = drogon::HttpResponse::newHttpResponse();
            response->setStatusCode(status);
            response->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            response->setBody(body.dump());
            response->addHeader("Access-Control-Allow-Origin", "*");
            return response;
        });
    drogon::app()
        .setLogLevel(trantor::Logger::kInfo)
        .addListener("0.0.0.0", port)
        .setThreadNum(4)
        .setMaxConnectionNum(1000)
        .setClientMaxBodySize(max_body_size)
        .registerBeginningAdvice([&]() {
            // ── Step 3a: Scan model bundles ───────────────────────────────────
            // ModelConfigManager is a lazy singleton — validateModel() always
            // returns false until scanModelBundles() is called at least once.

            // Clean up orphaned download locks and partial ZIPs from a previous
            // crash before scanning, so stale locks don't block re-downloads.
            {
                const char* models_env = std::getenv("GENAI_MODELS_DIR");
                const char* tmp_env    = std::getenv("QAISERVE_TMP_DIR");
                std::string models_dir = (models_env && models_env[0] != '\0')
                                             ? models_env : "/mnt/work/models";
                std::string tmp_dir    = (tmp_env && tmp_env[0] != '\0')
                                             ? tmp_env : "/tmp/qaiserve-downloads";
                admin::cleanupOnStartup(models_dir, tmp_dir);
            }

            ModelConfigManager::getInstance().scanModelBundles();
            std::cout << "[main] Model bundles scanned." << std::endl;

#ifdef QAISERVE_ENABLE_POSTPROCESS
            // ── Step 3a-2: Load postprocess plugins ─────────────────────────
            // Built-in plugins first (baked into the image), then any client-supplied
            // plugins mounted at POSTPROC_PLUGINS_DIR — a client plugin whose
            // name collides with a built-in is skipped. Finally, bridge any
            // IMSDK-installed/mounted postprocess modules (no-op if absent).
            auto& postproc_registry = PostprocessRegistry::getInstance();
            const char* builtin_env = std::getenv("POSTPROC_BUILTIN_PLUGINS_DIR");
            const std::string builtin_dir =
                (builtin_env && builtin_env[0] != '\0')
                    ? builtin_env
                    : kDefaultBuiltinPluginsDir;
            postproc_registry.loadDirectory(builtin_dir);
            const char* client_env = std::getenv("POSTPROC_PLUGINS_DIR");
            const std::string client_dir =
                (client_env && client_env[0] != '\0')
                    ? client_env
                    : kDefaultClientPluginsDir;
            postproc_registry.loadDirectory(client_dir);
            const char* imsdk_env = std::getenv("IMSDK_POSTPROCESS_MODULES_DIR");
            const std::string imsdk_dir =
                (imsdk_env && imsdk_env[0] != '\0')
                    ? imsdk_env
                    : kDefaultImsdkModulesDir;
            postproc_registry.loadImsdkDirectory(imsdk_dir);
#else
            std::cout << "[main] Postprocess extensions: DISABLED "
                      << "(built without QAISERVE_ENABLE_POSTPROCESS)." << std::endl;
#endif

#ifdef QAISERVE_ENABLE_PIPELINES
            std::cout << "[main] Pipeline extensions: ENABLED "
                      << "(/v2/pipelines/*)." << std::endl;
#else
            std::cout << "[main] Pipeline extensions: DISABLED "
                      << "(built without QAISERVE_ENABLE_PIPELINES)." << std::endl;
#endif

            qai_forge::QaiForge::getInstance().start();
            std::cout << "[main] Inference engine started." << std::endl;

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
            //   1. QAISERVE_MCP_CONFIG or RESPONSES_MCP_CONFIG env var (explicit path)
            //   2. ./mcp_servers.json (same directory as binary)
            //   3. /etc/QAIServe/mcp_servers.json (system-wide config)
            auto& mcp_registry = McpClientRegistry::getInstance();

            // Always register the "native" virtual server.
            {
                McpServerConfig native_cfg;
                native_cfg.name      = "native";
                native_cfg.transport = "native";
                mcp_registry.registerServer(native_cfg);
            }

            const char* mcp_config_env = std::getenv("QAISERVE_MCP_CONFIG");
            if (!mcp_config_env) mcp_config_env = std::getenv("RESPONSES_MCP_CONFIG");

            std::string mcp_config_path;

            if (mcp_config_env && mcp_config_env[0] != '\0') {
                mcp_config_path = mcp_config_env;
            } else {
                // Try local path first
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
                          << "(set QAISERVE_MCP_CONFIG or create ./mcp_servers.json "
                          << "to enable MCP tool support)." << std::endl;
            }

            // ── Step 3d: Build and start the gRPC ChatService server ──────────
            // Runs on its own background thread since grpc::Server::Wait() is
            // a blocking call, same shape as drogon::app()....run() below —
            // rather than intertwine the two event loops, each blocking call
            // gets its own thread. Shares the same QaiForge singleton/worker
            // pool as the HTTP/WS transport started above.
            grpc::ServerBuilder builder;
            std::string grpc_address = "0.0.0.0:" + std::to_string(grpc_port);
            builder.AddListeningPort(grpc_address, grpc::InsecureServerCredentials());
            builder.RegisterService(&chat_service);
            builder.RegisterService(&infer_service);

            // gRPC's built-in default max message size is 4 MiB, both for
            // messages this server sends and receives — predictive model
            // outputs (e.g. detection/segmentation tensors) can exceed that.
            // Raise both limits; a client-side receive-limit increase alone
            // cannot help, since the server would refuse to send an
            // oversized response before it ever reaches the client.
            const char* grpc_max_msg_env = std::getenv("QAISERVE_GRPC_MAX_MESSAGE_SIZE");
            int grpc_max_message_size = parseEnvOr(grpc_max_msg_env, 64 * 1024 * 1024,
                                                     "QAISERVE_GRPC_MAX_MESSAGE_SIZE",
                                                     [](const char* s) { return std::stoi(s); });
            builder.SetMaxSendMessageSize(grpc_max_message_size);
            builder.SetMaxReceiveMessageSize(grpc_max_message_size);
            grpc_server = builder.BuildAndStart();
            grpc_thread = std::thread([&grpc_server]() { grpc_server->Wait(); });
            std::cout << "[main] gRPC ChatService + InferService server listening on " << grpc_address << std::endl;

            std::cout << "[main] QAIServe server started." << std::endl;
        })
        .run();

    // Cleanup: shut down the gRPC server first, then the inference engine,
    // then disconnect MCP servers.
    if (grpc_server) {
        grpc_server->Shutdown();
    }
    if (grpc_thread.joinable()) {
        grpc_thread.join();
    }
    // After the gRPC shutdown: it can wait on RPCs the watcher may still abort.
    termination_watcher.finish();
    if (!termination_watcher.forcedShutdown()) {
        qai_forge::QaiForge::getInstance().shutdown();
    }
    McpClientRegistry::getInstance().disconnectAll();

    return 0;
}
