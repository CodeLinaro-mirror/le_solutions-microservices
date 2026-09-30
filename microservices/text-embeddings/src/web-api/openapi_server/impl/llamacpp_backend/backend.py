# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

"""Direct llama.cpp backend for GGUF embedding models."""

from __future__ import annotations

import ctypes
import math
import os
import threading
from typing import Any, List, Mapping, Optional

from openapi_server.impl.embedding_backend import EmbeddingBackend
from openapi_server.impl.llamacpp_backend.llama_api import LlamaCppApi

_POOLING_TYPES = {
    "model": -1,
    "none": 0,
    "mean": 1,
    "cls": 2,
    "last": 3,
    "rank": 4,
}
_backend_init_lock = threading.Lock()
_backend_initialized = False


def _int_setting(
    options: Mapping[str, Any],
    key: str,
    env_name: str,
    default: int,
    minimum: int,
) -> int:
    value = options.get(key, os.getenv(env_name, default))
    try:
        parsed = int(value)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"{env_name} must be an integer, got {value!r}") from exc
    if parsed < minimum:
        raise ValueError(f"{env_name} must be >= {minimum}, got {parsed}")
    return parsed


def _bool_setting(
    options: Mapping[str, Any],
    key: str,
    env_name: str,
    default: bool,
) -> bool:
    value = options.get(key, os.getenv(env_name, default))
    if isinstance(value, bool):
        return value
    normalized = str(value).strip().lower()
    if normalized in {"1", "true", "yes", "on"}:
        return True
    if normalized in {"0", "false", "no", "off"}:
        return False
    raise ValueError(f"{env_name} must be a boolean, got {value!r}")


