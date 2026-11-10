# QAIServe — Agent Orientation

Drogon-based unified inference server — a superset of `../responses`,
adding gRPC, admin model management, the OIP v2 binary tensor protocol, and
client-facing shared memory. Built on the `qai_forge` SDK (sibling directory
`../qai-forge`, consumed via `find_package(qai_forge)`) — see
`../qai-forge/CLAUDE.md` for SDK internals and `../responses/CLAUDE.md`
for the HTTP/WS/MCP layer this service shares with `responses` (same
controllers/MCP/tool code, duplicated per-binary since each has its own
`main.cpp`/`CMakeLists.txt`).

## What this service adds beyond `responses`

| Subsystem | Purpose |
|---|---|
| gRPC (`src/grpc/`) | `ChatServiceImpl` (unary+streaming chat) + `InferServiceImpl` (predictive tensor inference), separate listener port (`GRPC_SERVER_PORT`, default 50051), same model pool as HTTP/WS |
| Admin model management (`src/admin/`) | Fetch models from AI Hub / HuggingFace / GenieX SDK — gated behind `X-Admin-Token` (`QAISERVE_ADMIN_TOKEN`) |
| OIP v2 (`src/oip/`) | KFServing-v2-style binary tensor protocol — multipart/binary parsing for `/v2/models/{model}/infer` |
| Shared memory (`src/shm/`) | Client-facing `/v2/systemsharedmemory/*` — gated behind `QAISERVE_ALLOW_CLIENT_SHM=1` (same-host trust boundary: a client with a valid region name can make the server `shm_open()` any key it names) |
| Postprocess (optional) | Predictive AI output decoding (detection boxes, segmentation masks, keypoints, classification scores) into structured JSON — consumes `qai_forge::postprocess_extensions` (see `../qai-forge/extensions/postprocess/`), gated behind `QAISERVE_ENABLE_POSTPROCESS` (default ON) |
| Pipelines (optional) | Multi-stage inference graphs (`/v2/pipelines/*`) — consumes `qai_forge::pipeline_extensions` (see `../qai-forge/extensions/pipelines/`), gated behind `QAISERVE_ENABLE_PIPELINES` (default OFF, forces postprocess ON) |

## Source layout

```
src/main.cpp                      Startup sequence (see below)
src/controllers/                  HTTP controllers: Responses, ChatCompletions, Models, Infer, Admin, SharedMemory, Pipelines (optional)
src/grpc/                         ChatServiceImpl, InferServiceImpl, GrpcErrorMapping
src/admin/                        AiHubClient, GenieXClient, HfDirectClient, ModelFetchJob, ModelAssetLock, DiskSpaceGuard
src/oip/                          OipDTOs, OipBinaryParser, MultipartParser
src/shm/                          SharedMemoryManager
src/pipelines/                    QaiServePipelineManager (optional) — QAIServe-local singleton wiring PipelineRegistry to QaiForge
src/mcp/, src/tools/, src/ws/     Same MCP/native-tool/WebSocket layer as responses/ (see ../responses/CLAUDE.md)
```

Predictive AI postprocess decoder sources (built-in `.so` modules,
`postproc_abi::IPostprocess`/`ITransform`) no longer live in this
repository — they moved to `../qai-forge/extensions/postprocess/`, a
reusable extension package. QAIServe only calls through
`qai_forge::extensions::postprocess::PostprocessRegistry`, never owns
decoder implementations.

## Startup sequence (`src/main.cpp`)

