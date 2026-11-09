# responses — Agent Orientation

Drogon-based HTTP/WebSocket server implementing OpenAI-compatible
`/v1/responses` and `/v1/chat/completions` APIs, built on top of the
`qai_forge` SDK (sibling directory `../qai-forge`, consumed via
`find_package(qai_forge)`). See `../qai-forge/CLAUDE.md` for SDK internals.

## What this service adds on top of qai-forge

- HTTP + WebSocket transport (same Drogon instance, same port)
- OpenAI-compatible Responses API and Chat Completions API surfaces
- An **MCP (Model Context Protocol) client layer** with an agentic
  tool-calling loop — this service is an MCP *client*, connecting out to
  external MCP servers (stdio/HTTP transports) as well as hosting built-in
  **native** (in-process) tools
- `ResponseStore`/`ChatCompletionStore` — response persistence for
  multi-turn/stateful API semantics

qai-forge itself never touches HTTP/MCP/Drogon — all of that lives here.

## Source layout

```
src/main.cpp                       Startup sequence (see below)
src/controllers/                   Drogon HTTP controllers (Responses, ChatCompletions, Models)
src/mcp/                           MCP client infrastructure
  McpStdioClient / McpHttpClient     External MCP server transports
  McpNativeClient                    Routes to NativeToolRegistry (in-process)
  McpClientRegistry                  Registry of all configured MCP servers (incl. "native")
  McpAgenticLoop                     Drives the tool-call request/response loop
  NativeToolRegistry                 Built-in tool registry (see below)
src/tools/                          Built-in native tools (ITool implementations)
src/ws/                             WebSocket protocol/controller
include/                            Mirrors src/ — headers for all of the above
```

## Startup sequence (`src/main.cpp`)

1. `qai_forge::utils::drop_privileges_and_bind_devices()` — must run before
   any thread/socket is opened
2. Drogon HTTP server configured, `registerBeginningAdvice` runs once the
   event loop is up:
   - `ModelConfigManager::getInstance().scanModelBundles()` — **mandatory**,
     model registry starts empty otherwise
   - `qai_forge::QaiForge::getInstance().start()`
   - Native tools registered (`NativeToolRegistry::getInstance().registerTool(...)`)
   - `"native"` virtual MCP server registered — **must happen after** native
     tools are registered, so `McpNativeClient` can route `native__<tool>` calls
   - MCP config loaded from `RESPONSES_MCP_CONFIG` env var or `./mcp_servers.json`,
     then `mcp_registry.connectAll()`

## Build

```bash
cmake -S responses -B responses/build -DCMAKE_PREFIX_PATH=/opt/qai-forge
cmake --build responses/build -j$(nproc)
```

Requires `qai_forge` already installed (`find_package(qai_forge REQUIRED)`).
Unit tests are opt-in: `-DBUILD_TESTS=ON`.

## Native tool extension point

See `skills/add-native-mcp-tool/SKILL.md` for the step-by-step procedure.
Tool name convention: lowercase snake_case (`"datetime"`, `"calculator"`),
exposed to the model as `native__<name>`. `ITool::execute()` may be called
concurrently from multiple Drogon worker threads — implementations must be
stateless or internally thread-safe.

## Key env vars

| Variable | Purpose |
|---|---|
| `RESPONSES_PORT` | HTTP/WS listen port (default 9002) |
| `RESPONSES_MCP_CONFIG` | Path to `mcp_servers.json` (default `./mcp_servers.json`) |
| `GENAI_MODELS_DIR` | Passed through to qai-forge's `ModelConfigManager` |
