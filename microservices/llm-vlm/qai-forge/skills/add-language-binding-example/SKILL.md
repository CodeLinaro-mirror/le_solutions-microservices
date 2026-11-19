---
name: add-language-binding-example
description: Use when adding a new runnable example to the Python/Go/Rust/C++ bindings' examples/ directories for qai-forge — e.g. demonstrating a new API feature or capability for SDK consumers. Covers the naming convention and per-language scaffolding shared across all four binding example sets.
---

# Adding a new language-binding example

qai-forge ships parallel, numbered example sets across four language
surfaces, all calling the same underlying C API
(`include/qai_forge/c_api/qai_forge_c_api.h`):

```
examples/c++/0N_<name>/main.cpp
bindings/python/examples/0N_<name>.py
bindings/go/examples/0N_<name>/
bindings/rust/examples/0N_<name>.rs
```

Current numbering: `01_simple_chat`, `02_streaming_chat`, `03_reasoning`,
`04_multi_turn`, `05_sampling_params` (C++ additionally has `03_multi_turn`,
`04_reasoning`, `05_vlm`, `06_tool_calling`, `07_priority` — check
`examples/c++/` for the current full list before picking a number). When
adding a new example, pick the next free number and add it consistently to
**as many of the four language dirs as make sense** for the feature being
demonstrated — not every feature needs all four, but check whether the
repo's convention is to keep all four in lockstep before adding to only one.

## 1. C++ example

Add `examples/c++/0N_<name>/main.cpp`, and add it to
`examples/c++/CMakeLists.txt`'s example list. Structure mirrors
`01_simple_chat/main.cpp`:
1. `qai_forge::QaiForge::getInstance().start()`
2. `ModelConfigManager::getInstance().scanModelBundles()`
3. Validate model exists via `validateModel()`
4. Build the relevant DTO (`CreateChatCompletionRequest` /
   `qai_forge::GenerateOptions` / etc.)
5. Call `generate()`/`generateStream()`/`infer()`, catching
   `qai_forge::GenAIException` specifically before `std::exception`
6. `qai_forge::QaiForge::getInstance().shutdown()` — always, even on error paths

## 2. Python example

Add `bindings/python/examples/0N_<name>.py`, following
`bindings/python/examples/_common.py`'s shared setup helpers (model
resolution from argv/env, `QaiForge()` instantiation). Pattern:
```python
from qai_forge import QaiForge
llm = QaiForge()
llm.start()
llm.scan_models()
# ... demonstrate the feature ...
llm.shutdown()
```

## 3. Go example

Add `bindings/go/examples/0N_<name>/main.go` as its own package directory
(Go examples are one-per-directory, not one-per-file, due to `package main`
+ `go.mod` module resolution). Update
`bindings/go/examples/README.md`'s example list.

## 4. Rust example

Add `bindings/rust/examples/0N_<name>.rs`. `cargo` auto-discovers files
under `examples/` — no `Cargo.toml` edit needed unless the example requires
a new dependency. Update `bindings/rust/examples/README.md`.

## 5. Update READMEs

Each binding's `examples/README.md` keeps a table/list of examples with a
one-line description — add your entry so the example is discoverable
without needing to browse the directory.

## 6. Verify

Build/run each added example against a real model bundle
(`GENAI_MODELS_DIR` pointing at a directory with at least one valid model)
and confirm it exits 0 and produces the expected output for both the
success path and, where relevant, a deliberately-triggered error path
(e.g. an invalid model id) to confirm error handling matches the pattern
used by the existing numbered examples.
