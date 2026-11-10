# qai-forge — Agent Orientation

C++17 SDK providing one transport-agnostic facade (`qai_forge::QaiForge`) for
generative (LLM/VLM) and predictive (classification/detection/segmentation)
inference on Qualcomm platforms. Consumed by `../responses` and `../QAIServe`
via `find_package(qai_forge)`.

Read `skills/*/SKILL.md` for step-by-step extension procedures; this file is
orientation only.

## Four-layer architecture

```
Layer 1 (outside this repo): HTTP/gRPC/D-Bus servers, language bindings
Layer 2: QaiForge facade + InferenceScheduler (WarmModelPool / PredictiveModelPool)
Layer 3: dlopen-loaded plugins — Backend+Orchestrator (generative), Backend (predictive),
         ModelAdapter (prompt/tool-calling), VisionPreprocessAdapter (patch tensor layout)
Layer 4: Worker subprocesses (fork/exec) that link the actual native SDK (libGenie,
         libllama, QNN/SNPE/LiteRT) — isolates native-SDK crashes from the host process
```

**Invariant: never link a native inference SDK directly into `libqai_forge.so`
or any plugin `.so`.** All native SDK linkage lives in worker binaries
(`src/worker/*/main.cpp`), talked to via IPC (`qai_forge/worker/InferenceEvents.h`
— `IPCTokenEvent`/`IPCDoneEvent`/`IPCErrorEvent`/`IPCReadyEvent`).

## Source layout

```
include/qai_forge/     PUBLIC headers — stable ABI, installed via find_package
internal/qai_forge/    INTERNAL headers — scheduler, device placement; never installed
src/                   Implementation for both public + internal headers
lib/                    genai-lib: thin C++ wrappers around native SDKs (llm-engine.hpp etc.)
api/                    api/grpc/qai_forge.proto, api/dbus/*.xml — wire schemas
bindings/{python,go,rust}/  FFI bindings, each with examples/01..05_*
examples/c++/           Runnable end-to-end C++ examples
scripts/build.sh        Coordinates dependency builds + CMake configure/build
```

## Build

```bash
cmake -S qai-forge -B qai-forge/build \
    -DNLOHMANN_JSON_SOURCE_DIR=<pre-fetched nlohmann/json> \
    -DSTB_SOURCE_DIR=<pre-fetched stb> \
    -DQAI_FORGE_BUILD_GENIE=ON -DGENIE_INCLUDE_PATH=... -DGENIE_LIB_PATH=... \
    -DQAI_FORGE_BUILD_LLAMACPP=ON -DLLAMACPP_INCLUDE_PATH=...
cmake --build qai-forge/build -j$(nproc)
```

`NLOHMANN_JSON_SOURCE_DIR`/`STB_SOURCE_DIR` are **mandatory** — FetchContent
does not pull from network at configure time by design; pre-fetch and pass
the path. `MINJA_SOURCE_DIR` is additionally required if
`QAI_FORGE_BUILD_LITERT_LM` or `QAI_FORGE_BUILD_GENIE` is ON.

All optional runtime support is gated by `QAI_FORGE_BUILD_*` flags (all default
OFF except `QAI_FORGE_BUILD_ADAPTER_QWEN`/`_GEMMA`/`_WORKERS`/`_TOPOLOGY_PROBE`,
which default ON). Multiple flags can be combined — resulting plugins install
side-by-side under `lib/qai-forge/plugins/`.

## Plugin ABI — the four extension points

Every plugin is a standalone `.so` exporting two `extern "C"` functions
(`qai_forge_plugin_abi_version()`, `qai_forge_register_plugin(PluginRegistry&)`),
discovered via `dlopen()` by `PluginLoader::loadAll()` at `QaiForge::start()`.
See `include/qai_forge/plugin/PluginRegistry.h` for the registration API.

| Extension point | Interfaces | Registered via | In-tree example |
|---|---|---|---|
| Generative backend+orchestrator | `IGenerativeBackend` + `IGenerativeOrchestrator` | `registry.registerGenerative(name, {create_backend, create_orchestrator})` | `qaiforge_plugin_llamacpp` |
| Predictive backend | `IInferenceBackend` only (no orchestrator — stateless) | `registry.registerPredictive(name, {create_backend})` | `qaiforge_plugin_qnn` |
| Model adapter (prompt/tool-calling) | `ModelAdapter` | `registry.registerModelAdapter({matches, create, priority})` | `qaiforge_plugin_adapter_qwen` |
| Vision preprocess adapter (patch tensor layout) | `VisionPreprocessAdapter` | `registry.registerVisionAdapter({matches, create, priority})` | `QwenVisionPreprocessAdapter` |

