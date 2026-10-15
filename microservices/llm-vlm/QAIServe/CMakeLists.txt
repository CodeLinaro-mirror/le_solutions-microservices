cmake_minimum_required(VERSION 3.16)
project(QAIServe CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Links qai_forge::postprocess_extensions and compiles
# /v2/models/{model}/infer_postprocess + /v2/postprocesses when ON (default).
option(QAISERVE_ENABLE_POSTPROCESS
       "Enable reusable qai-forge postprocess extensions" ON)

# Links qai_forge::pipeline_extensions and compiles /v2/pipelines/* routes.
# Forces QAISERVE_ENABLE_POSTPROCESS=ON (pipeline transform stages resolve
# through the postprocess registry). Defaults OFF.
option(QAISERVE_ENABLE_PIPELINES
       "Enable pipeline/ensemble HTTP APIs" OFF)

if(QAISERVE_ENABLE_PIPELINES AND NOT QAISERVE_ENABLE_POSTPROCESS)
    message(STATUS "QAIServe: QAISERVE_ENABLE_PIPELINES=ON forces QAISERVE_ENABLE_POSTPROCESS=ON")
    set(QAISERVE_ENABLE_POSTPROCESS ON CACHE BOOL "" FORCE)
endif()

find_package(Drogon REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(qai_forge REQUIRED)
find_package(CURL REQUIRED)
find_package(libzip REQUIRED)
find_package(Protobuf REQUIRED)
find_package(OpenSSL REQUIRED)

# Drogon/Trantor's bundled legacy Findc-ares.cmake sets c-ares_FOUND=TRUE
# without defining c-ares::cares, which short-circuits gRPCConfig.cmake's
# own find_package(c-ares) and leaves gRPC::grpc linking against a target
# that doesn't exist. Synthesize c-ares::cares via pkg-config as a
# workaround — do not remove as redundant, this reproduces whenever Drogon
# is find_package()'d before gRPC.
if(NOT TARGET c-ares::cares)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(CARES REQUIRED IMPORTED_TARGET libcares)
    add_library(c-ares::cares ALIAS PkgConfig::CARES)
endif()

find_package(gRPC REQUIRED)

# ─────────────────────────────────────────────────────────────────────────────
# Proto codegen — qai_forge.proto lives in the sibling qai-forge/ SDK tree.
#
# protobuf_generate() only emits message code (qai_forge.pb.{h,cc}); service
# stubs (qai_forge.grpc.pb.{h,cc}) require an explicit invocation of protoc
# with the grpc_cpp_plugin, which CMake's bundled protobuf module does not
# wire up automatically.
# ─────────────────────────────────────────────────────────────────────────────
set(PROTO_FILE ${CMAKE_CURRENT_SOURCE_DIR}/../qai-forge/api/grpc/qai_forge.proto)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GENERATED_DIR})

set(PROTO_GEN_HDR ${GENERATED_DIR}/qai_forge.pb.h)
set(PROTO_GEN_SRC ${GENERATED_DIR}/qai_forge.pb.cc)
set(GRPC_GEN_HDR ${GENERATED_DIR}/qai_forge.grpc.pb.h)
set(GRPC_GEN_SRC ${GENERATED_DIR}/qai_forge.grpc.pb.cc)

add_custom_command(
    OUTPUT ${PROTO_GEN_SRC} ${PROTO_GEN_HDR} ${GRPC_GEN_SRC} ${GRPC_GEN_HDR}
    COMMAND $<TARGET_FILE:protobuf::protoc>
        --cpp_out=${GENERATED_DIR}
        --grpc_out=${GENERATED_DIR}
        --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
        -I ${CMAKE_CURRENT_SOURCE_DIR}/../qai-forge/api/grpc
        ${PROTO_FILE}
    DEPENDS ${PROTO_FILE}
    COMMENT "Generating protobuf/gRPC C++ stubs from qai_forge.proto"
    VERBATIM)

