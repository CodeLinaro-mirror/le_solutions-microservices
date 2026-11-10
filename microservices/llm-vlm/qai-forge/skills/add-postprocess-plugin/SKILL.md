---
name: add-postprocess-plugin
description: Use when adding a new predictive-AI postprocessing module to qai-forge's extensions/postprocess package — decoding a model's raw tensor output (detection boxes, segmentation masks, keypoints, classification scores) into a structured JSON result, consumed by QAIServe's /v2/models/{model}/infer_postprocess or by a pipeline transform stage. Covers the dependency-free postproc_abi::IPostprocess interface, CMake wiring, and bridging an externally-installed IMSDK postprocess module instead of writing one from scratch.
---

# Adding a new postprocess plugin

Postprocess plugins decode a predictive model's raw output tensors into a
structured JSON result. They live in `qai-forge/extensions/postprocess/` —
a reusable extension package, separate from `libqai_forge.so`, consumed by
QAIServe (`/v2/models/{model}/infer_postprocess`) or by a pipeline
transform stage. They are standalone `.so` files, dlopen-loaded by
`PostprocessRegistry` — **deliberately dependency-free**: no other
qai-forge or QAIServe types cross this ABI boundary, so a plugin only
needs `extensions/postprocess/include/qai_forge/extensions/postprocess/
postproc_abi/PostprocAbi.h` and the project's toolchain, not access to the
rest of the source tree. Use
`extensions/postprocess/plugins/predictive/include/modules/postprocess-qfd.h`
+ `.../src/modules/postprocess-qfd.cpp` (face detection) as the reference
implementation — see also `postprocess-yolov8`/`postprocess-ssd-mobilenet`
for detection-style examples and `postprocess-hrnet`/
`postprocess-deeplab-argmax` for keypoint/segmentation-style examples.

## 1. Implement `postproc_abi::IPostprocess`

Header: `extensions/postprocess/include/qai_forge/extensions/postprocess/
postproc_abi/PostprocAbi.h` (self-contained — no nlohmann types in any
signature; a plugin may use nlohmann internally to build its result but
must return it as a serialized JSON **string**, so the plugin's build
never needs to agree with the extension package on a specific json
library version).

```cpp
class IPostprocess {
public:
    virtual ~IPostprocess() = default;
    virtual PluginDescription pluginInfo() const = 0;
    virtual std::string process(const std::vector<OutputTensor>& raw,
                                 const RequestConfig& cfg) const = 0;
};
```

- `pluginInfo()` — static self-description: `name`, `description`, and
  `layouts` (one entry per supported tensor arrangement this plugin
  accepts — each a list of `TensorExpectation{shape, accepted_dtypes}`).
  The caller tries each layout in order and uses the first the model's
  `output_specs` match — **do not assume output tensors arrive in a fixed
  order**; resolve each tensor's role from its declared layout position
  and `dimensions`/channel count instead (see `postprocess-qfd.cpp` for a
  worked example resolving heatmap/bbox/landmark/heatmap-pool tensors
  across 3- and 4-tensor layout variants).
- `process(raw, cfg)` — decode `raw` (positional `OutputTensor`s: name,
  shape, dtype, raw `data`/`data_len` bytes) into a result, return as a
  `dump()`'d JSON string. **Must be safe to call concurrently from
  multiple threads on the same instance** — `PostprocessRegistry` creates
  one instance per plugin and the caller shares it across all requests.

Create `extensions/postprocess/plugins/predictive/include/modules/
postprocess-<name>.h` + `.../src/modules/postprocess-<name>.cpp`. Reuse
shared decode/NMS/label helpers from `extensions/postprocess/plugins/
predictive/include/postprocess-utils.h` (`postproc_utils` static lib)
rather than reimplementing common logic like NMS or label-file loading.

## 2. Export the ABI factory trio

At file scope in your `.cpp`, after the class definition:

```cpp
#include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
POSTPROC_ABI_EXPORT(YourModelPostprocess)
```

This macro expands to the three required `extern "C"` symbols
(`CreatePostprocess`/`DestroyPostprocess`/`PostprocAbiVersion`) — do not
write these by hand.

## 3. Register in `extensions/postprocess/plugins/predictive/CMakeLists.txt`

Add your module's base filename (without `.cpp`) to the
`POSTPROC_PLUGIN_MODULES` list:

```cmake
set(POSTPROC_PLUGIN_MODULES
    postprocess-qfd
    postprocess-qpd
    postprocess-yolov8
    postprocess-ssd-mobilenet
    postprocess-hrnet
    postprocess-deeplab-argmax
    postprocess-<name>              # <-- add this
)
```

The build loop automatically creates a `SHARED` target named after your
module, links `postproc_utils` + `nlohmann_json::nlohmann_json`, and
installs it to `lib/qai-forge/extensions/postprocess/plugins/` — no other
CMake changes needed. `qai-forge/extensions/postprocess/CMakeLists.txt`
already pulls in this subdirectory via `add_subdirectory(plugins/predictive)`.

