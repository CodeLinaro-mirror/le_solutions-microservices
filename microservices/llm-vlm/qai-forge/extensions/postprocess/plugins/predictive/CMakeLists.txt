# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

# ─────────────────────────────────────────────────────────────────────────────
# predictive — built-in Predictive AI postprocessing plugins
#
# Each model-specific postprocess builds as its own standalone shared
# library, named after its source file (e.g. src/modules/postprocess-qfd.cpp
# builds postprocess-qfd.so), against the dependency-free postproc_abi ABI
# header (qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h) — no
# qai_forge core dependency, no dependency on this extension package's own
# registry/wrapper implementation. These are loaded at runtime by
# PostprocessRegistry, exactly like a client-supplied plugin dropped into
# POSTPROC_PLUGINS_DIR; nothing here is linked directly into any consumer
# binary (QAIServe, pipeline execution, etc.).
#
# Layout:
#   include/, src/           — postprocess-utils: shared decode/NMS/label
#                               helpers, header-only surface against
#                               postproc_abi types. No qai_forge dependency.
#   include/modules/,          one .h/.cpp pair per model-specific
#   src/modules/                postprocess. Each defines a class
#                               implementing postproc_abi::IPostprocess and
#                               invokes POSTPROC_ABI_EXPORT(ClassName) once at
#                               file scope to define the CreatePostprocess/
#                               DestroyPostprocess/PostprocAbiVersion trio.
#
# Adding a new built-in postprocess requires 2 new files under */modules/ +
# one entry in POSTPROCESS_BUILTIN_MODULES below — nothing else.
# ─────────────────────────────────────────────────────────────────────────────

add_library(qai_forge_postprocess_builtin_utils STATIC
    src/postprocess-utils.cpp
)
target_include_directories(qai_forge_postprocess_builtin_utils PUBLIC
    include
    # Resolves #include "qai_forge/extensions/postprocess/postproc_abi/PostprocAbi.h"
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)
target_link_libraries(qai_forge_postprocess_builtin_utils PUBLIC
    nlohmann_json::nlohmann_json
)
# Linked into SHARED plugin targets below — must be position-independent.
set_target_properties(qai_forge_postprocess_builtin_utils PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Each entry here is a source file base name under src/modules/ — the built
# .so is named identically (e.g. postprocess-qfd -> postprocess-qfd.so).
set(POSTPROCESS_BUILTIN_MODULES
    postprocess-qfd
    postprocess-qpd
    postprocess-yolov8
    postprocess-ssd-mobilenet
    postprocess-hrnet
    postprocess-deeplab-argmax
    transform-linear-schedule
)

set(POSTPROCESS_BUILTIN_TARGETS "")
foreach(module ${POSTPROCESS_BUILTIN_MODULES})
    add_library(${module} SHARED
        src/modules/${module}.cpp
    )
    target_link_libraries(${module} PRIVATE
        qai_forge_postprocess_builtin_utils
        nlohmann_json::nlohmann_json
    )
    set_target_properties(${module} PROPERTIES
        PREFIX ""
        OUTPUT_NAME "${module}"
    )

    list(APPEND POSTPROCESS_BUILTIN_TARGETS ${module})
endforeach()

if(QAI_FORGE_INSTALL)
    install(TARGETS ${POSTPROCESS_BUILTIN_TARGETS}
        DESTINATION lib/qai-forge/extensions/postprocess/plugins
    )
endif()