add_custom_target(qai_forge_proto_gen DEPENDS ${PROTO_GEN_SRC} ${GRPC_GEN_SRC})

# ─────────────────────────────────────────────────────────────────────────────
# GenieX SDK — native model-manager library (libgeniex.so)
# Headers (geniex.h, geniex_model.h) and the .so are staged into
# /usr/include and /usr/lib by the Dockerfile builder stage. GENIEX_LIB_PATH
# may be set to override the search location for local builds.
# ─────────────────────────────────────────────────────────────────────────────
find_library(GENIEX_LIB
    NAMES geniex libgeniex
    PATHS ${GENIEX_LIB_PATH} /usr/lib
)
if(NOT GENIEX_LIB)
    message(FATAL_ERROR "libgeniex.so not found (set GENIEX_LIB_PATH or stage it into /usr/lib)")
endif()

# Predictive AI postprocessing now lives in qai-forge's extensions/postprocess
# package (see ../qai-forge/extensions/postprocess/) — qaiserve only calls
# through qai_forge::postprocess_extensions, never owns decoder sources.

# ─────────────────────────────────────────────────────────────────────────────
# Source files
# ─────────────────────────────────────────────────────────────────────────────
set(SERVER_SOURCES
    # HTTP layer
    src/main.cpp
    src/controllers/ResponsesController.cpp
    src/controllers/InferController.cpp

    # Client-facing system shared memory (POST/GET /v2/systemsharedmemory/*,
    # requires QAISERVE_ALLOW_CLIENT_SHM=1)
    src/controllers/SharedMemoryController.cpp
    src/shm/SharedMemoryManager.cpp

    # Admin model management (admin-only, requires X-Admin-Token)
    src/controllers/AdminController.cpp
    src/admin/AiHubClient.cpp
    src/admin/DiskSpaceGuard.cpp
    src/admin/GenieXClient.cpp
    src/admin/HfDirectClient.cpp
    src/admin/ModelAssetLock.cpp
    src/admin/ModelFetchJob.cpp

    # OIP v2 — model discovery (GET /v1/models, GET /v2/models, GET /v2/models/{model})
    src/controllers/ModelsController.cpp

    # System One decision endpoint.
    src/controllers/SystemOneController.cpp

    # Inference metrics (GET /v1/metrics)
    src/controllers/MetricsController.cpp

    # OIP v2 — inference (POST /v2/models/{model}/infer|generate|generate_stream)
    # InferController.cpp already listed above; add OIP parsing helpers
    src/oip/OipDTOs.cpp
    src/oip/OipBinaryParser.cpp
    src/oip/MultipartParser.cpp

    # Chat Completions endpoint (OpenAI-compatible API)
    src/ChatCompletionUtils.cpp
    src/ChatCompletionStore.cpp
    src/controllers/ChatCompletionsController.cpp

    # Embeddings endpoint (OpenAI-compatible POST /v1/embeddings, GET /v1/ping)
    src/controllers/EmbeddingsController.cpp

    # Shared utilities (used by HTTP + WebSocket controllers)
    src/ResponsesUtils.cpp
    src/ResponseStore.cpp
    src/TokenBudgetUtils.cpp

    # MCP Layer 1.5 — client infrastructure
    src/mcp/McpStdioClient.cpp
    src/mcp/McpHttpClient.cpp
    src/mcp/McpClientRegistry.cpp
    src/mcp/McpAgenticLoop.cpp

    # Native Tool Registry — in-process tool execution (no subprocess/network)
    # Transport type "native" in McpClientRegistry routes here.
    src/mcp/NativeToolRegistry.cpp
    src/mcp/McpNativeClient.cpp

    # Built-in native tools — add new tools here + one line in main.cpp
    src/tools/DateTimeTool.cpp
    src/tools/CalculatorTool.cpp

    # WebSocket layer — same Drogon instance, same port as HTTP
    src/ws/WsProtocol.cpp
    src/ws/WsConnectionState.cpp
    src/ws/WsResponsesController.cpp

    # gRPC layer — ChatService (unary + streaming) and InferService (predictive
    # tensor inference), same process/model pool as HTTP/WS, own listener port
    # (GRPC_SERVER_PORT, default 50051).
    src/grpc/ChatServiceImpl.cpp
    src/grpc/InferServiceImpl.cpp
    src/grpc/GrpcErrorMapping.cpp
    ${PROTO_GEN_SRC}
    ${GRPC_GEN_SRC}
)

