# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

"""Low-level ctypes bindings for the pinned llama.cpp C API."""

from __future__ import annotations

import ctypes
from typing import Any

class LlamaModelParams(ctypes.Structure):
    """ABI layout of llama_model_params from llama.cpp b10182."""

    _fields_ = [
        ("devices", ctypes.c_void_p),
        ("tensor_buft_overrides", ctypes.c_void_p),
        ("n_gpu_layers", ctypes.c_int32),
        ("split_mode", ctypes.c_int32),
        ("load_mode", ctypes.c_int32),
        ("main_gpu", ctypes.c_int32),
        ("tensor_split", ctypes.POINTER(ctypes.c_float)),
        ("progress_callback", ctypes.c_void_p),
        ("progress_callback_user_data", ctypes.c_void_p),
        ("kv_overrides", ctypes.c_void_p),
        ("vocab_only", ctypes.c_bool),
        ("check_tensors", ctypes.c_bool),
        ("use_extra_bufts", ctypes.c_bool),
        ("no_host", ctypes.c_bool),
        ("no_alloc", ctypes.c_bool),
    ]


class LlamaContextParams(ctypes.Structure):
    """ABI layout of llama_context_params from llama.cpp b10182."""

    _fields_ = [
        ("n_ctx", ctypes.c_uint32),
        ("n_batch", ctypes.c_uint32),
        ("n_ubatch", ctypes.c_uint32),
        ("n_seq_max", ctypes.c_uint32),
        ("n_rs_seq", ctypes.c_uint32),
        ("n_outputs_max", ctypes.c_uint32),
        ("n_threads", ctypes.c_int32),
        ("n_threads_batch", ctypes.c_int32),
        ("ctx_type", ctypes.c_int32),
        ("rope_scaling_type", ctypes.c_int32),
        ("pooling_type", ctypes.c_int32),
        ("attention_type", ctypes.c_int32),
        ("flash_attn_type", ctypes.c_int32),
        ("rope_freq_base", ctypes.c_float),
        ("rope_freq_scale", ctypes.c_float),
        ("yarn_ext_factor", ctypes.c_float),
        ("yarn_attn_factor", ctypes.c_float),
        ("yarn_beta_fast", ctypes.c_float),
        ("yarn_beta_slow", ctypes.c_float),
        ("yarn_orig_ctx", ctypes.c_uint32),
        ("defrag_thold", ctypes.c_float),
        ("cb_eval", ctypes.c_void_p),
        ("cb_eval_user_data", ctypes.c_void_p),
        ("type_k", ctypes.c_int32),
        ("type_v", ctypes.c_int32),
        ("abort_callback", ctypes.c_void_p),
        ("abort_callback_data", ctypes.c_void_p),
        ("embeddings", ctypes.c_bool),
        ("offload_kqv", ctypes.c_bool),
        ("no_perf", ctypes.c_bool),
        ("op_offload", ctypes.c_bool),
        ("swa_full", ctypes.c_bool),
        ("kv_unified", ctypes.c_bool),
        ("samplers", ctypes.c_void_p),
        ("n_samplers", ctypes.c_size_t),
        ("ctx_other", ctypes.c_void_p),
    ]


class LlamaBatch(ctypes.Structure):
    """ABI layout of llama_batch from llama.cpp b10182."""

    _fields_ = [
        ("n_tokens", ctypes.c_int32),
        ("token", ctypes.POINTER(ctypes.c_int32)),
        ("embd", ctypes.POINTER(ctypes.c_float)),
        ("pos", ctypes.POINTER(ctypes.c_int32)),
        ("n_seq_id", ctypes.POINTER(ctypes.c_int32)),
        ("seq_id", ctypes.POINTER(ctypes.POINTER(ctypes.c_int32))),
        ("logits", ctypes.POINTER(ctypes.c_int8)),
    ]


