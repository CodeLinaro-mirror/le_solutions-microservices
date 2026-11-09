---
name: add-custom-orchestrator
description: Use when you want a different prompt-assembly/reasoning-budget/conversation-memory strategy for a runtime qai-forge already supports — e.g. a custom orchestrator for the existing llama.cpp or GenIE backend — without writing a new backend or worker subprocess. Covers reusing an existing in-tree backend class and the registration-name pitfalls to avoid.
---

# Adding a custom orchestrator for an existing backend

Use this when the **backend/worker you already have is fine** (e.g.
`LlamaCppBackend` + `llamacpp-inference-worker`) but you want different
**prompt assembly, reasoning-budget calculation, context eviction, or
conversation-memory behavior** than the in-tree orchestrator provides. This
is a narrower, more common need than
`add-generative-backend-plugin/SKILL.md`, which is for adding support for a
brand-new native inference engine (e.g. ExecuTorch, ONNX Runtime) that needs
its own backend + worker subprocess.

## Important: this is an in-tree extension point

Concrete backend classes (`LlamaCppBackend`, `GenIEBackend`,
`LiteRTLMBackend`) live under `internal/qai_forge/backend/`, **not** the
public `include/` tree — only the abstract `qai_forge::IGenerativeBackend`
interface is public. To reuse an existing backend class directly (rather
than reimplementing worker IPC from scratch), your orchestrator plugin must
be built **in-tree**, as part of qai-forge's own CMake build — the same way
`qaiforge_plugin_adapter_qwen` is, with access to `internal/` via
`target_include_directories`. A true out-of-tree third-party `.so` cannot
`#include` `LlamaCppBackend.h`.

## 1. Implement `qai_forge::IGenerativeOrchestrator` only

Header: `include/qai_forge/orchestration/IGenerativeOrchestrator.h`. You do
**not** implement a new backend — you reuse the existing one unmodified.

```cpp
// src/orchestration/plugins/MyLlamaCppOrchestrator.cpp (or wherever you add it)
class MyLlamaCppOrchestrator : public qai_forge::IGenerativeOrchestrator {
public:
    qai_forge::OrchestratorCapabilities capabilities() const override {
        // Override only if your memory/post-turn behavior differs from
        // LlamaCppOrchestrator's defaults.
        return {};
    }

    std::unique_ptr<qai_forge::PreparedGenerationState> prepare(
        const CreateChatCompletionRequest& request,
        const qai_forge::ConversationMemorySnapshot& memory,
        const std::string& session_id) const override {
        // Your own prompt assembly / reasoning budget / eviction logic here.
        ...
    }

    StandardResponse execute(
        const qai_forge::GenerationJobInfo& info,
        qai_forge::PreparedGenerationState& prepared,
        qai_forge::IGenerativeBackend& backend,
        std::function<void(const StreamChunk&)> on_token) const override {
        // Call backend.generate()/generateVlm() — same backend interface
        // LlamaCppOrchestrator itself calls. Your orchestrator never talks
        // to the worker directly, only through this interface.
        ...
    }

    // Override postTurn() only if you want different summarization/memory
    // behavior than LlamaCppOrchestrator's.
};
```

Study `src/orchestration/LlamaCppOrchestrator.cpp` as your reference for
what a real `prepare()`/`execute()` implementation looks like against this
backend's capabilities (sampling params, tool-call formatting via
`ModelAdapter`, etc.).

## 2. Register under a NEW runtime name — do not overwrite the existing one

`PluginRegistry::registerGenerative(runtime_name, entry)` does a **silent
map overwrite** (`generative_[runtime] = std::move(entry);` in
`PluginRegistry.cpp`) — the last plugin to register for a given
`runtime_name` wins, with **no warning logged**. Relying on this to
"override" `"llamacpp"` is fragile: `PluginLoader::loadAll()` enumerates
plugin `.so` files via `readdir()` (`PluginLoader.cpp`), whose order is
**filesystem-dependent, not alphabetical or load-time-controllable** —
you cannot reliably guarantee your plugin registers after the original.

**Recommended approach: register under a distinct new runtime name** (e.g.
`"llamacpp_custom"`) that reuses the existing backend's `create_backend`
factory but points `create_orchestrator` at your new class:

```cpp
// src/orchestration/plugins/MyLlamaCppOrchestratorPluginEntry.cpp
#include "qai_forge/backend/LlamaCppBackend.h"   // internal header — in-tree only
#include "qai_forge/orchestration/MyLlamaCppOrchestrator.h"
#include "qai_forge/plugin/PluginRegistry.h"

extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::GenerativeEntry entry;
    entry.create_backend = []() -> std::unique_ptr<qai_forge::IGenerativeBackend> {
        return std::make_unique<LlamaCppBackend>();   // reuse unchanged
    };
    entry.create_orchestrator = []() -> std::shared_ptr<qai_forge::IGenerativeOrchestrator> {
        return std::make_shared<MyLlamaCppOrchestrator>();   // your new logic
    };
    registry.registerGenerative("llamacpp_custom", std::move(entry));
}
```

Then point the model bundles that should use your orchestrator at
`"runtime": "llamacpp_custom"` in their `metadata.json` instead of
`"llamacpp"` — `ModelConfigManager::normalizeRuntime()` passes unrecognized
runtime strings through unchanged, so a new name routes correctly without
any qai-forge core change. Bundles still using `"llamacpp"` continue to get
the original `LlamaCppOrchestrator` untouched.

> **If you genuinely want to replace the behavior for every model currently
> using `"llamacpp"`** (not just add an alternative), the only clean way is
> to edit `LlamaCppPluginEntry.cpp` itself to construct your orchestrator
> class instead of `LlamaCppOrchestrator` — don't rely on registration-order
> override. This is a deliberate core-behavior change, not an additive
> extension, and should be reviewed as such.

## 3. Wire up CMakeLists.txt

Add your new `.cpp` files to a plugin target, modeled on an existing
`qaiforge_plugin_*` block in the top-level `CMakeLists.txt` (e.g.
`qaiforge_plugin_llamacpp`'s block) — same include dirs (`include/`,
`internal/`), same `qai_forge` PRIVATE link, same
`${QAI_FORGE_PLUGIN_INSTALL_SUBDIR}` install destination. You do not need a
new `QAI_FORGE_BUILD_*` option unless you want this orchestrator to be
independently toggleable — it can simply be gated the same way as the
backend it reuses (e.g. `if(QAI_FORGE_BUILD_LLAMACPP)`).

## 4. Verify

- Build; confirm your plugin `.so` appears under `lib/qai-forge/plugins/`.
- Check `PluginRegistry::validateRegistrations()` logs no warning for your
  new runtime name (it would warn if you registered only the orchestrator
  half without reusing `create_backend`).
- Send a request against a model bundle with
  `"runtime": "llamacpp_custom"` and confirm your `prepare()`/`execute()`
  logic runs (add temporary logging to confirm) while a sibling bundle
  still using `"runtime": "llamacpp"` continues to use the original
  `LlamaCppOrchestrator` unaffected.