1. `drop_privileges_and_bind_devices()`
2. `registerBeginningAdvice`:
   - Clean up orphaned download locks/partial ZIPs from a previous crash
     (`admin::cleanupOnStartup`)
   - `ModelConfigManager::scanModelBundles()`
   - **Load postprocess plugins** (only if `QAISERVE_ENABLE_POSTPROCESS`):
     built-in dir (`POSTPROC_BUILTIN_PLUGINS_DIR`, default
     `/usr/lib/qai-forge/extensions/postprocess/plugins`) first, then
     client-supplied dir (`POSTPROC_PLUGINS_DIR`, default
     `/mnt/work/plugins`) — a client plugin whose name collides with a
     built-in is skipped — then bridges any externally-installed IMSDK
     postprocess modules (`IMSDK_POSTPROCESS_MODULES_DIR`, default
     `/opt/imsdk/usr/lib/imsdk/qtimlpostprocess/modules`; no-op if absent)
   - `qai_forge::QaiForge::getInstance().start()`
   - Native tools + `"native"` MCP server registered (same pattern as `responses`)
   - MCP config loaded (`QAISERVE_MCP_CONFIG`, falls back to `RESPONSES_MCP_CONFIG`)
   - gRPC server built and started on its own background thread
     (`grpc::Server::Wait()` blocks, so it can't share Drogon's event loop thread)

## Build

```bash
cmake -S QAIServe -B QAIServe/build -DCMAKE_PREFIX_PATH=/opt/qai-forge
cmake --build QAIServe/build -j$(nproc)
```

Note the CMakeLists.txt's `PROTO_FILE` path resolves gRPC stubs directly
from the sibling `../qai-forge/api/grpc/qai_forge.proto` — qai-forge and
QAIServe must be checked out as siblings for this to configure.

CMake options:

```cmake
QAISERVE_ENABLE_POSTPROCESS   # default ON  — infer_postprocess/postprocesses routes
QAISERVE_ENABLE_PIPELINES     # default OFF — pipelines routes (forces POSTPROCESS=ON)
```

## Extension points

- **Native MCP tools**: identical pattern to `responses` — see
  `../responses/skills/add-native-mcp-tool/SKILL.md` or
  `skills/add-native-mcp-tool/SKILL.md` (duplicated across both services).
- **Postprocess plugins** (decoding Predictive AI model outputs into
  structured JSON, or bridging an externally-installed IMSDK module) and
  **pipelines** (multi-stage inference graphs) are both qai-forge-owned
  extension points now — see `../qai-forge/skills/add-postprocess-plugin/
  SKILL.md` and `../qai-forge/skills/add-pipeline/SKILL.md`. QAIServe is a
  pure protocol adapter over `qai_forge::postprocess_extensions`/
  `qai_forge::pipeline_extensions` — it owns no decoder/transform/graph
  implementation.

## Key env vars (beyond `responses`'s)

| Variable | Purpose |
|---|---|
| `QAISERVE_PORT` | HTTP/WS port (falls back to `RESPONSES_PORT`, default 9002) |
| `GRPC_SERVER_PORT` | gRPC listener port (default 50051) |
| `QAISERVE_MAX_BODY_SIZE` | Max HTTP body bytes (default 16 MiB) |
| `QAISERVE_GRPC_MAX_MESSAGE_SIZE` | gRPC max send/receive message size (default 64 MiB — predictive tensor outputs can exceed gRPC's 4 MiB built-in default) |
| `QAISERVE_ADMIN_TOKEN` | Enables `/admin/models/*` endpoints when set |
| `QAISERVE_ALLOW_CLIENT_SHM` | Set to `1` to enable `/v2/systemsharedmemory/*` |
| `POSTPROC_BUILTIN_PLUGINS_DIR` / `POSTPROC_PLUGINS_DIR` | Postprocess plugin search dirs (only if `QAISERVE_ENABLE_POSTPROCESS`) |
| `IMSDK_POSTPROCESS_MODULES_DIR` | Directory of IMSDK `libml-postprocess-*.so` modules to bridge — no-op if absent (only if `QAISERVE_ENABLE_POSTPROCESS`) |
| `PIPELINES_DIR` / `PIPELINE_FACTORY_PLUGINS_DIR` | Pipeline JSON/coded-factory search dirs (only if `QAISERVE_ENABLE_PIPELINES`) |
