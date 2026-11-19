---
name: add-postprocess-plugin
description: Use when adding a new predictive-AI postprocessing module to QAIServe — decoding a model's raw tensor output (detection boxes, segmentation masks, keypoints, classification scores) into a structured JSON result, exposed via /v2/models/{model}/infer_postprocess. Covers the dependency-free postproc_abi::IPostprocess interface and CMake wiring.
---

# Adding a new postprocess plugin

Postprocess plugins decode a predictive model's raw output tensors into a
structured JSON result, used by `/v2/models/{model}/infer_postprocess`.
They are standalone `.so` files, dlopen-loaded by `PostprocRegistry` at
QAIServe startup — **deliberately dependency-free**: no other QAIServe or
`qai_forge` types cross this ABI boundary, so a plugin only needs
`QAIServe/include/postproc_abi/PostprocAbi.h` and the project's toolchain,
not access to the rest of QAIServe's source. Use
`postprocess-plugins/include/modules/postprocess-qfd.h` +
`postprocess-plugins/src/modules/postprocess-qfd.cpp` (face detection) as
the reference implementation — see also `postprocess-yolov8`/
`postprocess-ssd-mobilenet` for detection-style examples and
`postprocess-hrnet`/`postprocess-deeplab-argmax` for keypoint/
segmentation-style examples.

## 1. Implement `postproc_abi::IPostprocess`

Header: `include/postproc_abi/PostprocAbi.h` (self-contained — no nlohmann
types in any signature; a plugin may use nlohmann internally to build its
result but must return it as a serialized JSON **string**, so the plugin's
build never needs to agree with QAIServe on a specific json library version).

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
  `InferController` tries each layout in order and uses the first the
  model's `output_specs` match — **do not assume output tensors arrive in
  a fixed order**; resolve each tensor's role from its declared layout
  position and `dimensions`/channel count instead (see
  `postprocess-qfd.cpp` for a worked example resolving heatmap/bbox/
  landmark/heatmap-pool tensors across 3- and 4-tensor layout variants).
- `process(raw, cfg)` — decode `raw` (positional `OutputTensor`s: name,
  shape, dtype, raw `data`/`data_len` bytes) into a result, return as a
  `dump()`'d JSON string. **Must be safe to call concurrently from
  multiple threads on the same instance** — `PostprocRegistry` creates one
  instance per plugin and QAIServe shares it across all requests (each
  `/infer_postprocess` request runs on a detached thread).

Create `postprocess-plugins/include/modules/postprocess-<name>.h` +
`postprocess-plugins/src/modules/postprocess-<name>.cpp`. Reuse shared
decode/NMS/label helpers from `postprocess-plugins/include/postprocess-utils.h`
(`postproc_utils` static lib) rather than reimplementing common logic like
NMS or label-file loading.

## 2. Export the ABI factory trio

At file scope in your `.cpp`, after the class definition:

```cpp
#include "postproc_abi/PostprocAbi.h"
POSTPROC_ABI_EXPORT(YourModelPostprocess)
```

This macro expands to the three required `extern "C"` symbols
(`CreatePostprocess`/`DestroyPostprocess`/`PostprocAbiVersion`) — do not
write these by hand.

## 3. Register in `postprocess-plugins/CMakeLists.txt`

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
installs it to `lib/postproc_plugins/` — no other CMake changes needed.
`QAIServe/CMakeLists.txt` already pulls in this subdirectory via
`add_subdirectory(postprocess-plugins)`.

## 4. Bump the ABI version only if you changed the interface itself

`postproc_abi::kAbiVersion` (`PostprocAbi.h`) is checked exactly by
`PostprocRegistry::loadOne()` before loading a plugin — bump it only if you
changed `PostprocAbi.h` itself (new/changed fields on `OutputTensor`,
`RequestConfig`, `PluginDescription`, or the `IPostprocess` vtable). Adding
a new plugin that only *implements* the existing interface does **not**
require a bump.

## 5. Verify

- Build; confirm `postprocess-<name>.so` lands under
  `lib/postproc_plugins/` (built-in) — or drop it into `POSTPROC_PLUGINS_DIR`
  (default `/mnt/work/plugins`) to test as a client-supplied plugin without
  rebuilding QAIServe.
- Start the server and confirm no load warning is logged for your plugin in
  `src/main.cpp`'s startup output (name collisions with a built-in are
  skipped with a warning — only relevant if testing via the client plugin dir).
- Call `/v2/models/{model}/infer_postprocess` against a model whose
  `output_specs` matches one of your declared `layouts`, and confirm the
  JSON result shape matches what downstream consumers expect.
- Call `GET /v2/postprocesses` and confirm your plugin's name/description/
  parameters appear in the catalog (`ModelsController.cpp`).
