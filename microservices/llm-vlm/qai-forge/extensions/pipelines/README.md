# qai-forge Pipeline Extensions

This package is the optional home for pipeline and ensemble execution.

## What this package owns

- `PipelineSpec` DTOs (`include/qai_forge/extensions/pipelines/PipelineDTOs.h`)
  — stage kinds (`model`, `transform`, `map`, `repeat`, `const`), edge-wiring
  model (`inputs` map of local alias -> producer edge; `outputs` list of
  produced edge names). `transform` stages also support `param_edges`
  (runtime-variable params resolved from an edge instead of a literal) and
  `repeat` stages support `index_binding` (0-based iteration index exposed
  to the body, mirroring `map`'s `item_binding`). `const` stages produce a
  single literal value with no dependencies.
- JSON (de)serialization (`PipelineSpecJson.h`) — pure syntax-level parsing;
  no dependency/graph validation happens here.
- Dependency extraction and stable topological sort
  (`internal/.../PipelineGraphBuilder.h`) — scope environments, per-kind
  dependency extraction, producer maps with duplicate/unknown-edge/
  self-dependency rejection, a stable Kahn sort using declaration index as
  tie-breaker, and recursive nested map/repeat body compilation with
  carry/collect wiring validation.
- Sequential graph execution (`internal/.../PipelineGraphExecutor.h`) —
  walks the already-sorted stage list with no further dependency
  resolution; implements model/transform/map/repeat execution semantics.
- `PipelineExecutor` (public, stateless convenience wrapper: compile + run
  once) and `PipelineRegistry` (public, holds named pipelines each compiled
  exactly once at registration time).
- `TransformResolver` (public abstract interface, `PipelineTransformResolver.h`)
  and `PostprocessTransformResolver` (public concrete adapter,
  `PostprocessTransformResolver.h`) — the one file in this package allowed
  to depend on `qai_forge::postprocess_extensions` directly, adapting the
  abstract `TransformResolver` interface onto the real
  `PostprocessRegistry`. Both are public (not `internal/`) because a
  consumer wiring up `PipelineServices` (e.g. QAIServe) must reference them
  by name.

## What this package does NOT own

- Core qai-forge scheduling, model residency, device placement, or worker
  lifecycle — the executor calls only `qai_forge::QaiForge::infer()`/
  `generate()`.
- `QaiForge.h`/`QaiForge.cpp` and core `PluginRegistry` are never modified
  by this package, and `QAI_FORGE_PLUGIN_ABI_VERSION` is never bumped for
  pipeline support.
- Postprocess/transform plugin implementation — see
  `extensions/postprocess/`.

## Dependency injection

`PipelineExecutor`/`PipelineRegistry` are constructed with a
`PipelineServices` bundle:

```cpp
struct PipelineServices {
    qai_forge::QaiForge& inference;
    qai_forge::pipelines::TransformResolver& transforms;
};
```

Production code supplies `qai_forge::QaiForge::getInstance()` and a
`PostprocessTransformResolver` instance. Tests can supply fakes for both,
making graph compilation and execution fully unit-testable without a real
inference engine or real plugin `.so` files.

## CMake target

```cmake
qai_forge::pipeline_extensions
```

Enable it from the qai-forge build with:

```cmake
-DQAI_FORGE_BUILD_PIPELINE_EXTENSIONS=ON
```

This target requires `QAI_FORGE_BUILD_POSTPROCESS_EXTENSIONS=ON` as well
(enforced by a `message(FATAL_ERROR ...)` in this package's CMakeLists.txt)
since `PostprocessTransformResolver.cpp` links
`qai_forge::postprocess_extensions` directly. The option defaults to `OFF`
until this package has broader test coverage (see "Known gaps" below).

## QAIServe integration

QAIServe exposes this package through optional HTTP routes when built with
`-DQAISERVE_ENABLE_PIPELINES=ON` (forces `QAISERVE_ENABLE_POSTPROCESS=ON`
transitively):

```text
GET  /v2/pipelines              — list registered pipeline names
POST /v2/pipelines/{name}       — compile + register a PipelineSpec
POST /v2/pipelines/{name}/run   — run a registered pipeline
POST /v2/pipelines/run          — compile + run an inline spec (not persisted)
```

See `QAIServe/src/controllers/PipelinesController.cpp` and
`QAIServe/src/pipelines/QaiServePipelineManager.cpp` (a QAIServe-local
Meyer's singleton wiring one real `PipelineRegistry` to
`qai_forge::QaiForge::getInstance()` and a real
`PostprocessTransformResolver` — `PipelineRegistry` itself remains a
plain, independently-constructible class with no implicit singleton
behavior).

## Coded pipelines (dlopen plugins)

A coded pipeline is an out-of-tree `.so` built against this package's
installed headers, exporting the `IPipelineFactory` ABI trio (see
`PipelineFactory.h`):

```cpp
#include "qai_forge/extensions/pipelines/PipelineFactory.h"

class MyPipeline : public qai_forge::pipelines::IPipelineFactory {
public:
    std::string name() const override { return "my_pipeline"; }
    qai_forge::pipelines::PipelineSpec describe() const override {
        qai_forge::pipelines::PipelineSpec spec;
        spec.name = "my_pipeline";
        // ... populate inputs/stages/outputs ...
        return spec;
    }
};
PIPELINE_FACTORY_ABI_EXPORT(MyPipeline)
```

`PipelineFactoryRegistry::loadDirectory()` scans a directory for `*.so`
files and dlopen's each (same pattern as `PostprocessRegistry`). Loaded
factories go through `PipelineRegistry::loadFactories()`, which compiles
each `describe()` through the same path as JSON pipelines
(`PipelineSpec -> PipelineGraphBuilder -> PipelineGraph`). A later
`PipelineRegistry::loadDirectory()` JSON scan can override a coded
default of the same name via `overwrite=true`.

In-process ABI, toolchain-coupled like `postproc_abi` — not a
third-party-portable C ABI.

No coded pipeline example is shipped in this package by default — add a
subdirectory under `plugins/` and an `add_subdirectory()` entry in this
package's `CMakeLists.txt` when a concrete coded pipeline is needed.

## Known gaps / not yet implemented

- Map-stage `collect` only supports JSON-valued body outputs; collecting a
  tensor-valued output per iteration into an array is not yet implemented.
- `PipelineSpecJson::parseInputs()`/`toJson(PipelineResponse)` only handle
  tensor metadata (shape/dtype), not generic numeric `data[]` encode/decode
  — callers needing wire-format tensor I/O should construct
  `PipelineInputs::tensor_values` directly in C++ (e.g. from an existing
  `TensorInferenceResponse`) rather than through the generic JSON path.
- No test suite yet — the dependency-extraction/topological-sort algorithm
  in `PipelineGraphBuilder` is the most algorithmically significant piece
  of this package and should be covered by a thorough test matrix before
  this option defaults to `ON`.
