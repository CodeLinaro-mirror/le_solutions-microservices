#!/usr/bin/env python3
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

"""
VLM Process Manager

Manages VLM subprocess lifecycle and provides execute_request() interface.
Singleton instance for VLM inference delegation.
"""

import asyncio
import base64
import threading
from typing import AsyncGenerator, Dict, Any, Optional, Tuple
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


class VLMProcessManager(InferenceProcessManager):
    """
    VLM process manager singleton.

    Delegates VLM inference to a persistent subprocess.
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
            super().__init__(process_type="vlm")
            # VLM models take longer to load (vision encoder + LLM)
            self.init_timeout = 300  # 5 minutes
            self._initialized = True

    @classmethod
    def get_instance(cls) -> 'VLMProcessManager':
        """Get singleton instance."""
        return cls()

    def _get_subprocess_script(self) -> Path:
        """Get path to VLM subprocess script."""
        return Path(__file__).parent / "vlm_process.py"

    def _create_init_command(self, model_id: str, config_path: str, sampler_config: str) -> Dict[str, Any]:
        """Create INIT command for VLM subprocess."""
        return InferenceProtocol.create_init_command(
            model=model_id,
            config_file=config_path,
            sampler_config=sampler_config,
            streaming=True  # VLM subprocess always created in streaming mode
        )

    def _send_reset_and_wait(self):
        """Reset the native VLM pipeline and wait for its READY response."""
        logger.info("Resetting native VLM pipeline state")
        super()._send_reset_and_wait()

    async def reset_pipeline(self):
        """Serialize and asynchronously reset the native VLM pipeline."""
        if not hasattr(self, '_async_lock'):
            self._async_lock = asyncio.Lock()

        async with self._async_lock:
            await asyncio.to_thread(self._send_reset_and_wait)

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
        """Create EXECUTE command for VLM subprocess."""
        # Extract VLM-specific parameters
        image_data_b64 = kwargs.get('image_data_b64')
        image_size = kwargs.get('image_size')
        preserve_pipeline_state = kwargs.get('preserve_pipeline_state', False)
        reset_after_request = kwargs.get('reset_after_request', True)

        return InferenceProtocol.create_execute_command(
            event_id=event_id,
            prompt=prompt,
            streaming=streaming,
            max_tokens=max_tokens,
            temperature=temperature,
            top_p=top_p,
            top_k=top_k,
            presence_penalty=presence_penalty,
            frequency_penalty=frequency_penalty,
            image_data_b64=image_data_b64,
            image_size=image_size,
            preserve_pipeline_state=preserve_pipeline_state,
            reset_after_request=reset_after_request
        )

    async def execute_request(
        self,
        event_id: str,
        session_id: str,
        model: str,
        prompt: str,
        image_bytes: Optional[bytes] = None,
        image_size: Optional[Tuple[int, int]] = None,
        streaming: bool = True,
        max_tokens: int = 1024,
        temperature: float = 0.7,
        top_p: float = 0.9,
        top_k: int = -1,
        presence_penalty: float = 0.0,
        frequency_penalty: float = 0.0,
        preserve_pipeline_state: bool = False,
        reset_after_request: bool = True
    ) -> AsyncGenerator[str, None]:
        """
        Execute VLM request and stream tokens.

        Args:
            event_id: Unique event identifier
            session_id: Session identifier
            model: Model ID
            prompt: Text prompt
            image_bytes: Image data as bytes (optional)
            image_size: Image size as (width, height) tuple (optional)
            streaming: Whether to stream tokens
            max_tokens: Maximum tokens to generate
            temperature: Sampling temperature
            top_p: Top-p sampling
            top_k: Top-k sampling
            presence_penalty: Presence penalty
            frequency_penalty: Frequency penalty
            preserve_pipeline_state: Preserve VLM state for a continuation
            reset_after_request: Reset VLM state after this request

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

            # Ensure process is running with correct model/session. A
            # continuation must not perform an automatic pre-execution reset,
            # otherwise the native image/pipeline state from trip 1 is lost.
            await self._ensure_process_running(
                model,
                config_path,
                sampler_config,
                session_id,
                preserve_pipeline_state=preserve_pipeline_state,
            )

            # Encode image data if provided
            image_data_b64 = None
            if image_bytes:
                image_data_b64 = base64.b64encode(image_bytes).decode('utf-8')
                logger.info(f"Event {event_id}: Encoded image data ({len(image_bytes)} bytes -> {len(image_data_b64)} chars)")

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
                frequency_penalty=frequency_penalty,
                image_data_b64=image_data_b64,
                image_size=image_size,
                preserve_pipeline_state=preserve_pipeline_state,
                reset_after_request=reset_after_request
            )

            # Execute and yield tokens. A failed request must always reset
            # native state, even when the successful path is preserving state
            # for a tool continuation.
            request_succeeded = False
            context_rejected = False
            try:
                async for token in self._execute_request_internal(event_id, execute_cmd):
                    yield token
                request_succeeded = True
            except ContextLengthExceededError:
                context_rejected = True
                await self._recover_context_overflow()
                raise
            finally:
                if not context_rejected and (reset_after_request or not request_succeeded):
                    logger.info(
                        f"Event {event_id}: Resetting VLM pipeline after "
                        f"{'successful' if request_succeeded else 'failed'} request"
                    )
                    await asyncio.to_thread(self._send_reset_and_wait)

    async def _execute_request_internal(
        self,
        event_id: str,
        execute_cmd: Dict[str, Any]
    ) -> AsyncGenerator[str, None]:
        """
        Execute request and stream tokens via named pipe.
        """
        import tempfile
        import os
        import json
        import queue
        import asyncio
        import time
        from openapi_server.impl.genie_wrapper.inference_protocol import ResponseType

        # Create named pipe
        pipe_path = tempfile.mktemp(suffix='.fifo', prefix='vlm_')
        os.mkfifo(pipe_path)
        logger.info(f"Event {event_id}: Created named pipe: {pipe_path}")

        # Add pipe path to command
        execute_cmd["pipe_path"] = pipe_path

        try:
            # Send EXECUTE command over socket
            self._send_command(execute_cmd)
            logger.info(f"Event {event_id}: Sent EXECUTE command")

            # Create queue for tokens
            token_queue = queue.Queue()
            pipe_done = threading.Event()
            socket_done = threading.Event()

            def read_pipe():
                try:
                    # A request can fail before opening its FIFO writer. A
                    # nonblocking reader can still exit once event READY arrives.
                    pipe_fd = os.open(pipe_path, os.O_RDONLY | os.O_NONBLOCK)
                    buffered = b""
                    try:
                        while True:
                            try:
                                chunk = os.read(pipe_fd, 65536)
                            except BlockingIOError:
                                chunk = b""
                            if not chunk:
                                if socket_done.is_set():
                                    break
                                time.sleep(0.01)
                                continue
                            buffered += chunk
                            while b"\n" in buffered:
                                line, buffered = buffered.split(b"\n", 1)
                                try:
                                    data = json.loads(line)
                                except json.JSONDecodeError:
                                    continue
                                if data['type'] == 'token':
                                    token_queue.put(data['content'])
                                elif data['type'] == 'done':
                                    # Do not stop on DONE; keep draining until writer closes
                                    # to avoid BrokenPipeError in the subprocess callback.
                                    logger.debug(f"Event {event_id}: Pipe reported DONE")
                                elif data['type'] == 'error':
                                    token_queue.put(InferenceProtocol.inference_error(data['message']))
                                    # Keep reading to EOF so the writer side can close cleanly.
                    finally:
                        os.close(pipe_fd)
                except Exception as e:
                    logger.error(f"Event {event_id}: Error reading pipe: {e}")
                    token_queue.put(InferenceProtocol.inference_error(str(e)))
                finally:
                    pipe_done.set()

            def read_socket():
                try:
                    while True:
                        response = self._read_response(timeout=self.execute_timeout)
                        response_type = response["type"]
                        response_event_id = response.get("event_id")

                        if response_type == ResponseType.READY.value:
                            # Ignore stale READY from another event to avoid
                            # prematurely ending the current stream.
                            if response_event_id and response_event_id != event_id:
                                logger.warning(
                                    f"Event {event_id}: Ignoring stale READY for event {response_event_id}"
                                )
                                continue
                            if response_event_id is None:
                                logger.warning(
                                    f"Event {event_id}: Ignoring READY without event_id while waiting for stream completion"
                                )
                                continue
                            logger.debug(f"Event {event_id}: Received matching READY, stream complete")
                            socket_done.set()
                            break
                        elif response_type == ResponseType.ERROR.value:
                            if response_event_id and response_event_id != event_id:
                                logger.warning(
                                    f"Event {event_id}: Ignoring stale ERROR for event {response_event_id}"
                                )
                                continue
                            if response_event_id is None:
                                continue
                            error_msg = response.get("message", "Unknown error")
                            token_queue.put(InferenceProtocol.inference_error(error_msg))
                            # ERROR is followed by event READY. Drain it before
                            # a RESET reader is allowed to use the same socket.
                        # Ignore TOKEN/DONE over socket since we use pipe
                except Exception as e:
                    logger.error(f"Event {event_id}: Error reading socket: {e}")
                    token_queue.put(InferenceProtocol.inference_error(str(e)))
                    socket_done.set()

            pipe_thread = threading.Thread(
                target=read_pipe,
                daemon=True,
                name=f"VLMPipeReader-{event_id}"
            )
            socket_thread = threading.Thread(
                target=read_socket,
                daemon=True,
                name=f"VLMSocketReader-{event_id}"
            )

            pipe_thread.start()
            socket_thread.start()

            # Save errors until both readers have finished. Reset must never
            # compete with either the FIFO writer or the event socket reader.
            pending_error = None
            while True:
                try:
                    token = token_queue.get_nowait()
                except queue.Empty:
                    if pipe_done.is_set() and socket_done.is_set() and token_queue.empty():
                        break
                    await asyncio.sleep(0.01)
                    continue

                if isinstance(token, Exception):
                    if pending_error is None or isinstance(token, ContextLengthExceededError):
                        pending_error = token
                    continue

                if pending_error is None:
                    yield token

            pipe_thread.join(timeout=2.0)
            socket_thread.join(timeout=2.0)
            if pending_error:
                raise pending_error

        except Exception as e:
            logger.error(f"Event {event_id}: Error executing request: {e}", exc_info=True)
            raise
        finally:
            if os.path.exists(pipe_path):
                try:
                    os.unlink(pipe_path)
                except Exception as e:
                    logger.warning(f"Failed to clean up pipe {pipe_path}: {e}")