**Footgun:** `QAI_FORGE_PLUGIN_ABI_VERSION` (`PluginRegistry.h`) must be bumped
whenever any plugin-ABI-surface header changes (listed exhaustively in that
file's comment) — there is **no automated enforcement**. Treat any PR
touching those headers as incomplete unless it bumps the version string.

See `skills/add-generative-backend-plugin/SKILL.md` (new native inference
engine, e.g. ExecuTorch), `skills/add-custom-orchestrator/SKILL.md` (custom
prompt/reasoning/memory logic reusing an *existing* backend, e.g. llama.cpp),
`skills/add-predictive-backend-plugin/SKILL.md` (new predictive runtime,
e.g. ONNX Runtime), and `skills/add-model-adapter/SKILL.md` for step-by-step
procedures.

## Extensions (optional, separate from libqai_forge.so)

`extensions/postprocess/` and `extensions/pipelines/` are reusable optional
packages, each its own CMake target (`qai_forge::postprocess_extensions`,
`qai_forge::pipeline_extensions`), never folded into `QAI_FORGE_SOURCES` —
`libqai_forge.so` has no postprocess or pipeline source compiled into it.

- **Postprocessing** (decoding Predictive AI raw tensors into structured
  JSON — detection boxes, segmentation masks, keypoints, classification
  scores) and pipeline-stage tensor **transforms** live in
  `extensions/postprocess/` (`postproc_abi::IPostprocess` /
  `postproc_abi::ITransform`, dlopen-loaded by `PostprocessRegistry`).
  Also bridges externally-installed IMSDK postprocess modules
  (`libml-postprocess-*.so`) into the same registry — see
  `skills/add-postprocess-plugin/SKILL.md`.
- **Pipelines** (multi-stage inference graphs chaining model inference,
  transforms, map/repeat loops) live in `extensions/pipelines/`
  (`PipelineSpec` DTOs, graph compilation/execution, `PipelineRegistry`) —
  gated behind `QAI_FORGE_BUILD_PIPELINE_EXTENSIONS` (default OFF). See
  `skills/add-pipeline/SKILL.md`.

Both extensions are consumed by QAIServe as optional HTTP-route-adding
CMake options (`QAISERVE_ENABLE_POSTPROCESS`, `QAISERVE_ENABLE_PIPELINES`)
— see `../QAIServe/CLAUDE.md`.

## Key runtime env vars

| Variable | Purpose |
|---|---|
| `GENAI_MODELS_DIR` | Root scanned by `ModelConfigManager::scanModelBundles()` |
| `QAI_FORGE_PLUGIN_DIR` | Overrides plugin search dir (default `/usr/lib/qai-forge/plugins`) |
| `MAX_ACTIVE_MODELS` / `MODEL_IDLE_TIMEOUT_SECONDS` / `MAX_REPLICAS_PER_MODEL` | Scheduler tuning |
| `GENAI_CONTEXT_CAPPING` | Caps every model's context window (`-1` disables) |

## Model discovery

Models are discovered from disk, not hardcoded. Supported bundle formats:
`metadata.json` (preferred), legacy `model_config.json`, `geniex.json`,
`hf_manifest.json`, or bare `.gguf`/`.litertlm` files (auto-discovered, no
manifest needed). Model id convention: `{model_id}-{runtime}-{precision}`.

## Design invariants worth remembering

- The orchestrator never talks to the worker directly — only through
  `IGenerativeBackend`.
- The backend never knows about conversation memory, scheduling, or sessions
  beyond what's passed explicitly — all of that lives in orchestrator/scheduler layers.
- Device placement (`ExecutionPlan`/`RuntimeId`/`ResourceClaim`) is
  internal-only — not part of the public plugin ABI. A third-party backend
  implementing only `IGenerativeBackend` can never participate in placement.
- Reasoning/"thinking" detection is **explicit opt-in only**
  (`genie.supports_thinking` in bundle metadata) — never inferred from model name.
