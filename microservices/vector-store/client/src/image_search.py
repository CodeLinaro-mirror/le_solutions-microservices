# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

"""On-device image retrieval via QAIServe joint embeddings and vector-store.

Embed images and exit: python3 image_search.py embed
Search existing images: python3 image_search.py query
Close all Weston image widgets: python3 image_search.py close
Defaults: images/ beside src/, store sample-images, localhost services.
Choose a command explicitly; query never re-indexes images.
See ../IMAGE_SEARCH.md for service/model prerequisites and display options.
"""

import argparse
import base64
from io import BytesIO
import math
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
from typing import Any, Dict, List, Optional
from urllib.parse import quote

import requests
from PIL import Image

if __package__:
    from .client import SearchResponse, SearchResult, VectorStoreClient
else:
    from client import SearchResponse, SearchResult, VectorStoreClient


DIMENSIONS = 768
MAX_IMAGE_BYTES = 8 * 1024 * 1024
MAX_IMAGE_PIXELS = 20_000_000
IMAGE_EXTENSIONS = {".png", ".jpg", ".jpeg"}
DEFAULT_MODEL = "embeddinggemma-2-joint-llamacpp-Q8_0"
DEFAULT_IMAGE_PROMPT = "Represent the visual content of this image."
APPLICATION = "qaiserve_image_search"
IMAGE_TIMEOUT_SECONDS = 300


class ImageFiles:
    """Local image discovery and validated encoding for the QAIServe API."""

    @staticmethod
    def image_data_url(path: Path) -> str:
        """Validate actual PNG/JPEG bytes and dimensions before sending."""
        with path.open("rb") as stream:
            raw = stream.read(MAX_IMAGE_BYTES + 1)

        if not raw or len(raw) > MAX_IMAGE_BYTES:
            raise ValueError(
                f"Image must be nonempty and at most 8 MiB: {path}")

        # Verify the exact bytes that will be sent, not a second read of the path.
        with Image.open(BytesIO(raw)) as image:
            mime = {"PNG": "image/png", "JPEG": "image/jpeg"}.get(image.format)

            if mime is None:
                raise ValueError(f"Only PNG/JPEG images are supported: {path}")

            if image.width * image.height > MAX_IMAGE_PIXELS:
                raise ValueError(f"Image exceeds 20 million pixels: {path}")
            image.verify()

        return f"data:{mime};base64,{base64.b64encode(raw).decode('ascii')}"

    @staticmethod
    def discover_images(root: Path, recursive: bool = True) -> List[Path]:
        if not root.is_dir():
            raise ValueError(f"Image path is not a directory: {root}")

        candidates = root.rglob("*") if recursive else root.iterdir()
        # Resolve and deduplicate aliases; exclude images outside the input root.
        paths = set()

        for path in candidates:
            if path.is_file() and path.suffix.lower() in IMAGE_EXTENSIONS:
                resolved = path.resolve()
                try:
                    resolved.relative_to(root)
                except ValueError:
                    continue
                paths.add(resolved)

        if not paths:
            raise ValueError(f"No PNG/JPEG images found in {root}")

        return sorted(paths)


