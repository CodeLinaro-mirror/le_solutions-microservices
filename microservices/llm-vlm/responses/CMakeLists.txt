cmake_minimum_required(VERSION 3.16)
project(ResponsesServer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

enable_testing()

find_package(Drogon REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(qai_forge REQUIRED)
find_package(OpenSSL REQUIRED)

# ─────────────────────────────────────────────────────────────────────────────
# Source files
# ─────────────────────────────────────────────────────────────────────────────
set(SERVER_SOURCES
    # HTTP layer
    src/main.cpp
    src/controllers/ResponsesController.cpp
    src/controllers/ModelsController.cpp
    src/controllers/MetricsController.cpp

    # Chat Completions endpoint (OpenAI-compatible API)
    src/ChatCompletionUtils.cpp
    src/ChatCompletionStore.cpp
    src/controllers/ChatCompletionsController.cpp

    # Shared utilities (used by HTTP + WebSocket controllers)
    src/ResponsesUtils.cpp
    src/ResponseStore.cpp
    src/TokenBudgetUtils.cpp

    # MCP — client infrastructure
    src/mcp/McpStdioClient.cpp
    src/mcp/McpHttpClient.cpp
    src/mcp/McpClientRegistry.cpp
    src/mcp/McpAgenticLoop.cpp

    # Native Tool Registry — in-process tool execution (no subprocess/network)
    # Transport type "native" in McpClientRegistry routes here.
    src/mcp/NativeToolRegistry.cpp
    src/mcp/McpNativeClient.cpp

    # Built-in native tools — add new tools here
    src/tools/DateTimeTool.cpp
    src/tools/CalculatorTool.cpp

    # WebSocket layer — same Drogon instance, same port as HTTP
    src/ws/WsProtocol.cpp
    src/ws/WsConnectionState.cpp
    src/ws/WsResponsesController.cpp
)

add_executable(responses-server ${SERVER_SOURCES})

# ─────────────────────────────────────────────────────────────────────────────
# Include directories
# ─────────────────────────────────────────────────────────────────────────────
target_include_directories(responses-server PRIVATE
    # responses/ own headers (controllers/, mcp/, ws/, tools/, ResponsesUtils.h)
    ${CMAKE_CURRENT_SOURCE_DIR}/include

    # qai-forge SDK headers (sibling directory)
    ${CMAKE_CURRENT_SOURCE_DIR}/../qai-forge/include
)

# ─────────────────────────────────────────────────────────────────────────────
# Link libraries
# ─────────────────────────────────────────────────────────────────────────────
target_link_libraries(responses-server PRIVATE
    Drogon::Drogon
    nlohmann_json::nlohmann_json
    qai_forge::qai_forge
    OpenSSL::Crypto
)

# ─────────────────────────────────────────────────────────────────────────────
# Unit tests (opt-in — not built as part of the service image)
# Build with: cmake -DBUILD_TESTS=ON ...
# ─────────────────────────────────────────────────────────────────────────────
option(BUILD_TESTS "Build unit tests" OFF)

if(BUILD_TESTS)
    add_executable(response-store-unit-tests
        tests/test_response_store.cpp
        src/ResponseStore.cpp
    )

    target_include_directories(response-store-unit-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../qai-forge/include
    )

    target_link_libraries(response-store-unit-tests PRIVATE
        nlohmann_json::nlohmann_json
    )

    add_test(NAME response-store-unit-tests
             COMMAND response-store-unit-tests)
endif()

# ─────────────────────────────────────────────────────────────────────────────
# Install
# ─────────────────────────────────────────────────────────────────────────────
install(TARGETS responses-server DESTINATION bin)

# Install the default MCP server config (if it exists)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/mcp_servers.json)
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/mcp_servers.json
            DESTINATION bin)
endif()
