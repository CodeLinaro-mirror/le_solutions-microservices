---
name: add-generative-backend-plugin
description: Use when adding a brand-new generative (LLM/VLM) native inference engine to qai-forge — e.g. integrating ExecuTorch or a similar embeddable C++ inference SDK alongside GenIE/llama.cpp/LiteRT-LM — including its own worker subprocess. Covers implementing IGenerativeBackend + IGenerativeOrchestrator, the plugin entry point, CMake wiring, and the worker-subprocess pattern.
---

# Adding a new generative backend plugin

Use this when integrating a **brand-new native inference engine** that qai-forge
doesn't support yet — e.g. ExecuTorch (PyTorch's edge-inference runtime,
has a C++ API, fits the same worker-subprocess pattern as llama.cpp). If you
instead just want a *different orchestrator* (prompt assembly / reasoning
budget / conversation memory) for a runtime qai-forge **already supports**
(e.g. a custom orchestrator reusing the existing `LlamaCppBackend`), use
`skills/add-custom-orchestrator/SKILL.md` instead — it's a much smaller
change with no new worker subprocess required.

A generative runtime plugin registers **two** factories under one runtime
name: a backend (talks to the worker subprocess) and an orchestrator
(model-family-agnostic prompt assembly / reasoning budget / context
eviction). Use `src/backend/plugins/LlamaCppPluginEntry.cpp` and
`LlamaCppBackend`/`LlamaCppOrchestrator` as the reference implementation
throughout this skill.

## 1. Implement `qai_forge::IGenerativeBackend`

Header: `include/qai_forge/backend/IGenerativeBackend.h`.

Required (pure-virtual) methods:
- `name()` — human-readable name for logging
- `capabilities()` — `BackendCapabilities` struct (VLM support, KV reuse, etc.)
- `ensureWorkerRunning(model_id, config_file, sampler_file)` — start/restart the worker subprocess
- `generate(...)` — text-only inference, invoking `on_token`/`on_done`/`on_error`
- `terminateWorker(force)` — stop the worker subprocess
- `isHealthy()` — report whether the worker is alive

Methods with sensible no-op defaults (override only if your backend supports
the feature): `generateVlm()`, `generateWithSession()`,
`onContextCompacted()`/`resetKvAsync()`/`saveKv()`/`restoreKv()`/`resetKv()`,
`sendAbort()`, `clearSession()`, `forceKillActiveWorker()`.

**Never link the native SDK directly into this class's compilation unit if
it will be part of `qai_forge.so` or a plugin `.so`.** Instead this class
talks to a worker subprocess over IPC (see step 4) — see any of
`GenIEBackend.cpp`/`LlamaCppBackend.cpp`/`LiteRTLMBackend.cpp` for the pattern.

## 2. Implement `qai_forge::IGenerativeOrchestrator`

Header: `include/qai_forge/orchestration/IGenerativeOrchestrator.h`.

```cpp
class IGenerativeOrchestrator {
    virtual OrchestratorCapabilities capabilities() const { return {}; } // optional override
    virtual std::unique_ptr<PreparedGenerationState> prepare(
        const CreateChatCompletionRequest&, const ConversationMemorySnapshot&,
        const std::string& session_id) const = 0;                        // required
    virtual StandardResponse execute(
        const GenerationJobInfo&, PreparedGenerationState&,
        qai_forge::IGenerativeBackend&, std::function<void(const StreamChunk&)>) const = 0; // required
    virtual std::optional<ConversationMemorySnapshot> postTurn(...) const { return std::nullopt; } // optional
};
```

- `prepare()` does prompt assembly, reasoning-budget calc, context eviction
  — define your own private subclass of `PreparedGenerationState` to carry
  state between `prepare()` and `execute()`/`postTurn()`.
- `execute()` calls `backend.generate()`/`generateVlm()` and assembles the
  `StandardResponse` — this is the **only** place the orchestrator talks to
  the backend; it never touches the worker directly.
- Only override `postTurn()` if you support conversation-memory
  summarization/fact-extraction; otherwise the default (`std::nullopt`) is correct.
- If your orchestrator is stateless (no private per-turn memory), override
  `capabilities()` to set `requires_conversation_memory = false` so the
  scheduler skips beginning a memory turn for it.

## 3. Write the plugin entry point

New file `src/backend/plugins/<Name>PluginEntry.cpp`:

```cpp
#include "qai_forge/backend/<Name>Backend.h"
#include "qai_forge/plugin/PluginRegistry.h"
#include "qai_forge/orchestration/<Name>Orchestrator.h"
#include <memory>

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::GenerativeEntry entry;
    entry.create_backend = []() -> std::unique_ptr<qai_forge::IGenerativeBackend> {
        return std::make_unique<<Name>Backend>();
    };
    entry.create_orchestrator = []() -> std::shared_ptr<qai_forge::IGenerativeOrchestrator> {
        return std::make_shared<<Name>Orchestrator>();
    };
    registry.registerGenerative("<runtime_name>", std::move(entry));
}
```

`<runtime_name>` is the string that will appear in a model bundle's
`"runtime"` field (e.g. `"llamacpp"`, `"genie"`) — see
`ModelConfigManager`'s `normalizeRuntime()` if you want to support aliases.

## 4. Add the worker subprocess (Layer 4)

Backends never link the native SDK directly — they fork/exec a worker
binary (`src/worker/<name>/main.cpp`) that does, and communicate over IPC
(`qai_forge/worker/InferenceEvents.h`: `IPCTokenEvent`/`IPCDoneEvent`/
`IPCErrorEvent`/`IPCReadyEvent`). `InferenceWorkerManager`
(`src/worker/InferenceWorkerManager.cpp`) is the shared base class most
worker-management code should build on.

## 5. Wire up CMakeLists.txt

In the top-level `CMakeLists.txt`:

1. Add a new option: `option(QAI_FORGE_BUILD_<NAME> "Build <Name> generative backend + worker" OFF)`
2. Add a plugin target block (copy the `qaiforge_plugin_llamacpp` block as a
   template) — links `qai_forge` (PRIVATE), outputs to
   `${QAI_FORGE_PLUGIN_INSTALL_SUBDIR}`.
3. Add the worker-binary target block (copy the `llamacpp-inference-worker`
   block), gated on `QAI_FORGE_BUILD_<NAME> AND QAI_FORGE_BUILD_WORKERS`.
4. If your SDK requires its own include/lib path variables, declare
   `<NAME>_INCLUDE_PATH`/`<NAME>_LIB_PATH` cache variables following the
   `GENIE_INCLUDE_PATH`/`LLAMACPP_INCLUDE_PATH` pattern.

## 6. Bump the plugin ABI version

If you changed any header listed in `PluginRegistry.h`'s
`QAI_FORGE_PLUGIN_ABI_VERSION` comment (you normally won't just by adding a
new backend — only if you touched `IGenerativeBackend.h`,
`IGenerativeOrchestrator.h`, `PluginRegistry.h` itself, etc.), bump that
version string. Simply adding a new plugin that only *implements* the
existing interfaces does **not** require a bump.

## 7. Verify

- Build with your new `QAI_FORGE_BUILD_<NAME>=ON` flag.
- Confirm `qaiforge_plugin_<name>.so` appears under
  `lib/qai-forge/plugins/` after install.
- At process startup, check for `PluginRegistry::validateRegistrations()`
  warnings — it flags a registered backend with no matching orchestrator
  (or vice versa).
- Call `QaiForge::getInstance().supportedRuntimes()` and confirm your
  runtime name appears in the `"generative"` list.