if(QAISERVE_ENABLE_PIPELINES)
    list(APPEND SERVER_SOURCES
        # Pipeline/ensemble HTTP routes — graph compilation/execution lives
        # in ../qai-forge/extensions/pipelines/.
        src/controllers/PipelinesController.cpp
        src/pipelines/QaiServePipelineManager.cpp
    )
endif()

add_executable(qaiserve ${SERVER_SOURCES})
add_dependencies(qaiserve qai_forge_proto_gen)

# ─────────────────────────────────────────────────────────────────────────────
# Include directories
# ─────────────────────────────────────────────────────────────────────────────
target_include_directories(qaiserve PRIVATE
    # QAIServe own headers (controllers/, mcp/, ws/, tools/, ResponsesUtils.h, admin/, grpc/)
    ${CMAKE_CURRENT_SOURCE_DIR}/include

    # qai-forge SDK headers (sibling directory)
    ${CMAKE_CURRENT_SOURCE_DIR}/../qai-forge/include

    # Generated protobuf/gRPC stubs
    ${GENERATED_DIR}
)

# ─────────────────────────────────────────────────────────────────────────────
# Link libraries
# ─────────────────────────────────────────────────────────────────────────────
target_link_libraries(qaiserve PRIVATE
    Drogon::Drogon
    nlohmann_json::nlohmann_json
    qai_forge::qai_forge
    CURL::libcurl
    libzip::zip
    gRPC::grpc++
    protobuf::libprotobuf
    ${GENIEX_LIB}
    OpenSSL::Crypto
    # dlopen/dlsym/dlclose for QAIServe's own unrelated dlopen uses (if any) —
    # PostprocessRegistry's dlopen usage (when enabled) is self-contained
    # inside qai_forge_postprocess_extensions.
    ${CMAKE_DL_LIBS}
)

if(QAISERVE_ENABLE_POSTPROCESS)
    message(STATUS "QAIServe: postprocess extensions ENABLED "
                    "(/v2/models/{model}/infer_postprocess, /v2/postprocesses)")
    target_compile_definitions(qaiserve PRIVATE QAISERVE_ENABLE_POSTPROCESS=1)
    target_link_libraries(qaiserve PRIVATE qai_forge::postprocess_extensions)
else()
    message(STATUS "QAIServe: postprocess extensions DISABLED "
                    "(infer_postprocess/postprocesses routes not compiled)")
endif()

if(QAISERVE_ENABLE_PIPELINES)
    message(STATUS "QAIServe: pipeline extensions ENABLED "
                    "(/v2/pipelines/{name}, /v2/pipelines/{name}/run, /v2/pipelines/run)")
    target_compile_definitions(qaiserve PRIVATE QAISERVE_ENABLE_PIPELINES=1)
    target_link_libraries(qaiserve PRIVATE qai_forge::pipeline_extensions)
else()
    message(STATUS "QAIServe: pipeline extensions DISABLED "
                    "(pipelines routes not compiled)")
endif()

# ─────────────────────────────────────────────────────────────────────────────
# Install
# ─────────────────────────────────────────────────────────────────────────────
install(TARGETS qaiserve DESTINATION bin)

# Install the default MCP server config (if it exists)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/mcp_servers.json)
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/mcp_servers.json
            DESTINATION bin)
endif()