## 4. Bump the ABI version only if you changed the interface itself

`postproc_abi::kAbiVersion` (`PostprocAbi.h`) is checked exactly by
`PostprocessRegistry::loadOne()` before loading a plugin — bump it only if
you changed `PostprocAbi.h` itself (new/changed fields on `OutputTensor`,
`RequestConfig`, `PluginDescription`, or the `IPostprocess` vtable). Adding
a new plugin that only *implements* the existing interface does **not**
require a bump.

## 5. Verify

- Build with `-DQAI_FORGE_BUILD_POSTPROCESS_EXTENSIONS=ON` (default);
  confirm `postprocess-<name>.so` lands under
  `lib/qai-forge/extensions/postprocess/plugins/` (built-in) — or drop it
  into `POSTPROC_PLUGINS_DIR` (default `/mnt/work/plugins`) to test as a
  client-supplied plugin without rebuilding qai-forge.
- Start QAIServe and confirm no load warning is logged for your plugin in
  startup output (name collisions with a built-in are skipped with a
  warning — only relevant if testing via the client plugin dir).
- Call `/v2/models/{model}/infer_postprocess` against a model whose
  `output_specs` matches one of your declared `layouts`, and confirm the
  JSON result shape matches what downstream consumers expect.
- Call `GET /v2/postprocesses` and confirm your plugin's name/description/
  parameters appear in the catalog (`ModelsController.cpp`).

---

# Bridging an externally-installed IMSDK postprocess module

If the postprocess decode logic you need **already exists as an IMSDK
module** (`libml-postprocess-<name>.so`, implementing IMSDK's `IModule`
ABI from `gst-plugin-mlpostprocess/modules/qti-ml-post-process.h`), you do
**not** need to reimplement it against `postproc_abi::IPostprocess` —
`PostprocessRegistry::loadImsdkDirectory(dir)` bridges it automatically.

## How it works

`extensions/postprocess/src/imsdk_bridge/` contains:

- `qti_ml_post_process_abi.h` — a byte-identical vendored copy of IMSDK's
  `IModule` ABI header (needed so `std::any_cast<T>` on the decoded
  prediction vectors succeeds — the struct layouts must match exactly).
- `ImsdkModuleHandle` — RAII `dlopen()`/`NewModule()` wrapper for one
  IMSDK module.
- `ImsdkCapsParser` — parses the module's `Caps()` JSON string into this
  package's own `TensorExpectation` layout shape, so the bridged module
  plugs into the same `PostprocessRegistry::matchLayout()` compatibility
  check used by native plugins.
- `ImsdkPostprocessAdapter` — implements `postproc_abi::IPostprocess`,
  marshalling tensors/results across the two ABIs; the IMSDK module's own
  decode logic runs unmodified inside its `.so`.

## Using it

No code required for a module that's already built and installed by
IMSDK — just point `PostprocessRegistry::loadImsdkDirectory()` at the
directory containing it. QAIServe's `main.cpp` already does this via the
`IMSDK_POSTPROCESS_MODULES_DIR` env var (default
`/opt/imsdk/usr/lib/imsdk/qtimlpostprocess/modules`) — set the env var, or
volume-mount IMSDK's module directory into the container at that path, and
the modules register automatically at startup. The feature is a no-op
(logged, not fatal) if the directory doesn't exist, so it stays dormant on
platforms without IMSDK.

The bridged module's registry name is derived from its filename —
`libml-postprocess-qfd.so` registers as `qfd` — and follows the same
built-in-wins-on-collision rule as native plugins: if a name collision
occurs with an already-registered postprocess, the IMSDK module is skipped
and logged.

## Supported IMSDK module types

Only types that produce a postprocess-shaped JSON result are bridged:
`object-detection`, `pose-estimation`, `image-segmentation`,
`depth-estimation`, `image-classification`, `audio-classification`.
`super-resolution` and `tensor` (raw tensor-to-tensor) types are not
bridged — those don't fit `IPostprocess`'s terminal-JSON-result contract;
if you need one of those as a pipeline transform stage instead, add a
new `postproc_abi::ITransform` plugin directly (see
`extensions/postprocess/plugins/predictive/` for the general plugin
pattern, substituting `TRANSFORM_ABI_EXPORT`/`ITransform` for
`POSTPROC_ABI_EXPORT`/`IPostprocess`).

## When to extend the bridge instead of using it as-is

If you need to support an additional IMSDK module *type* beyond the six
listed above, extend `ImsdkPostprocessAdapter::process()`'s type dispatch
(`imsdk_bridge/ImsdkPostprocessAdapter.cpp`) and the corresponding
`toJson()` helper for that type's prediction vector — the dispatch is a
simple string-keyed if/else chain, not a registry, so adding a case is a
small, localized change.
