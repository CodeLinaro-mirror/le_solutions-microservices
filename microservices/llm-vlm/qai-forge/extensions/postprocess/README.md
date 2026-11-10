# qai-forge Postprocess Extensions

Reusable predictive-AI postprocess decoding and pipeline-stage transform
support for qai-forge, as an optional package separate from `libqai_forge.so`.

## What this package owns

- `postproc_abi::IPostprocess` / `postproc_abi::ITransform` — the
  dependency-free plugin ABI (`include/qai_forge/extensions/postprocess/
  postproc_abi/PostprocAbi.h`). No `qai_forge` core types, no nlohmann
  types, in any ABI signature.
- `PostprocessRegistry` — Meyer's singleton that `dlopen()`s plugin `.so`
  files and tracks both postprocess and transform catalogs independently.
- `PostprocessPlugin` / `TransformPlugin` — per-plugin wrappers that
  convert between this package's DTOs and the ABI wire types.
- `PostprocessConfig` — the per-request context struct passed into every
  `process()`/`transform()` call.
- `plugins/predictive/` — the six built-in predictive postprocessors
  (`postprocess-qfd`, `postprocess-qpd`, `postprocess-yolov8`,
  `postprocess-ssd-mobilenet`, `postprocess-hrnet`,
  `postprocess-deeplab-argmax`), each built as its own standalone `.so`.
- `src/imsdk_bridge/` — bridges IMSDK's `IModule` postprocess ABI
  (`gst-plugin-mlpostprocess`'s `libml-postprocess-*.so` modules) into this
  package's `IPostprocess` interface, so modules already installed by
  IMSDK on a device (or volume-mounted into a container) register into the
  same `PostprocessRegistry` as the built-ins — no code change, no rebuild.
  See "IMSDK bridge" below.

## What this package does not own

- Core qai-forge inference (`libqai_forge.so` has no postprocess source
  files compiled into it).
- HTTP/OIP request parsing — that's the caller's job (e.g. QAIServe), which
  only calls through `PostprocessRegistry`.
- Pipeline graph compilation/execution — that's `extensions/pipelines`.
  `ITransform` is the DI seam that pipeline resolves transform stages through.
- IMSDK's own module implementations — the bridge only dlopen's and adapts
  modules IMSDK itself installs; this package never vendors IMSDK source.

## CMake target

```cmake
qai_forge::postprocess_extensions
```

Enable it from the qai-forge build with:

```cmake
-DQAI_FORGE_BUILD_POSTPROCESS_EXTENSIONS=ON
```

Defaults to `ON`. The built-in predictive postprocessors are built and
installed automatically alongside this target, to:

```text
lib/qai-forge/extensions/postprocess/plugins/
```

## Consuming this package

```cmake
find_package(qai_forge REQUIRED)
target_link_libraries(my_target PRIVATE
    qai_forge::qai_forge
    qai_forge::postprocess_extensions
)
```

```cpp
#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"
#include "qai_forge/extensions/postprocess/PostprocessConfig.h"

auto& registry = PostprocessRegistry::getInstance();
registry.loadDirectory("/usr/lib/qai-forge/extensions/postprocess/plugins");

const auto* info = registry.find("yolov8");
// ... build a PostprocessConfig, call info->instance->process(...) ...
```

## Built-in vs. client plugins

Built-in plugins should be loaded first (`loadDirectory()` on the built-in
install path), followed by any client-supplied plugin directory. A
client-supplied plugin whose declared name collides with an already-loaded
plugin is skipped — built-ins can never be shadowed.

## IMSDK bridge

`PostprocessRegistry::loadImsdkDirectory(dir)` scans `dir` for IMSDK
`libml-postprocess-*.so` modules (the `IModule` ABI defined by
`gst-plugin-mlpostprocess/modules/qti-ml-post-process.h`), `dlopen()`s
each, parses its `Caps()` JSON into this package's `TensorExpectation`
layout shape (so `PostprocessRegistry::matchLayout()` works unchanged),
and wraps it in an `ImsdkPostprocessAdapter` that implements
`postproc_abi::IPostprocess` — registering it into the same registry
under a name derived from the module filename (e.g.
`libml-postprocess-qfd.so` -> `qfd`).

This is intentionally a *bridge*, not a reimplementation: IMSDK's own
decode logic runs unmodified inside the dlopen'd `.so`; only the tensor
marshalling (our `OutputTensor` <-> IMSDK's `Tensor`) and result
marshalling (IMSDK's typed prediction vectors -> JSON) happen in the
adapter. No IMSDK headers/source are vendored — only a byte-identical copy
of the small `IModule` ABI header (`src/imsdk_bridge/qti_ml_post_process_abi.h`)
needed to call into the `.so`.

Supported IMSDK module types: `object-detection`, `pose-estimation`,
`image-segmentation`, `depth-estimation`, `image-classification`,
`audio-classification`. Types that don't produce a postprocess-shaped JSON
result (`super-resolution`, `tensor`) are not bridged.

`loadImsdkDirectory()` is a no-op (logged, not fatal) if the directory
doesn't exist — so the feature stays dormant on platforms without IMSDK
installed, and becomes active simply by volume-mounting IMSDK's module
directory into a container (see `QAIServe`'s `IMSDK_POSTPROCESS_MODULES_DIR`
env var).

## ABI compatibility note

`postproc_abi::PostprocAbi.h` is a C++ virtual-interface ABI. It is
toolchain-coupled: every plugin and this package itself must be built by
the same compiler/standard-library/toolchain. If independent third-party
binary portability is required, replace this boundary with a C ABI. The
IMSDK bridge above is similarly toolchain-coupled to IMSDK's own `IModule`
ABI.
