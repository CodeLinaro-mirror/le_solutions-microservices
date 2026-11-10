cmake_minimum_required(VERSION 3.23)

# ─────────────────────────────────────────────────────────────────────────────
# qai_forge_postprocess_extensions — reusable postprocess/transform ABI,
# registry, wrappers, and ABI conversion.
#
# Reusable by QAIServe, pipeline execution, or any other consumer. Links
# qai_forge core but is a SEPARATE target from libqai_forge.so; no
# postprocess source file is compiled into core.
# ─────────────────────────────────────────────────────────────────────────────

add_library(qai_forge_postprocess_extensions SHARED
    src/PostprocessRegistry.cpp
    src/PostprocessPlugin.cpp
    src/TransformPlugin.cpp
    src/PostprocessAbiConvert.cpp
    src/imsdk_bridge/ImsdkModuleHandle.cpp
    src/imsdk_bridge/ImsdkCapsParser.cpp
    src/imsdk_bridge/ImsdkPostprocessAdapter.cpp
)
add_library(qai_forge::postprocess_extensions ALIAS
    qai_forge_postprocess_extensions
)

target_include_directories(qai_forge_postprocess_extensions
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(qai_forge_postprocess_extensions
    PUBLIC
        nlohmann_json::nlohmann_json
    PRIVATE
        # dlopen/dlsym/dlclose for PostprocessRegistry's runtime plugin loading.
        ${CMAKE_DL_LIBS}
)

if(TARGET qai_forge)
    target_link_libraries(qai_forge_postprocess_extensions
        PUBLIC
            qai_forge
    )
endif()

# EXPORT_NAME makes the exported target name match the local ALIAS
# (qai_forge::postprocess_extensions), since ALIAS targets can't be
# install(EXPORT)-ed themselves.
set_target_properties(qai_forge_postprocess_extensions PROPERTIES
    OUTPUT_NAME "qai_forge_postprocess_extensions"
    EXPORT_NAME "postprocess_extensions"
    CXX_VISIBILITY_PRESET default
    VISIBILITY_INLINES_HIDDEN OFF
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
)

# ── Built-in predictive postprocess plugins ──────────────────────────────────
# Standalone .so files, loaded at runtime by PostprocessRegistry — never
# linked into qai_forge_postprocess_extensions or any other target.
add_subdirectory(plugins/predictive)

if(QAI_FORGE_INSTALL)
    install(TARGETS qai_forge_postprocess_extensions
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
