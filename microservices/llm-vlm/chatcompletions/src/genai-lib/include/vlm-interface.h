//=============================================================================
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear
//=============================================================================

#ifndef VLM_INTERFACE_H
#define VLM_INTERFACE_H

#include "llm-buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle to the C++ VLMObject
typedef void* VLMHandle;

/**
 * @brief Create a VLMObject.
 *
 * @param model    Model identifier string (e.g., "QWEN2_5_VL_3B").
 * @param streaming Enable streaming mode (true) or non‑streaming (false).
 * @return Opaque handle to the created VLMObject.
 */
VLMHandle vlm_create_object(const char* model, const char* config_path, const char* sampler_config_path, bool streaming);

/**
 * @brief Destroy a VLMObject.
 *
 * @param handle Opaque handle returned by vlm_create_object.
 */
void vlm_destroy_object(VLMHandle handle);

/**
 * @brief Perform a VLM completion request with token callback only.
 *
 * @param handle   VLMObject handle.
 * @param query    Pointer to a fully populated Query structure.
 * @param streaming Whether to stream partial results (must match the mode used at creation).
 * @param token_cb Callback invoked for each token. Final token includes finish_reason.
 */
void vlm_chat_completion_create(VLMHandle handle,
                                const Query* query,
                                bool streaming,
                                LLMTokenCallback token_cb);

/**
 * @brief Reset the VLM pipeline state.
 *
 * This is issued after a complete turn. It must not be called between
 * tool-calling trips that intentionally preserve pipeline state.
 *
 * @param handle Opaque handle returned by vlm_create_object.
 */
void vlm_reset_pipeline(VLMHandle handle);
// True only when the native reset succeeded.
bool vlm_reset_pipeline_checked(VLMHandle handle);

#ifdef __cplusplus
}
#endif

#endif // VLM_INTERFACE_H