class LlamaCppApi:
    """Load libllama and expose explicitly typed C API functions."""

    def __init__(self, library_path: str, library: Any = None):
        self.library_path = library_path
        try:
            self.lib = library or ctypes.CDLL(
                library_path, mode=ctypes.RTLD_GLOBAL
            )
        except OSError as exc:
            raise RuntimeError(
                f"Failed to load llama.cpp library {library_path!r}: {exc}"
            ) from exc
        self._bind_apis()

    def _bind_apis(self) -> None:
        # 1. Backend initialization
        self.backend_init = self.lib.llama_backend_init
        self.backend_init.restype = None
        self.backend_init.argtypes = []

        # 2. Model lifecycle and metadata
        self.model_default_params = self.lib.llama_model_default_params
        self.model_default_params.restype = LlamaModelParams
        self.model_default_params.argtypes = []

        self.model_load_from_file = self.lib.llama_model_load_from_file
        self.model_load_from_file.restype = ctypes.c_void_p
        self.model_load_from_file.argtypes = [
            ctypes.c_char_p,
            LlamaModelParams,
        ]

        self.model_free = self.lib.llama_model_free
        self.model_free.restype = None
        self.model_free.argtypes = [ctypes.c_void_p]

        self.model_get_vocab = self.lib.llama_model_get_vocab
        self.model_get_vocab.restype = ctypes.c_void_p
        self.model_get_vocab.argtypes = [ctypes.c_void_p]

        self.model_n_embd_out = self.lib.llama_model_n_embd_out
        self.model_n_embd_out.restype = ctypes.c_int32
        self.model_n_embd_out.argtypes = [ctypes.c_void_p]

        self.model_has_encoder = self.lib.llama_model_has_encoder
        self.model_has_encoder.restype = ctypes.c_bool
        self.model_has_encoder.argtypes = [ctypes.c_void_p]

        self.model_has_decoder = self.lib.llama_model_has_decoder
        self.model_has_decoder.restype = ctypes.c_bool
        self.model_has_decoder.argtypes = [ctypes.c_void_p]

        # 3. Context lifecycle
        self.context_default_params = self.lib.llama_context_default_params
        self.context_default_params.restype = LlamaContextParams
        self.context_default_params.argtypes = []

        self.init_from_model = self.lib.llama_init_from_model
        self.init_from_model.restype = ctypes.c_void_p
        self.init_from_model.argtypes = [
            ctypes.c_void_p,
            LlamaContextParams,
        ]

        self.free = self.lib.llama_free
        self.free.restype = None
        self.free.argtypes = [ctypes.c_void_p]

        self.pooling_type = self.lib.llama_pooling_type
        self.pooling_type.restype = ctypes.c_int32
        self.pooling_type.argtypes = [ctypes.c_void_p]

        # 4. Tokenization
        self.tokenize = self.lib.llama_tokenize
        self.tokenize.restype = ctypes.c_int32
        self.tokenize.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_int32,
            ctypes.POINTER(ctypes.c_int32),
            ctypes.c_int32,
            ctypes.c_bool,
            ctypes.c_bool,
        ]

        # 5. Batch execution and embedding retrieval
        self.batch_init = self.lib.llama_batch_init
        self.batch_init.restype = LlamaBatch
        self.batch_init.argtypes = [
            ctypes.c_int32,
            ctypes.c_int32,
            ctypes.c_int32,
        ]

        self.batch_free = self.lib.llama_batch_free
        self.batch_free.restype = None
        self.batch_free.argtypes = [LlamaBatch]

        self.encode = self.lib.llama_encode
        self.encode.restype = ctypes.c_int32
        self.encode.argtypes = [ctypes.c_void_p, LlamaBatch]

        self.decode = self.lib.llama_decode
        self.decode.restype = ctypes.c_int32
        self.decode.argtypes = [ctypes.c_void_p, LlamaBatch]

        self.get_embeddings_seq = self.lib.llama_get_embeddings_seq
        self.get_embeddings_seq.restype = ctypes.POINTER(ctypes.c_float)
        self.get_embeddings_seq.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int32,
        ]

        # 6. Context memory
        self.get_memory = self.lib.llama_get_memory
        self.get_memory.restype = ctypes.c_void_p
        self.get_memory.argtypes = [ctypes.c_void_p]

        self.memory_clear = self.lib.llama_memory_clear
        self.memory_clear.restype = None
        self.memory_clear.argtypes = [ctypes.c_void_p, ctypes.c_bool]
