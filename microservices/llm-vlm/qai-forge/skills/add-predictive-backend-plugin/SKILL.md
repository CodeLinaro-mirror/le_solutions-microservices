---
name: add-predictive-backend-plugin
description: Use when adding a new predictive AI runtime/backend to qai-forge (classification/detection/segmentation) — e.g. integrating ONNX Runtime or a similar embeddable tensor-inference SDK alongside QNN/SNPE/LiteRT. Covers implementing IInferenceBackend, the plugin entry point, and CMake wiring. Predictive backends are simpler than generative ones — no orchestrator, no sessions.
---

# Adding a new predictive backend plugin

Predictive backends are **stateless** — no sessions, no conversation memory,
no orchestrator half. They register only a backend factory. Use
`src/backend/plugins/QnnPluginEntry.cpp` + `QNNBackend.cpp` (or
`SnpePluginEntry.cpp`/`LiteRTPluginEntry.cpp`) as the reference
implementation. **ONNX Runtime** is a good concrete example of a new
predictive runtime to integrate this way — it's an embeddable native C++
inference engine with its own session/tensor API, fitting the same
worker-subprocess pattern as the in-tree predictive backends.

## 1. Implement `qai_forge::IInferenceBackend`

Header: `include/qai_forge/backend/IInferenceBackend.h`. This interface is
tensor-in/tensor-out — see `include/qai_forge/dto/TensorDTOs.h` for
`InputTensor`/`OutputTensor`/`TensorInferenceRequest`/`TensorInferenceResponse`.

Required methods:
- `name()` — human-readable name for logging
- `initialize(model_id, model_file)` — load a model, throws on failure
- `infer(const SegmentedTensorInferenceRequest&)` — run inference from
  non-owning tensor segments
- `prepareWorkerRequest(...)` — write input bytes into backend-owned shared
  memory, return a compact worker IPC request
- `isHealthy()` — report worker health
- `shutdown()` — graceful shutdown

Like generative backends, **never link the native SDK directly** if it will
live in `qai_forge.so` proper — predictive backends either `dlopen()` their
native library at runtime inside a worker subprocess (QNN/SNPE pattern) or
link a C API shared library directly in the worker binary (LiteRT pattern).
Either way, the backend class itself talks to the worker over IPC via
`PredictiveWorkerChannel`/`PredictiveWorkerProcessPool`
(`src/worker/PredictiveWorkerChannel.cpp`,
`src/worker/PredictiveWorkerProcessPool.cpp`) and shares tensor data via
`PredictiveSharedMemory` (`src/backend/PredictiveSharedMemory.cpp`) — a
`memfd_create()`-backed zero-copy region. You generally reuse this existing
shared infrastructure rather than reimplementing IPC/shm from scratch.

### 1b. Your worker's `main()` MUST install SIGTERM/SIGINT handlers — not optional

Same requirement as generative workers (see
`add-generative-backend-plugin/SKILL.md` §4a for the full pattern/rationale)
— every predictive worker binary's command-dispatch loop (`select()`-based
in the QNN/SNPE/LiteRT/ONNX Runtime pattern) must distinguish an
interrupted `select()`/`read()` (`EINTR`) from a genuine
timeout/EOF/fatal error, and must install `SIGTERM`/`SIGINT` handlers that
set a `g_shutdown_requested` flag rather than letting the signal's default
disposition kill the process immediately. This is **not hypothetical** —
all of `litert`, `onnxrt`, `qnn`, and `snpe`'s worker `main.cpp` files
lacked this until a real audit found it; skipping it means `select()`
returning `-1`/`EINTR` on any interrupting signal falls into the same
fatal-error branch as a true timeout, so a signal that should trigger
graceful `teardownAllModels()` (freeing every resident model's shared
memory and native engine) instead can race with or skip that cleanup
depending on the signal's default disposition. Verify by sending `SIGTERM`
directly to the worker PID while at least one model is loaded, and
confirming `teardownAllModels()` ran (not an abrupt process kill) via logs.

