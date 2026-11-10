cmake_minimum_required(VERSION 3.23)

# ─────────────────────────────────────────────────────────────────────────────
# qai_forge_pipeline_extensions — pipeline/ensemble execution.
#
# Owns: PipelineSpec DTOs, JSON (de)serialization, graph compilation
# (dependency extraction + stable topological sort), sequential graph
# execution, and a named-pipeline registry. Consumes core qai-forge ONLY
# through qai_forge::QaiForge::infer()/generate() (see PipelineExecutor.h's
# PipelineServices) — never scheduler/residency/placement internals, and
# never adds pipeline methods to QaiForge.h or PluginRegistry.h.
#
# Depends on qai_forge::postprocess_extensions ONLY through the single
# PostprocessTransformResolver.cpp adapter — every other file in this
# package talks to postprocess/transform plugins exclusively through the
# abstract TransformResolver interface, so a consumer needing a fake
# resolver for tests never has to link the real postprocess extension.
# ─────────────────────────────────────────────────────────────────────────────

add_library(qai_forge_pipeline_extensions SHARED
    src/PipelineSpecJson.cpp
    src/PipelineGraphBuilder.cpp
    src/PipelineGraphExecutor.cpp
    src/PipelineExecutor.cpp
    src/PipelineRegistry.cpp
    src/PipelineFactoryRegistry.cpp
    src/PostprocessTransformResolver.cpp
)
add_library(qai_forge::pipeline_extensions ALIAS
    qai_forge_pipeline_extensions
)

target_include_directories(qai_forge_pipeline_extensions
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/internal
)

target_link_libraries(qai_forge_pipeline_extensions
    PUBLIC
        nlohmann_json::nlohmann_json
    PRIVATE
        # dlopen/dlsym/dlclose for PipelineFactoryRegistry's runtime plugin loading.
        ${CMAKE_DL_LIBS}
)

if(TARGET qai_forge)
    target_link_libraries(qai_forge_pipeline_extensions
        PUBLIC
            qai_forge
    )
endif()

if(NOT TARGET qai_forge_postprocess_extensions)
    message(FATAL_ERROR
        "[qai-forge] QAI_FORGE_BUILD_PIPELINE_EXTENSIONS=ON requires "
        "QAI_FORGE_BUILD_POSTPROCESS_EXTENSIONS=ON as well — the pipeline "
        "package's PostprocessTransformResolver adapter links "
        "qai_forge::postprocess_extensions directly (pipelines sit above "
        "postprocess, which sits above core).")
endif()

target_link_libraries(qai_forge_pipeline_extensions
    PRIVATE
        qai_forge::postprocess_extensions
)

# EXPORT_NAME makes the exported target name match the local ALIAS
# (qai_forge::pipeline_extensions), since ALIAS targets can't be
# install(EXPORT)-ed themselves.
set_target_properties(qai_forge_pipeline_extensions PROPERTIES
    OUTPUT_NAME "qai_forge_pipeline_extensions"
    EXPORT_NAME "pipeline_extensions"
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
)

# Coded pipeline-factory plugins (dlopen'd by PipelineFactoryRegistry) go
# under plugins/ — none shipped by default; add_subdirectory() entries for
# individual coded pipelines belong here when introduced.

if(QAI_FORGE_INSTALL)
    install(TARGETS qai_forge_pipeline_extensions
        EXPORT qai_forgeTargets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )

    install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
    )
endif()
