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

### 4a. Your worker's `main()` MUST install SIGTERM/SIGINT handlers — not optional

This is easy to skip with no build error and no obvious runtime symptom —
only an occasional leaked native-SDK resource (e.g. a Hexagon DSP session
never getting its graceful teardown) under specific timing. Every worker
binary's `main()` must:

1. Declare a `static volatile sig_atomic_t g_shutdown_requested = 0;` and a
   `handleTermSignal(int)` that only sets it (signal handlers may only call
   async-signal-safe functions).
2. Install it: `::signal(SIGTERM, handleTermSignal); ::signal(SIGINT, handleTermSignal);`
   (and `::signal(SIGPIPE, SIG_IGN);` since the parent may close the socket
   at any time).
3. In your blocking `read()`/`select()`-based IPC read loop, distinguish
   `EINTR` from a genuine EOF/timeout/fatal error:
   ```cpp
   ssize_t n = ::read(g_sock_fd, chunk, sizeof(chunk));
   if (n < 0 && errno == EINTR) {
       if (g_shutdown_requested) throw ShutdownRequested{};
       continue;
   }
   if (n <= 0) throw std::runtime_error("Socket closed (EOF)");
   ```
4. Catch `ShutdownRequested` in the main command-dispatch loop and fall
   through to the SAME cleanup path your `SHUTDOWN` IPC command uses
   (model/engine/session teardown) — not an abrupt `::_exit()`.

**Why this matters**: without it, a signal delivered from any source other
than the parent's own `SHUTDOWN` IPC message — a container runtime tearing
down the PID namespace, an external supervisor, or the parent's own
`InferenceWorkerManager::cleanupWorker()`/`PredictiveWorkerChannel` SIGTERM
escalation after a timeout — kills the process immediately via SIGTERM's
default (process-terminating) disposition, skipping your native SDK's
destructors entirely. For Hexagon-DSP-backed engines this means the real
FastRPC/session teardown (`htp_iface_stop()`, buffer `fastrpc_munmap()`,
etc.) never runs, which can poison the next worker's session on respawn.
See `src/worker/llamacpp/main.cpp` for the full reference implementation of
this pattern (including the `ShutdownRequested` exception type and the
`g_shutdown_requested`-checking read loop).

**Verify**: send `SIGTERM` directly to the worker's PID (not through the
parent) while it's idle AND while it's mid-`EXECUTE`, and confirm in logs
that it reaches your teardown code path, not an immediate kill.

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

## 5a. GenAIErrorCode classification — three independent decisions per error code

Your orchestrator's `execute()`/`prepare()` and your backend's `generate()`
`on_error` callback throw/surface `GenAIException(GenAIErrorCode, message)`
(`include/qai_forge/InternalDTOs.h`). `qai_forge::errors::ErrorCodeMapping.
{h,cpp}` is the **one place** that derives every transport- and
scheduler-facing decision from a `GenAIErrorCode` — if you introduce a new
code (or reuse an existing one in a new throw site), you must independently
confirm all three of its exhaustive (no `default:`) switch decisions, not
just add a case and move on:

1. **`httpStatusFor(code)`** — the HTTP status for the OpenAI-compatible
   wire envelope (400 client error, 500 internal, 502 upstream failure,
   503 unavailable, etc).
2. **`wireCodeFor(code)` / `errorTypeForHttpStatus(status)`** — the
   OpenAI-style `error.code` string and its 4xx/5xx wire-type bucket.
3. **`requiresBackendRecovery(code)`** — does this failure mean the
   backend/worker is in a state that must be force-unloaded and respawned
   before the next request, or is it still healthy and safe to reuse
   immediately? **This is NOT derivable from (1) or (2)** — do not assume
   "maps to 5xx" implies "backend needs recovery."

**Real bug this caused**: `TOOL_CALL_PARSE_FAILED` maps to HTTP 502 (the
model emitted something the orchestrator couldn't parse — reasonably
framed as "our fault"). But it is thrown in `LlamaCppOrchestrator::
execute()` (and identically in `GenieOrchestrator`/`LiteRTLMOrchestrator`)
**only after** the worker subprocess already finished generation
successfully and `backend.resetKvAsync()` was already issued — i.e. on an
already-healthy, already-resetting backend. It was originally classified
`requiresBackendRecovery() == true` "because it maps to a 5xx-ish status",
which caused `ModelRuntime::shouldRecoverBackend()` to force-unload
(`unloadBackend(force=true)`) a perfectly healthy worker on every
malformed tool call. `force=true` means an immediate SIGKILL (no graceful
IPC attempt — correctly so for genuine crash-recovery, where no IPC
round-trip is safe once a worker's internal state may be corrupted), so
the worker's native SDK destructors — including real Hexagon DSP FastRPC
session teardown (`htp_iface_stop()`, buffer `fastrpc_munmap()`, etc.) —
never ran. The kernel/driver was left to reclaim the dead process's DSP
buffer mappings asynchronously, and the *next* worker's own
`fastrpc_mmap()` calls on respawn collided with that still-settling state,
producing a storm of hundreds of `fastrpc_mmap failed` retries and
12-17 second latency spikes on the very next request. **The fix was a
single line**: `requiresBackendRecovery(TOOL_CALL_PARSE_FAILED)` from
`true` to `false`, with the rationale: *"Thrown after a successful
generation — backend is healthy, no recovery needed (and forcing one
risks a DSP re-mapping storm)."*

**Checklist for any new/changed GenAIErrorCode**:
- Is this error thrown before or after the backend/worker confirmed
  successful completion of its unit of work (e.g. after
  `on_done`/`resetKvAsync()` fired)? If after, the backend is healthy —
  `requiresBackendRecovery()` should almost certainly be `false`.
- Is this error thrown because the worker subprocess itself is confirmed
  or suspected corrupted/crashed/unresponsive? If so, `true` is correct.
- `requiresBackendRecovery()` is checked identically by
  `scheduler::ModelRuntime::shouldRecoverBackend()` (generative) and
  `scheduler::PredictiveModelRuntime::executorLoop()`'s catch block
  (predictive) — verify the consequence in whichever call site(s) your
  new code can actually reach.
- If `true`, trace `ModelRuntime::unloadBackend(force=true)` →
  `<Name>Backend::unloadModel(true)` →
  `InferenceWorkerManager::terminateWorker(true)` and confirm you actually
  want the immediate-SIGKILL, no-graceful-IPC consequence for this
  specific error condition.

**Verify**: grep for `requiresBackendRecovery(` call sites and confirm
your new code's classification produces the intended behavior in both;
reproduce the failure against a live backend and confirm via logs whether
a force-unload + respawn occurs.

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