class ImageVectorStoreClient(VectorStoreClient):
    """Derived SDK with strict errors, QAIServe embedding and vector search."""

    def __init__(self, base_url: str, qaiserve_url: str, model: str, timeout: float):
        super().__init__(base_url)

        self.qaiserve_url = qaiserve_url.rstrip("/")
        self.model = model
        self.timeout = timeout

    @staticmethod
    def normalized_vector(vector: Any) -> List[float]:
        """Reject malformed vectors instead of silently padding/truncating them."""

        if not isinstance(vector, list) or len(vector) != DIMENSIONS:
            raise ValueError("Expected exactly 768 embedding dimensions")

        if any(isinstance(v, bool) or not isinstance(v, (int, float)) for v in vector):
            raise ValueError("Embedding must contain only finite numbers")

        values = [float(v) for v in vector]

        if not all(math.isfinite(v) for v in values):
            raise ValueError("Embedding must contain only finite numbers")

        norm = math.hypot(*values)

        if not math.isfinite(norm) or norm == 0:
            raise ValueError("Embedding must be finite and nonzero")

        return [v / norm for v in values]

    @staticmethod
    def validate_text(text: str) -> str:
        if not text.strip() or len(text.encode("utf-8")) > 32768:
            raise ValueError(
                "Text must be nonblank and at most 32768 UTF-8 bytes")

        return text

    def _check_response(self, response: requests.Response) -> requests.Response:
        try:
            response.raise_for_status()
        except requests.HTTPError as error:
            try:
                data = response.json()
                detail = data.get("detail", data.get("error", response.text))
            except (ValueError, AttributeError):
                detail = response.text
            raise requests.HTTPError(
                f"{error}: {str(detail)[:1000]}", response=response
            ) from error

        return response

    def _perform_post(self, url: str, payload: Dict[str, Any]) -> requests.Response:
        return self._check_response(
            requests.post(url, json=payload, timeout=self.timeout)
        )

    def _perform_get(self, url: str) -> requests.Response:
        return self._check_response(requests.get(url, timeout=self.timeout))

    def store_url(self, store_id: str) -> str:
        return f"{self.base_url}/v1/vector_stores/{quote(store_id, safe='')}"

    def get_store(self, store_id: str) -> Dict[str, Any]:
        return self._perform_get(self.store_url(store_id)).json()

    def create_image_store(self, store_id: str, metadata: Dict[str, Any]) -> Dict[str, Any]:
        store = None
        try:
            store = self.get_store(store_id)
        except requests.HTTPError as error:
            if error.response is None or error.response.status_code != 404:
                raise

        if store is not None:
            existing = store.get("metadata") or {}
            if (store.get("embedding_model") != self.model
                    or store.get("embedding_dim") != DIMENSIONS
                    or store.get("status") != "active"
                    or any(existing.get(key) != metadata[key] for key in (
                        "application", "image_root", "image_prompt", "normalized"
                    ))):
                raise ValueError(
                    f"Store '{store_id}' uses different image/model settings. Use a new --store-id."
                )
            print(
                f"Store '{store_id}' already exists; reusing it.", flush=True)
            return existing

        # HTTP 404: the store does not exist, so create it.
        data = self._perform_post(
            f"{self.base_url}/v1/vector_stores",
            {
                "id": store_id,
                "name": f"Image search: {metadata['image_root']}",
                "embedding_model": self.model,
                "embedding_dim": DIMENSIONS,
                "metadata": metadata,
            }
        ).json()

        if data.get("id") != store_id or data.get("status") != "active":
            raise RuntimeError(
                f"Vector store creation was not confirmed: {data}")
        return metadata

    def set_index_metadata(self, store_id: str, metadata: Dict[str, Any]) -> None:
        data = self._check_response(requests.patch(
            self.store_url(store_id), json={"metadata": metadata},
            timeout=self.timeout,
        )).json()
        if data.get("metadata", {}).get("index_complete") is not metadata["index_complete"]:
            raise RuntimeError("Vector store did not confirm indexing status")

    def complete_index(self, store_id: str, metadata: Dict[str, Any]) -> None:
        self.set_index_metadata(store_id, metadata)

    def image_exists(self, store_id: str, path: Path, image_root: Path) -> bool:
        # The existing search API supports exact metadata containment filters.
        # A unit vector is sufficient for this lookup; no QAIServe inference needed.
        probe = [1.0] + [0.0] * (DIMENSIONS - 1)
        response = self.search_vector(store_id, probe, {
            "application": APPLICATION,
            "image_root": str(image_root),
            "image_path": str(path),
            "embedding_model": self.model,
        })
        return any(result.metadata.get("image_path") == str(path)
                   for result in response.results)

    def embed(self, text: str, image: Optional[Path] = None) -> List[float]:
        self.validate_text(text)
        if image is None:
            logical_input = text
        else:
            # Match qai-forge's joint example: image first, then text.
            logical_input = {"content": [
                {"type": "image_url", "image_url": {
                    "url": ImageFiles.image_data_url(image)}},
                {"type": "text", "text": text},
            ]}
        data = self._perform_post(f"{self.qaiserve_url}/v1/embeddings", {
            "model": self.model,
            "input": logical_input,
            "encoding_format": "float",
        }).json()
        items = data.get("data")
        if data.get("model") != self.model:
            raise RuntimeError("QAIServe returned a different embedding model")
        if not isinstance(items, list) or len(items) != 1 or items[0].get("index") != 0:
            raise RuntimeError(
                "QAIServe must return exactly one embedding with index 0")
        return self.normalized_vector(items[0].get("embedding"))

    def insert_image(self, store_id: str, path: Path, vector: List[float],
                     metadata: Dict[str, Any]) -> None:
        data = self._perform_post(f"{self.store_url(store_id)}/insert_with_vectors", {
            "file_id": str(path),
            "chunks": [{"text": str(path), "metadata": metadata}],
            "embeddings": [self.normalized_vector(vector)],
        }).json()
        if data.get("status") != "completed" or data.get("inserted_count") != 1:
            raise RuntimeError(
                f"Image insertion was not confirmed for {path}: {data}")

    def search_vector(self, store_id: str, vector: List[float],
                      metadata_filter: Dict[str, Any]) -> SearchResponse:
        data = self._perform_post(f"{self.store_url(store_id)}/search", {
            "query_vector": self.normalized_vector(vector),
            "embedding_model": self.model,
            "top_k": 5,
            # Include negative cosine scores rather than arbitrarily hiding matches.
            "score_threshold": -1.0,
            "filter": metadata_filter,
        }).json()
        if data.get("retrieval_status") not in {"ok", "no_match", "below_threshold"}:
            raise RuntimeError(f"Invalid vector-store search response: {data}")
        results = [
            SearchResult(
                id=item["id"], score=float(item["score"]), text=item["text"],
                metadata=item.get("metadata") or {}, file_id=item.get("file_id") or "",
            )
            for item in data.get("results", [])
        ]
        if any(not math.isfinite(item.score) for item in results):
            raise RuntimeError("Vector store returned nonfinite search scores")
        results.sort(key=lambda item: item.score, reverse=True)
        return SearchResponse(
            results=results[:5],
            retrieval_status=data["retrieval_status"],
            best_score_found=results[0].score if results else 0.0,
            embedding_latency_ms=data.get("embedding_latency_ms", 0),
            search_latency_ms=data.get("search_latency_ms", 0),
        )