## 2. Write the plugin entry point

New file `src/backend/plugins/<Name>PluginEntry.cpp`:

```cpp
#include "qai_forge/backend/<Name>Backend.h"
#include "qai_forge/plugin/PluginRegistry.h"
#include <memory>

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::PredictiveEntry entry;
    entry.create_backend = []() -> std::unique_ptr<qai_forge::IInferenceBackend> {
        return std::make_unique<<Name>Backend>();
    };
    registry.registerPredictive("<runtime_name>", std::move(entry));
}
```

No orchestrator factory — `PluginRegistry::validateRegistrations()` only
checks generative entries for the backend/orchestrator pairing; predictive
entries need only the backend.

**Register every runtime-name alias you want to support as a separate
`registerPredictive()` call.** Unlike generative runtimes,
`ModelConfigManager::normalizeRuntime()`'s alias table only covers
generative names (`genie`/`qairt`, `llama`/`llamacpp`, `litertlm`/`litert_lm`)
— it does **not** touch predictive runtime names at all. Each in-tree
predictive plugin instead registers multiple literal strings directly, e.g.:

```cpp
// QnnPluginEntry.cpp
registry.registerPredictive("qnn", entry);
registry.registerPredictive("qnn_context_binary", std::move(entry));

// SnpePluginEntry.cpp
registry.registerPredictive("snpe", entry);
registry.registerPredictive("qnn_dlc", std::move(entry));
```

So if you want a model bundle to be able to say `"runtime": "<alias>"` for
any alias spelling, call `registerPredictive("<alias>", ...)` once per
alias in your own plugin entry — there is no central alias table to lean on.

## 3. Wire up CMakeLists.txt

In the top-level `CMakeLists.txt`:

1. Add `option(QAI_FORGE_BUILD_<NAME> "Build <Name> predictive backend + worker" OFF)`.
2. Add a plugin target block (copy `qaiforge_plugin_qnn`'s block) linking
   `qai_forge` PRIVATE.
3. Add a worker-binary target block (copy the `qnn-inference-worker` or
   `litert-inference-worker` block, depending on whether your SDK is
   dlopen'd at runtime or link-time).
4. If dlopen'd at runtime (QNN/SNPE pattern), the worker only needs `dl` —
   no SDK library at link time. If link-time (LiteRT pattern), use
   `find_library()` to locate the C API `.so` and add a
   `<NAME>_INCLUDE_PATH` cache variable.
5. Add the directory-scoped compile definition
   `add_compile_definitions(QAI_FORGE_BUILD_<NAME>)` **unconditionally when
   the backend .cpp is compiled into `qai_forge.so`** (not gated on
   `QAI_FORGE_BUILD_WORKERS`) — see how `QAI_FORGE_BUILD_SNPE`/`_LITERT`/`_QNN`
   are defined outside the `AND QAI_FORGE_BUILD_WORKERS` block in the
   top-level CMakeLists.txt, so `QaiForge::supportedRuntimes()` stays
   accurate even when `QAI_FORGE_BUILD_WORKERS=OFF`.

## 4. Declare tensor specs in model bundles

A predictive model's `metadata.json` must declare `input_specs`/`output_specs`
(name/shape/dtype, optionally quantization params) so
`ModelConfigManager` can validate requests — see `ModelTensorSpec` in
`include/qai_forge/managers/ModelConfigManager.h`.

## 5. Verify

- Build with `QAI_FORGE_BUILD_<NAME>=ON`.
- Confirm `qaiforge_plugin_<name>.so` lands under `lib/qai-forge/plugins/`.
- Call `QaiForge::getInstance().supportedRuntimes()` — your runtime should
  appear in the `"predictive"` list.
- Test via `infer()`/`QaiForge::infer()` with a `TensorInferenceRequest`,
  checking `TensorInferenceResponse::stats.backend_name` matches your
  backend's `name()`.
