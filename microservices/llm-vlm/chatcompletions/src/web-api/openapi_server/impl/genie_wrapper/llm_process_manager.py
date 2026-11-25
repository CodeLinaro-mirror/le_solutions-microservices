#!/usr/bin/env python3
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

"""
LLM Process Manager

Manages LLM subprocess lifecycle and provides execute_request() interface.
Singleton instance for LLM inference delegation.
"""

import asyncio
import threading
from typing import AsyncGenerator, Dict, Any
from pathlib import Path

from openapi_server.impl.genie_wrapper.inference_process_manager import InferenceProcessManager
from openapi_server.impl.genie_wrapper.inference_protocol import (
    ContextLengthExceededError,
    InferenceProtocol,
)
from openapi_server.utils.common_utils import CommonUtils
from openapi_server.impl.constant import SAMPLER_CONFIG_PATH
from openapi_server.logger.logger_config import LoggerConfig

LoggerConfig.initialize()
logger = LoggerConfig.get_logger(__name__)


class LLMProcessManager(InferenceProcessManager):
    """
    LLM process manager singleton.

    Delegates LLM inference to a persistent subprocess.
    """

    _instance = None
    _lock = threading.Lock()

    def __new__(cls):
        if cls._instance is None:
            with cls._lock:
                if cls._instance is None:
                    cls._instance = super().__new__(cls)
                    cls._instance._initialized = False
        return cls._instance

    def __init__(self):
        if not hasattr(self, '_initialized') or not self._initialized:
            super().__init__(process_type="llm")
            self._initialized = True

    @classmethod
    def get_instance(cls) -> 'LLMProcessManager':
        """Get singleton instance."""
        return cls()

    def _get_subprocess_script(self) -> Path:
        """Get path to LLM subprocess script."""
        return Path(__file__).parent / "llm_process.py"

    def _create_init_command(self, model_id: str, config_path: str, sampler_config: str) -> Dict[str, Any]:
        """Create INIT command for LLM subprocess."""
        return InferenceProtocol.create_init_command(
            model=model_id,
            config_file=config_path,
            sampler_config=sampler_config,
            streaming=True  # LLM subprocess always created in streaming mode
        )

    def _create_execute_command(
        self,
        event_id: str,
        prompt: str,
        streaming: bool,
        max_tokens: int,
        temperature: float,
        top_p: float,
        top_k: int,
        presence_penalty: float,
        frequency_penalty: float,
        **kwargs
    ) -> Dict[str, Any]:
        """Create EXECUTE command for LLM subprocess."""
        return InferenceProtocol.create_execute_command(
            event_id=event_id,
            prompt=prompt,
            streaming=streaming,
            max_tokens=max_tokens,
            temperature=temperature,
            top_p=top_p,
            top_k=top_k,
            presence_penalty=presence_penalty,
            frequency_penalty=frequency_penalty
        )

    async def execute_request(
        self,
        event_id: str,
        session_id: str,
        model: str,
        prompt: str,
        streaming: bool = True,
        max_tokens: int = 1024,
        temperature: float = 0.7,
        top_p: float = 0.9,
        top_k: int = -1,
        presence_penalty: float = 0.0,
        frequency_penalty: float = 0.0
    ) -> AsyncGenerator[str, None]:
        """
        Execute LLM request and stream tokens.

        Args:
            event_id: Unique event identifier
            session_id: Session identifier
            model: Model ID
            prompt: Text prompt
            streaming: Whether to stream tokens
            max_tokens: Maximum tokens to generate
            temperature: Sampling temperature
            top_p: Top-p sampling
            presence_penalty: Presence penalty
            frequency_penalty: Frequency penalty

        Yields:
            Generated tokens
        """
        # Lazily initialize the async lock on the running event loop.
        # This serializes concurrent calls to execute_request() so that
        # only one request interacts with the subprocess socket at a time,
        # preventing race conditions in non-ADHOC (non-queued) mode.
        if not hasattr(self, '_async_lock'):
            self._async_lock = asyncio.Lock()

        async with self._async_lock:
            # Get model config path
            config_path = CommonUtils.get_model_config_path(model)
            sampler_config = SAMPLER_CONFIG_PATH

            # Ensure process is running with correct model/session
            await self._ensure_process_running(model, config_path, sampler_config, session_id)

            # Create EXECUTE command
            execute_cmd = self._create_execute_command(
                event_id=event_id,
                prompt=prompt,
                streaming=streaming,
                max_tokens=max_tokens,
                temperature=temperature,
                top_p=top_p,
                top_k=top_k,
                presence_penalty=presence_penalty,
                frequency_penalty=frequency_penalty
            )

            # Execute and yield tokens
            context_rejected = False
            try:
                async for token in self._execute_request_internal(event_id, execute_cmd):
                    yield token
            except ContextLengthExceededError:
                context_rejected = True
                await self._recover_context_overflow()
                raise
            finally:
                # Universal reset: schedule an eager background KV cache reset after
                # every inference (not just ADHOC_MODE). The reset runs concurrently
                # with post-turn processing in TextConversationEvent, which calls
                # _reset_handle() explicitly at the right points. This background task
                # acts as a safety net for paths that don't go through post-turn
                # processing (e.g. error paths, tool call Trip 1).
                logger.debug("Launching eager background RESET after inference")

                async def _eager_reset_safe():
                    try:
                        await asyncio.to_thread(self._send_reset_and_wait)
                        self._just_eager_reset = True
                    except Exception as e:
                        # Socket may already be closed (e.g. process was force-killed due to
                        # client cancellation). This is expected and not an error — the next
                        # call to _ensure_process_running will start a fresh process and reset.
                        logger.debug(f"Eager background RESET skipped (process gone): {e}")
                        self._just_eager_reset = False

                if not context_rejected:
                    self._eager_reset_task = asyncio.create_task(_eager_reset_safe())