class ImageDisplay:
    """Image-viewer integration, including on-device Weston session defaults."""

    @staticmethod
    def close_images() -> None:
        """Send SIGTERM to all weston-image processes accessible to this user."""
        try:
            result = subprocess.run(
                ["pkill", "-x", "weston-image"],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=10,
            )
        except FileNotFoundError:
            raise RuntimeError(
                "Cannot close Weston images: pkill is not installed or is not in PATH."
            ) from None
        except subprocess.TimeoutExpired:
            raise RuntimeError(
                "Closing Weston images timed out after 10 seconds."
            ) from None

        if result.returncode == 0:
            print("Sent close signal to all weston-image widgets.", flush=True)
        elif result.returncode == 1 and not result.stderr.strip():
            print("No weston-image widgets are running.", flush=True)
        else:
            detail = result.stderr.strip() or result.stdout.strip()
            raise RuntimeError(
                f"Cannot close Weston images: pkill returned status {result.returncode}"
                + (f": {detail}" if detail else ".")
            )

    @staticmethod
    def display_environment() -> Dict[str, str]:
        """Use the device's Weston session, preserving user settings."""
        environment = os.environ.copy()
        if not environment.get("DISPLAY"):
            runtime = environment.get("XDG_RUNTIME_DIR") or "/dev/socket/weston"
            display = environment.get("WAYLAND_DISPLAY") or "wayland-1"
            socket = Path(display) if Path(
                display).is_absolute() else Path(runtime) / display
            if socket.is_socket():
                if not environment.get("XDG_RUNTIME_DIR"):
                    environment["XDG_RUNTIME_DIR"] = runtime
                if not environment.get("WAYLAND_DISPLAY"):
                    environment["WAYLAND_DISPLAY"] = display
        return environment

    @classmethod
    def display_image(cls, path: Path, viewer: Optional[str] = None) -> None:
        """Open a local image without a shell. Display failure preserves results."""
        try:
            if not path.is_file():
                raise ValueError(f"Best-match image no longer exists: {path}")
            environment = cls.display_environment()
            weston_viewer = shutil.which("weston-image")
            if viewer:
                command = shlex.split(viewer)
                if not command:
                    raise ValueError("--viewer must name a program")
            elif environment.get("WAYLAND_DISPLAY") and weston_viewer:
                command = [weston_viewer]
            else:
                if not (environment.get("DISPLAY") or environment.get("WAYLAND_DISPLAY")):
                    raise RuntimeError(
                        "No graphical session. Use --no-display or --viewer with a framebuffer viewer."
                    )
                opener = shutil.which("xdg-open")
                if not opener:
                    raise RuntimeError(
                        "No image viewer found. Specify an installed program with --viewer.")
                subprocess.run([opener, str(path.resolve())],
                               env=environment, check=True, timeout=15)
                return
            # Native viewers remain open after a one-shot query or ADB command exits.
            process = subprocess.Popen(
                command + [str(path.resolve())],
                env=environment,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            try:
                status = process.wait(timeout=1)
            except subprocess.TimeoutExpired:
                print(f"Opened image using {command[0]}: {path}", flush=True)
            else:
                if status != 0:
                    raise RuntimeError(
                        f"Image viewer exited with status {status}: {command[0]}")
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            print(f"Display warning: {error}", file=sys.stderr)


class ImageSearchApplication:
    """Orchestrate indexing, querying, display, and command-line execution."""

    def __init__(self, client: ImageVectorStoreClient, args: argparse.Namespace):
        self.client = client
        self.args = args
        self.root = args.images.resolve()
        self.store_id = args.store_id
        self.display = ImageDisplay()

    def index(self) -> None:
        paths = ImageFiles.discover_images(
            self.root, not self.args.no_recursive)

        metadata = {
            "application": APPLICATION,
            "image_root": str(self.root),
            "image_prompt": self.client.validate_text(self.args.image_prompt),
            "normalized": True,
            "index_complete": False,
        }

        metadata = dict(self.client.create_image_store(
            self.store_id, metadata))
        metadata["index_complete"] = False
        self.client.set_index_metadata(self.store_id, metadata)
        inserted = skipped = 0

        print(
            f"Stage 1: checking {len(paths)} images; already stored images will be skipped.", flush=True)

        for number, path in enumerate(paths, 1):
            if self.client.image_exists(self.store_id, path, self.root):
                skipped += 1
                print(
                    f"[{number}/{len(paths)}] SKIP (already stored): {path}", flush=True)
                continue
            print(f"[{number}/{len(paths)}] EMBED: {path}", flush=True)
            vector = self.client.embed(self.args.image_prompt, path)
            self.client.insert_image(self.store_id, path, vector, {
                "application": APPLICATION,
                "image_root": str(self.root),
                "image_path": str(path),
                "embedding_model": self.client.model,
            })
            inserted += 1
        metadata.update(index_complete=True, image_count=len(paths))
        self.client.complete_index(self.store_id, metadata)
        print(
            f"Indexing completed: {inserted} added, {skipped} already stored/skipped.", flush=True)

    def validate_existing_index(self) -> None:
        store = self.client.get_store(self.store_id)
        metadata = store.get("metadata") or {}
        if (store.get("embedding_model") != self.client.model
                or store.get("embedding_dim") != DIMENSIONS
                or metadata.get("application") != APPLICATION
                or metadata.get("image_root") != str(self.root)
                or metadata.get("normalized") is not True
                or metadata.get("index_complete") is not True):
            raise ValueError(
                "Store is not a completed, compatible image index for this directory/model")

    def query(self, text: str) -> None:
        vector = self.client.embed(text)
        response = self.client.search_vector(self.store_id, vector, {
            "application": APPLICATION, "image_root": str(self.root),
        })
        if not response.results:
            print("No matching images returned.")
            return
        print("Top images (cosine similarity, highest first):")
        for rank, result in enumerate(response.results, 1):
            path = result.metadata.get("image_path", result.text)
            print(f"{rank}. {result.score:.6f}  {path}")
        best = response.results[0]
        if not self.args.no_display:
            self.display.display_image(Path(best.metadata.get(
                "image_path", best.text)), self.args.viewer)

    def run(self) -> None:
        print(
            f"QAIServe: {self.client.qaiserve_url}\nVector store: {self.client.base_url}")
        print(
            f"Model: {self.client.model}\nStore ID: {self.store_id}", flush=True)
        print(f"Command: {self.args.command}", flush=True)
        if self.args.command == "embed":
            self.index()
            print(
                "Embedding finished. Run the query command to search the stored images.")
            return
        self.validate_existing_index()
        print("Query mode: describe an image. Images will not be re-indexed.")
        if self.args.query is not None:
            self.query(self.client.validate_text(self.args.query))
            return
        while True:
            try:
                text = input("Query (or /quit): ").strip()
            except EOFError:
                return
            if text == "/quit":
                return
            if not text:
                continue
            try:
                self.query(text)
            except (requests.RequestException, ValueError, RuntimeError) as error:
                print(f"Query failed: {error}", file=sys.stderr)

    @staticmethod
    def build_parser() -> argparse.ArgumentParser:
        parser = argparse.ArgumentParser(
            description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
        )
        parser.add_argument("command", choices=("embed", "query", "close"),
                            help="embed: store image vectors; query: search stored images; "
                                 "close: close all weston-image widgets")
        parser.add_argument("images", type=Path, nargs="?",
                            default=Path(__file__).resolve(
                            ).parents[1] / "images",
                            help="Image directory (default: images/ beside src/)")
        parser.add_argument("--model", default=DEFAULT_MODEL,
                            help="Exact installed joint-embedding model ID")
        parser.add_argument("--qaiserve-url", default="http://localhost:9002")
        parser.add_argument("--vector-store-url",
                            default="http://localhost:9005")
        parser.add_argument("--store-id", default="sample-images",
                            help="Index name (default: sample-images); use a new name to re-index")
        parser.add_argument(
            "--query", help="In query mode, search once instead of prompting repeatedly")
        parser.add_argument("--image-prompt", default=DEFAULT_IMAGE_PROMPT,
                            help="Fixed text required alongside every image by the joint API")
        parser.add_argument("--no-recursive", action="store_true",
                            help="Only index the directory's direct files")
        parser.add_argument("--no-display", action="store_true",
                            help="Print results without opening an image")
        parser.add_argument(
            "--viewer", help='Viewer command, e.g. "display" or "fbi -T 1"; path is appended')
        parser.add_argument("--timeout", type=float,
                            default=IMAGE_TIMEOUT_SECONDS, help="HTTP timeout in seconds")
        return parser

    @classmethod
    def main(cls, argv: Optional[List[str]] = None) -> int:
        parser = cls.build_parser()
        args = parser.parse_args(argv)
        if args.command != "query" and args.query is not None:
            parser.error(
                "--query is only supported with the query command")
        if args.command == "close":
            try:
                ImageDisplay.close_images()
                return 0
            except KeyboardInterrupt:
                print("\nInterrupted.", file=sys.stderr)
                return 130
            except (OSError, RuntimeError) as error:
                print(f"Image close failed: {error}", file=sys.stderr)
                return 1
        if not math.isfinite(args.timeout) or args.timeout <= 0:
            parser.error("--timeout must be finite and positive")
        if not args.model.strip() or (args.store_id is not None and not args.store_id.strip()):
            parser.error("--model and --store-id must not be blank")
        try:
            client = ImageVectorStoreClient(
                args.vector_store_url, args.qaiserve_url, args.model, args.timeout
            )
            cls(client, args).run()
            return 0
        except KeyboardInterrupt:
            print("\nInterrupted.", file=sys.stderr)
            return 130
        except (requests.RequestException, OSError, ValueError, RuntimeError) as error:
            print(f"Image search failed: {error}", file=sys.stderr)
            return 1


if __name__ == "__main__":
    sys.exit(ImageSearchApplication.main())
