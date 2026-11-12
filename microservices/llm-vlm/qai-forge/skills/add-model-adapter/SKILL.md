---
name: add-model-adapter
description: Use when adding support for a new model family's prompt conventions, tool-calling format, or vision patch-tensor layout in qai-forge — e.g. a new LLM/VLM family that needs custom system-prompt construction, tool-call parsing, or image patch ordering. Covers the two separate ModelAdapter and VisionPreprocessAdapter extension points.
---

# Adding a new model adapter

qai-forge has **two separate, independently-registered** extension points
for model-family-specific behavior. They are easy to confuse but operate on
different data at different pipeline stages — do not assume you need both.

| Extension point | Operates on | When you need it |
|---|---|---|
| `ModelAdapter` | Structured chat **messages** (JSON) + raw text model output | New tool-calling syntax, system-prompt injection, or image-reference-in-prompt rewriting |
| `VisionPreprocessAdapter` | Decoded, normalized **image tensor** (CHW float array) | New VLM family needs a different patch-tensor ordering for its image encoder |

Use `src/adapters/plugins/QwenAdapterPluginEntry.cpp` (registers both
`Qwen3Adapter`/`Qwen25Adapter` as `ModelAdapter`s and
`QwenVisionPreprocessAdapter` as a `VisionPreprocessAdapter`) as the
reference implementation. Most new model families only need `ModelAdapter`
— `VisionPreprocessAdapter` is only needed if the family's image encoder
requires non-default patch ordering (today only Qwen does; everything else
uses `DefaultVisionPreprocessAdapter`'s row-major layout).

## 1. If you need a new prompt/tool-calling convention: implement `ModelAdapter`

Header: `include/qai_forge/adapters/ModelAdapter.h`. Required overrides:

- `preprocessVision(messages, chat_template, extra_images)` — rewrites
  `image_url` content parts into model-specific inline markers. **Operates
  on message JSON, never on pixel data.** Non-vision models should return
  messages unchanged.
- `formatToolInstructions(tools)` — builds the system-prompt injection
  describing available tools.
- `parseToolCalls(response_text)` (and optionally the
  `parseToolCalls(response_text, tools)` overload for schema-guided
  recovery/name validation) — extracts tool calls from raw model text output.
- `formatToolResponse(tool_results)` — formats tool results for a
  continuation turn.
- `buildSystemPrompt(chat_template, user_system, tools)` — combines the
  user's system message with model-specific injections.
- `adapterName()` — family name for logging.

Optional overrides: `supportsVision()`, `supportsToolCalling()`,
`toolCallStartMarker()` (the substring, e.g. `<tool_call>`, that marks where
a streaming orchestrator must stop forwarding raw tokens and start
buffering until the full tool-call payload can be parsed — independent of
`supportsToolCalling()`, which can be true while this returns `""`),
`preprocessAudio()`, `multimodalRuntimeOrder()`.

Study `Qwen3Adapter`/`Qwen25Adapter`/`GemmaAdapter` for concrete
implementations across different tool-call syntaxes (Hermes-style
`<tool_call>` JSON, bare JSON, LiteRT-LM function-calling grammar), and
`LFM2Adapter`/`MistralAdapter` for two more: a non-JSON Python-call-style
grammar parsed via a custom recursive-descent parser (`func(key="value")`),
and an unterminated marker (`[TOOL_CALLS]`) whose JSON array's own closing
bracket is the only terminator.

### DefaultAdapter is a non-removable fallback — scope your `matches()` predicate precisely

Any model with no dedicated adapter falls back to `DefaultAdapter`'s
generic `<|tool_call|>` scan. Scope `matches()` as narrowly as the real
naming convention allows (e.g. `"lfm"`, `"mistral"`/`"ministral"`) —
over-matching would hijack some other family that works "by luck"
against the fallback.

### Registering an adapter is necessary but NOT sufficient — verify the orchestrator actually calls it

A real bug: `LlamaCppOrchestrator::execute()` had its own hardcoded
tool-call delimiter, silently ignoring every registered `ModelAdapter`.
Adding/fixing an adapter does nothing if the orchestrator never calls
`ModelAdapterFactory::getAdapter()`. Trace the call path for your target
orchestrator and confirm it actually calls
`parseToolCalls()`/`toolCallStartMarker()` before trusting a new adapter.

## Thinking / reasoning support

`ModelAdapter` has:
- `supportsThinking()` — does this model family have a reasoning channel.
- `thinkingStartTag()`/`thinkingEndTag()` — single best-guess tag pair.
- `thinkingTagCandidates()` — ordered list of candidate tag pairs,
  most-likely-correct first.

**Prefer `thinkingTagCandidates()` over the single-value getters** when
more than one convention is plausible. Real example: `LFM2Adapter`
originally hardcoded `"<|cot_start|>"` from a GGUF header dump, but live
inference on `LFM2.5-1.2B-Thinking-Q8_0-llamacpp` showed the real output
uses `"<think>...</think>"`. A model-id match alone can't distinguish
different builds of "the same family" that use different tags.

**Who calls this:**
- `GenieOrchestrator`/`LiteRTLMOrchestrator` never call these members —
  they read `ModelConfig::supports_thinking`/`thinking_start_tag`/
  `thinking_end_tag`, populated from bundle `metadata.json`
  (`genie.supports_thinking`, `genie.thinking.start_tag/end_tag`).
- `thinkingTagCandidates()` only serves bare-file auto-discovery (`.gguf`,
  in `ModelConfigManager::scanModelBundles()`). For each file,
  `ModelConfigManager` tries each candidate against that file's own GGUF
  vocab (`GgufMetadataReader::hasVocabToken`) and uses the first match.
- `LlamaCppOrchestrator` itself reads `ModelConfig` like the others — it
  never queries the adapter for thinking directly.

If your model family ships real bundle metadata, you don't need to touch
`ModelAdapter` for thinking at all — just document the required
`genie.supports_thinking`/`genie.thinking.{start_tag,end_tag}` fields.

## 2. If you need a new patch-tensor layout: implement `VisionPreprocessAdapter`

Header: `include/qai_forge/adapters/VisionPreprocessAdapter.h`:

```cpp
class VisionPreprocessAdapter {
    virtual std::vector<float> preprocessPatches(
        const std::vector<float>& chw_data, int width, int height,
        const VisionPreprocessConfig& config) const = 0;
    virtual std::string getName() const = 0;
};
```

This is invoked as the **final step** of
`ImageUtils::preprocessImage()` (decode → letterbox → floor-to-factor →
resize → normalize → **your patch reordering**). Output is a flat `L * D`
array where `L = (W/patch_size)*(H/patch_size)` and
`D = C * temporal_patch_size * patch_size²`. See
`QwenVisionPreprocessAdapter` (block-major ordering for windowed attention)
vs. `DefaultVisionPreprocessAdapter` (row-major) for the contrast.

## 3. Register with `PluginRegistry`

Both registries use the same `{matches, create, priority}` shape. Create
`src/adapters/plugins/<Name>AdapterPluginEntry.cpp`:

```cpp
extern "C" const char* qai_forge_plugin_abi_version() {
    return QAI_FORGE_PLUGIN_ABI_VERSION;
}

extern "C" void qai_forge_register_plugin(PluginRegistry& registry) {
    PluginRegistry::ModelAdapterEntry model_entry;
    model_entry.name = "<Name>Adapter";
    model_entry.priority = 10;  // higher wins when multiple entries match
    model_entry.matches = [](const std::string& id) {
        return id.find("<model_family_substring>") != std::string::npos;
    };
    model_entry.create = []() { return std::make_shared<<Name>Adapter>(); };
    registry.registerModelAdapter(std::move(model_entry));

    // Only if you also implemented VisionPreprocessAdapter:
    PluginRegistry::VisionAdapterEntry vision_entry;
    vision_entry.name = "<Name>VisionPreprocessAdapter";
    vision_entry.priority = 10;
    vision_entry.matches = model_entry.matches;  // or a different predicate
    vision_entry.create = []() { return std::make_shared<<Name>VisionPreprocessAdapter>(); };
    registry.registerVisionAdapter(std::move(vision_entry));
}
```

**Resolution is independent per-registry** — a `model_id` resolving to your
`ModelAdapter` does not imply it resolves to any particular
`VisionPreprocessAdapter`, and vice versa. If a model needs a non-default
value for only one, register only that entry; the other extension point
falls back to its always-available `Default*Adapter`.

**Priority matters for overlapping substrings** — e.g. Qwen3 is registered
at higher priority than Qwen2.5 so a `model_id` that could match
both "qwen3" and a broader "qwen2.5"-adjacent pattern resolves to the more
specific adapter. Set priority deliberately if your `matches()` predicate
could overlap with an existing adapter's.

## 4. Wire up CMakeLists.txt

Add an `option(QAI_FORGE_BUILD_ADAPTER_<NAME> ...)` (default ON, matching
`QAI_FORGE_BUILD_ADAPTER_QWEN`/`_GEMMA`) and a plugin target block in the
top-level `CMakeLists.txt`, modeled on the `qaiforge_plugin_adapter_qwen`
block — links `qai_forge` PRIVATE, no native SDK dependency, installs to
`${QAI_FORGE_PLUGIN_INSTALL_SUBDIR}`.

## 5. Verify

- Build with your new flag ON; confirm `qaiforge_plugin_adapter_<name>.so`
  lands under `lib/qai-forge/plugins/`.
- Confirm `PluginRegistry::registeredModelAdapters()`/
  `registeredVisionAdapters()` lists your adapter name after startup.
- Send a chat completion request with a `model_id` matching your
  `matches()` predicate and confirm tool-call/system-prompt behavior is as
  expected (and, if applicable, that vision requests use your patch layout).
