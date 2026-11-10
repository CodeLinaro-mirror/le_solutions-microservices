---
name: add-pipeline
description: Use when defining a new pipeline/ensemble (multi-stage inference graph chaining model inference, tensor transforms, map/repeat loops) via qai-forge's extensions/pipelines package, registering it with QAIServe's /v2/pipelines/* routes, or adding a new ITransform plugin used by a pipeline's transform stages. Covers the generic JSON PipelineSpec format and the IPipelineFactory coded-pipeline extension point.
---

# Adding a pipeline

Pipelines compose existing core inference APIs (`QaiForge::infer()`/
`generate()`) and reusable `postproc_abi::ITransform` stages into a
multi-step graph — e.g. detect → crop-transform → classify. Pipeline
graph compilation and execution live entirely in
`qai-forge/extensions/pipelines/` (an optional package, gated behind
`-DQAI_FORGE_BUILD_PIPELINE_EXTENSIONS=ON`, default OFF). QAIServe exposes
pipelines through optional HTTP routes gated behind
`-DQAISERVE_ENABLE_PIPELINES=ON` (which forces
`QAISERVE_ENABLE_POSTPROCESS=ON` transitively, since transform stages
resolve through the postprocess registry).

## 1. Define a pipeline spec (JSON)

A `PipelineSpec` has a name, declared root inputs, an ordered list of
stages, and a list of produced output edge names. Stage kinds:

- `model` — calls `QaiForge::infer()` (predictive) or `generate()`
  (generative) against a model id.
- `transform` — calls a registered `ITransform` by name (see
  `qai-forge/skills/add-postprocess-plugin/SKILL.md` for how transforms
  are implemented/registered). Supports `param_edges` — runtime-variable
  params resolved from an edge instead of a literal.
- `map` — iterates a JSON array edge, binding each item into a child
  scope (`item_binding`), collecting a declared child output.
- `repeat` — fixed positive iteration count, seeding `carry` ports from
  outer inputs and re-producing every carry port each iteration;
  supports `index_binding` (0-based iteration index exposed to the body).
- `const` — produces a single literal value with no dependencies.

Every stage wires inputs via a local-alias -> producer-edge map and
declares the edge names it produces. **Stage declaration order in the
JSON does not need to match dependency order** — `PipelineGraphBuilder`
extracts real dependencies from edge references and performs a stable
topological sort before execution.

Example — a minimal two-stage detect-then-crop pipeline:

```json
{
  "name": "detect_and_crop",
  "inputs": ["image_tensor"],
  "stages": [
    {
      "id": "detect",
      "kind": "model",
      "model": "yolov8-qnn-fp16",
      "inputs": { "pixel_values": "image_tensor" },
      "outputs": ["boxes_tensor"]
    },
    {
      "id": "crop",
      "kind": "transform",
      "transform": "crop_to_box",
      "inputs": { "image": "image_tensor", "box": "boxes_tensor" },
      "outputs": ["cropped_tensor"]
    }
  ],
  "outputs": ["cropped_tensor"]
}
```

## 2. Register and run it via QAIServe

With `QAISERVE_ENABLE_PIPELINES=ON`:

```text
GET  /v2/pipelines              — list registered pipeline names
POST /v2/pipelines/{name}       — compile + register a PipelineSpec (body: the JSON above)
POST /v2/pipelines/{name}/run   — run it (body: {"image_tensor": {...}})
POST /v2/pipelines/run          — compile + run inline, not persisted
                                   (body: {"spec": {...}, "inputs": {...}})
```

`QaiServePipelineManager::getInstance()` (`QAIServe/src/pipelines/
QaiServePipelineManager.cpp`) also auto-loads JSON pipeline files from
`PIPELINES_DIR` (default `/mnt/work/pipelines`) at first use — drop a
`.json` spec there instead of calling `POST /v2/pipelines/{name}` if you
want it registered at startup without a code change.

## 3. Adding a new transform stage

If your pipeline needs a tensor-to-tensor operation not already covered
by an existing `ITransform` plugin, implement one — see
`qai-forge/skills/add-postprocess-plugin/SKILL.md`'s `IPostprocess`
pattern, substituting `postproc_abi::ITransform` / `TRANSFORM_ABI_EXPORT`
for `IPostprocess` / `POSTPROC_ABI_EXPORT`. `ITransform::transform()`
returns one or more `OutputTensor`s (non-owning views into a buffer the
plugin instance itself owns and keeps alive until its next call) instead
of a terminal JSON string, so its output can feed the next pipeline stage
with zero base64/JSON round-trip.

## 4. Coded pipelines (optional, dlopen plugins)

Instead of (or in addition to) a JSON file, a pipeline can be defined in
C++ and shipped as a standalone `.so`, exporting the `IPipelineFactory`
ABI trio:

```cpp
#include "qai_forge/extensions/pipelines/PipelineFactory.h"

class MyPipeline : public qai_forge::pipelines::IPipelineFactory {
public:
    std::string name() const override { return "my_pipeline"; }
    qai_forge::pipelines::PipelineSpec describe() const override {
        qai_forge::pipelines::PipelineSpec spec;
        spec.name = "my_pipeline";
        // ... populate inputs/stages/outputs, same shape as the JSON above ...
        return spec;
    }
};
PIPELINE_FACTORY_ABI_EXPORT(MyPipeline)
```

Build it as its own `add_subdirectory()`-managed target under
`extensions/pipelines/plugins/`, installing to the directory
`PipelineFactoryRegistry::loadDirectory()` scans
(`PIPELINE_FACTORY_PLUGINS_DIR`, default `/mnt/work/pipeline-factories`,
or qai-forge's own installed
`lib/qai-forge/extensions/pipelines/plugins/`). A coded pipeline compiles
through the exact same `PipelineSpec -> PipelineGraphBuilder ->
PipelineGraph` path as a JSON pipeline — there is no separate execution
implementation for coded pipelines. A later JSON pipeline of the same
name can override a coded default.

**No coded pipeline example ships in this package by default** — write
one only when you have a concrete use case; see
`extensions/pipelines/README.md`'s "Coded pipelines" section for the full
contract (ABI version, precedence rules).

## 5. Verify

- Build qai-forge with `-DQAI_FORGE_BUILD_PIPELINE_EXTENSIONS=ON` and
  QAIServe with `-DQAISERVE_ENABLE_PIPELINES=ON`.
- `POST /v2/pipelines/{name}` your spec; confirm `201 Created`
  (a `400` means a spec/dependency error — check for cycles, unknown edge
  references, or duplicate output producers).
- `POST /v2/pipelines/{name}/run` with inputs; confirm the output edges
  come back with the expected shape. Pass `?trace=true` to get a
  `_trace` field showing per-stage execution order/timing.
- If a stage references an unregistered transform name, the error surfaces
  at run time (transforms are resolved lazily via `TransformResolver`,
  not at compile time) — confirm your transform plugin is loaded
  (`GET /v2/postprocesses` should list it) before debugging the pipeline
  itself.