class LlamaCppEmbeddingBackend(EmbeddingBackend):
    """Embedding backend using libllama directly through its C API."""

    backend_lib = "libllama.so"

    @classmethod
    def from_model_path(
        cls,
        model_path: str,
        options: Optional[Mapping[str, Any]] = None,
    ):
        values = dict(options or {})
        dimension = values.get(
            "expected_dimension", os.getenv("T2E_LLAMACPP_EMBED_DIM")
        )
        return cls(
            llama_lib=str(
                values.get(
                    "llama_lib",
                    os.getenv("T2E_LLAMACPP_LIB", "libllama.so"),
                )
            ),
            model_path=model_path,
            context_size=_int_setting(
                values, "context_size", "T2E_LLAMACPP_CONTEXT_SIZE", 2048, 1
            ),
            threads=_int_setting(
                values, "threads", "T2E_LLAMACPP_THREADS", 0, 0
            ),
            batch_size=_int_setting(
                values, "batch_size", "T2E_LLAMACPP_BATCH_SIZE", 2048, 1
            ),
            ubatch_size=_int_setting(
                values, "ubatch_size", "T2E_LLAMACPP_UBATCH_SIZE", 2048, 1
            ),
            pooling=str(
                values.get(
                    "pooling", os.getenv("T2E_LLAMACPP_POOLING", "model")
                )
            ).lower(),
            normalize=_bool_setting(
                values, "normalize", "T2E_LLAMACPP_NORMALIZE", True
            ),
            gpu_layers=_int_setting(
                values, "gpu_layers", "T2E_LLAMACPP_GPU_LAYERS", 0, -1
            ),
            expected_dimension=(
                _int_setting(
                    {"dimension": dimension},
                    "dimension",
                    "T2E_LLAMACPP_EMBED_DIM",
                    1,
                    1,
                )
                if dimension not in (None, "")
                else None
            ),
        )

    def __init__(
        self,
        llama_lib: str,
        model_path: str,
        context_size: int,
        threads: int,
        batch_size: int,
        ubatch_size: int,
        pooling: str,
        normalize: bool,
        gpu_layers: int,
        expected_dimension: Optional[int],
        library: Optional[Any] = None,
    ):
        if not os.path.isfile(model_path):
            raise ValueError(f"llama.cpp model file does not exist: {model_path}")
        if os.path.splitext(model_path)[1].lower() != ".gguf":
            raise ValueError(f"llama.cpp requires a .gguf model, got {model_path!r}")
        if pooling not in _POOLING_TYPES:
            raise ValueError(
                "T2E_LLAMACPP_POOLING must be one of "
                f"{', '.join(sorted(_POOLING_TYPES))}; got {pooling!r}"
            )

        self.llama_lib          = llama_lib
        self.model_path         = os.path.realpath(model_path)
        self.context_size       = context_size
        self.threads            = threads
        self.batch_size         = batch_size
        self.ubatch_size        = ubatch_size
        self.pooling            = pooling
        self.normalize          = normalize
        self.gpu_layers         = gpu_layers
        self.expected_dimension = expected_dimension
        self._uses_encoder      = False

        self.model_handle       = ctypes.c_void_p()
        self.context_handle     = ctypes.c_void_p()
        self.vocab_handle       = ctypes.c_void_p()
        self.api                = LlamaCppApi(llama_lib, library=library)

        self._initialize_backend()
        self._load_model()

    def _initialize_backend(self) -> None:
        global _backend_initialized
        with _backend_init_lock:
            if not _backend_initialized:
                self.api.backend_init()
                _backend_initialized = True

    def _load_model(self) -> None:
        model_params = self.api.model_default_params()
        model_params.n_gpu_layers = self.gpu_layers
        self.model_handle = self.api.model_load_from_file(
            self.model_path.encode("utf-8"), model_params
        )
        if not self.model_handle:
            raise RuntimeError(
                f"Failed to load GGUF model {self.model_path!r}"
            )

        context_params = self.api.context_default_params()
        context_params.n_ctx = self.context_size
        context_params.n_batch = self.batch_size
        context_params.n_ubatch = self.ubatch_size
        context_params.n_seq_max = 1
        if self.threads:
            context_params.n_threads = self.threads
            context_params.n_threads_batch = self.threads
        context_params.pooling_type = _POOLING_TYPES[self.pooling]
        context_params.embeddings = True
        context_params.kv_unified = True

        self.context_handle = self.api.init_from_model(
            self.model_handle, context_params
        )
        if not self.context_handle:
            self.close()
            raise RuntimeError(
                f"Failed to create llama.cpp context for {self.model_path!r}"
            )

        has_encoder = bool(self.api.model_has_encoder(self.model_handle))
        has_decoder = bool(self.api.model_has_decoder(self.model_handle))
        if has_encoder and has_decoder:
            self.close()
            raise RuntimeError(
                "Encoder-decoder models are unsupported for embeddings"
            )
        if not has_encoder and not has_decoder:
            self.close()
            raise RuntimeError("Model has neither an encoder nor a decoder")
        self._uses_encoder = has_encoder

        self.vocab_handle = self.api.model_get_vocab(self.model_handle)
        if not self.vocab_handle:
            self.close()
            raise RuntimeError("Failed to obtain llama.cpp vocabulary")

        self._dimension = int(self.api.model_n_embd_out(self.model_handle))
        if self._dimension <= 0:
            self.close()
            raise RuntimeError("Model has an invalid embedding dimension")
        if (
            self.expected_dimension is not None
            and self.expected_dimension != self._dimension
        ):
            actual = self._dimension
            self.close()
            raise RuntimeError(
                f"Embedding dimension mismatch: expected "
                f"{self.expected_dimension}, got {actual}"
            )
        if int(self.api.pooling_type(self.context_handle)) == 0:
            self.close()
            raise RuntimeError(
                "Token-level pooling is unsupported; configure an embedding "
                "pooling type such as model, mean, cls, or last"
            )

    def encode_tokens(self, text: str) -> List[int]:
        if not isinstance(text, str):
            raise TypeError("text must be a string")
        if not self.vocab_handle:
            raise RuntimeError("llama.cpp backend is closed")

        encoded = text.encode("utf-8")
        capacity = max(8, len(encoded) + 8)
        while True:
            tokens = (ctypes.c_int32 * capacity)()
            count = int(
                self.api.tokenize(
                    self.vocab_handle,
                    encoded,
                    len(encoded),
                    tokens,
                    capacity,
                    True,
                    True,
                )
            )
            if count >= 0:
                return [int(tokens[index]) for index in range(count)]
            if count == -(2**31):
                raise RuntimeError("llama.cpp tokenization overflow")
            capacity = -count

    @staticmethod
    def _normalize(vector: List[float]) -> List[float]:
        norm = math.sqrt(sum(value * value for value in vector))
        if norm == 0.0:
            return vector
        return [value / norm for value in vector]

    def _run_single(self, text: str) -> List[float]:
        if not self.context_handle:
            raise RuntimeError("llama.cpp backend is closed")

        tokens = self.encode_tokens(text)
        if not tokens:
            raise RuntimeError("llama.cpp produced no input tokens")
        if len(tokens) > self.batch_size:
            raise ValueError(
                f"Input has {len(tokens)} tokens, exceeding batch size "
                f"{self.batch_size}"
            )

        batch = self.api.batch_init(len(tokens), 0, 1)
        try:
            batch.n_tokens = len(tokens)
            for index, token in enumerate(tokens):
                batch.token[index] = token
                batch.pos[index] = index
                batch.n_seq_id[index] = 1
                batch.seq_id[index][0] = 0
                batch.logits[index] = 1

            memory = self.api.get_memory(self.context_handle)
            if memory:
                self.api.memory_clear(memory, True)

            if self._uses_encoder:
                result = int(self.api.encode(self.context_handle, batch))
                operation = "llama_encode"
            else:
                result = int(self.api.decode(self.context_handle, batch))
                operation = "llama_decode"
            if result != 0:
                raise RuntimeError(f"{operation} failed with status {result}")

            pointer = self.api.get_embeddings_seq(self.context_handle, 0)
            if not pointer:
                raise RuntimeError("llama.cpp returned no pooled embedding")

            vector = [float(pointer[index]) for index in range(self._dimension)]
            return self._normalize(vector) if self.normalize else vector
        finally:
            self.api.batch_free(batch)

    def embed_texts(self, texts: List[str]) -> List[List[float]]:
        if not isinstance(texts, list) or not texts:
            raise ValueError("texts must be a non-empty list of strings")
        if any(not isinstance(text, str) for text in texts):
            raise TypeError("every embedding input must be a string")

        vectors = [self._run_single(text) for text in texts]
        for index, vector in enumerate(vectors):
            if len(vector) != self._dimension:
                raise RuntimeError(
                    f"Embedding dimension mismatch at index {index}: expected "
                    f"{self._dimension}, got {len(vector)}"
                )
            if any(not math.isfinite(value) for value in vector):
                raise RuntimeError(
                    f"llama.cpp returned a non-finite embedding at index {index}"
                )
        return vectors

    def close(self) -> None:
        context, self.context_handle = (
            self.context_handle,
            ctypes.c_void_p(),
        )
        model, self.model_handle = self.model_handle, ctypes.c_void_p()
        self.vocab_handle = ctypes.c_void_p()
        if context:
            self.api.free(context)
        if model:
            self.api.model_free(model)

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass
