---
name: add-native-mcp-tool
description: Use when adding a new built-in (native, in-process) tool that the model can call during a chat/responses session in QAIServe — e.g. a calculator-style utility, a lookup, or any function that should run in-process without spawning a subprocess or external MCP server. Covers implementing ITool, registering it, and CMake wiring.
---

# Adding a new native tool

Native tools run in-process (no subprocess, no network) and are exposed to
the model as `native__<name>` via `McpNativeClient` →
`NativeToolRegistry`. Use `include/tools/CalculatorTool.h` +
`src/tools/CalculatorTool.cpp` as the reference implementation — `DateTimeTool`
is the simpler of the two built-ins if you want a shorter example first.

> This extension point is identical to `../responses`'s — the `ITool`
> interface and `NativeToolRegistry` are duplicated verbatim across both
> binaries. If you're adding a tool that both `responses` and `QAIServe`
> should expose, apply this same procedure in both directories.

## 1. Implement `ITool`

Header: `include/mcp/ITool.h`. Create `include/tools/<Name>Tool.h` +
`src/tools/<Name>Tool.cpp`:

```cpp
// include/tools/MyTool.h
#pragma once
#include "mcp/ITool.h"

class MyTool : public ITool {
public:
    MyTool() = default;
    ~MyTool() override = default;
    std::string name() const override;
    std::string description() const override;
    json inputSchema() const override;
    McpToolResult execute(const json& arguments) override;
};
```

Required overrides:
- `name()` — bare tool name, lowercase snake_case (e.g. `"web_search"`), no
  namespace prefix. Must be unique within the registry.
- `description()` — shown to the model; be specific about **when** to use
  this tool, including example trigger phrases.
- `inputSchema()` — JSON Schema for arguments. No-argument tools return
  `{"type": "object", "properties": {}, "required": []}`.
- `execute(arguments)` — run the tool. **Must be thread-safe** — Drogon
  worker threads may call this concurrently. Use `ITool::makeTextResult(str)`
  / `ITool::makeErrorResult(msg)` for success/failure respectively.

## 2. Register in `main.cpp`

In `src/main.cpp`'s `registerBeginningAdvice` lambda (Step 3b, "Register
built-in native tools"), add one line:

```cpp
auto& native_registry = NativeToolRegistry::getInstance();
native_registry.registerTool(std::make_unique<DateTimeTool>());
native_registry.registerTool(std::make_unique<CalculatorTool>());
native_registry.registerTool(std::make_unique<MyTool>());  // <-- add this
```

Add the corresponding `#include "tools/MyTool.h"` near the top of `main.cpp`.

## 3. Add the source file to CMakeLists.txt

In the top-level `CMakeLists.txt`'s `SERVER_SOURCES` list, under the
"Built-in native tools" comment:

```cmake
src/tools/DateTimeTool.cpp
src/tools/CalculatorTool.cpp
src/tools/MyTool.cpp   # <-- add this
```

## 4. Verify

- Build and start the server; confirm the startup log line
  `[main] Registered N native tool(s): ...` includes your tool.
- Send a request that should trigger the tool and confirm the model calls
  `native__<name>` and receives a correctly-formatted result.
- Send malformed arguments and confirm `execute()` returns
  `makeErrorResult(...)` rather than throwing or crashing.
