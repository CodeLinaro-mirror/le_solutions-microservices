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
| Postprocess plugins (`src/postproc/`, `postprocess-plugins/`) | Predictive AI output decoding (detection boxes, segmentation masks, keypoints, classification scores) into structured JSON, loaded via `PostprocRegistry` |

## Source layout

```
src/main.cpp                      Startup sequence (see below)
src/controllers/                  HTTP controllers: Responses, ChatCompletions, Models, Infer, Admin, SharedMemory
src/grpc/                         ChatServiceImpl, InferServiceImpl, GrpcErrorMapping
src/admin/                        AiHubClient, GenieXClient, HfDirectClient, ModelFetchJob, ModelAssetLock, DiskSpaceGuard
src/oip/                          OipDTOs, OipBinaryParser, MultipartParser
src/shm/                          SharedMemoryManager
src/postproc/                     PostprocRegistry, PostprocPlugin, PostprocAbiConvert — plugin loader
postprocess-plugins/              Built-in postprocess .so sources (qfd, qpd, yolov8, ssd-mobilenet, hrnet, deeplab-argmax)
src/mcp/, src/tools/, src/ws/     Same MCP/native-tool/WebSocket layer as responses/ (see ../responses/CLAUDE.md)
```

## Startup sequence (`src/main.cpp`)

1. `drop_privileges_and_bind_devices()`
2. `registerBeginningAdvice`:
   - Clean up orphaned download locks/partial ZIPs from a previous crash
     (`admin::cleanupOnStartup`)
   - `ModelConfigManager::scanModelBundles()`
   - **Load postprocess plugins** (`#include "postproc/PostprocRegistry.h"`):
     built-in dir (`POSTPROC_BUILTIN_PLUGINS_DIR`, default
     `/usr/lib/postproc_plugins`) first, then client-supplied dir
     (`POSTPROC_PLUGINS_DIR`, default `/mnt/work/plugins`) — a client
     plugin whose name collides with a built-in is skipped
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

## Extension points

- **Native MCP tools**: identical pattern to `responses` — see
  `../responses/skills/add-native-mcp-tool/SKILL.md` or
  `skills/add-native-mcp-tool/SKILL.md` (duplicated across both services).
- **Postprocess plugins** (decoding Predictive AI model outputs into
  structured JSON — detection boxes, segmentation masks, keypoints,
  classification scores): see `skills/add-postprocess-plugin/SKILL.md`.
  Deliberately dependency-free ABI (`postproc_abi::IPostprocess`,
  `include/postproc_abi/PostprocAbi.h`) — no other QAIServe/qai_forge types
  cross this boundary, so a client can build a plugin against only that one
  header + the same toolchain, no access to QAIServe source required.

## Key env vars (beyond `responses`'s)

| Variable | Purpose |
|---|---|
| `QAISERVE_PORT` | HTTP/WS port (falls back to `RESPONSES_PORT`, default 9002) |
| `GRPC_SERVER_PORT` | gRPC listener port (default 50051) |
| `QAISERVE_MAX_BODY_SIZE` | Max HTTP body bytes (default 16 MiB) |
| `QAISERVE_GRPC_MAX_MESSAGE_SIZE` | gRPC max send/receive message size (default 64 MiB — predictive tensor outputs can exceed gRPC's 4 MiB built-in default) |
| `QAISERVE_ADMIN_TOKEN` | Enables `/admin/models/*` endpoints when set |
| `QAISERVE_ALLOW_CLIENT_SHM` | Set to `1` to enable `/v2/systemsharedmemory/*` |
| `POSTPROC_BUILTIN_PLUGINS_DIR` / `POSTPROC_PLUGINS_DIR` | Postprocess plugin search dirs — passed into `PostprocRegistry::loadDirectory()` at startup |
