#!/bin/sh
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

set -eu

# ============================================================================
# build-llamacpp.sh
#
# Builds llama.cpp with shared libraries for CPU-only inference.
# This is the plain build without Hexagon NPU support.
# ============================================================================

DEPLOY_DIR="${DEPLOY_DIR:-/build/deploy}"
LLAMACPP_VERSION="${LLAMACPP_VERSION:-8ca5a8008b57aa39f2601546c0d07912045080a5}"
LLAMACPP_SRC_DIR="${LLAMACPP_SRC_DIR:-/build/llama.cpp}"
LLAMACPP_INSTALL_DIR="${LLAMACPP_INSTALL_DIR:-/build/llamacpp-install}"
LLAMACPP_BUILD_SERVER="${LLAMACPP_BUILD_SERVER:-OFF}"

echo "=== Building llama.cpp ${LLAMACPP_VERSION} (CPU-only) ==="

# GGML_NATIVE=OFF alone is not enough: ggml/src/CMakeLists.txt picks x86
# instruction-set flags (-msse4.2, -mavx2, ...) based on CMAKE_SYSTEM_PROCESSOR,
# which defaults to the build host's own x86_64 without CMAKE_SYSTEM_NAME set.
# Verified fix: CMAKE_SYSTEM_NAME=Linux + CMAKE_SYSTEM_PROCESSOR=aarch64 makes
# ggml correctly report "GGML_SYSTEM_ARCH: ARM" with no x86 flags added.
BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
if [ "${BUILD_ARCH}" = "arm64" ]; then
    CROSS_CMAKE_ARGS=""
else
    CROSS_CMAKE_ARGS="-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++"
fi

# Clone llama.cpp
# `git clone --branch` only resolves branch/tag refs, not raw commit SHAs —
# LLAMACPP_VERSION is pinned to a commit (see comment above) to avoid
# floating on master and re-hitting upstream API breaks, so clone+fetch by
# ref instead. Works for branch/tag names too.
mkdir -p "${LLAMACPP_SRC_DIR}"
cd "${LLAMACPP_SRC_DIR}"
git init -q
git remote add origin https://github.com/ggml-org/llama.cpp.git
git fetch --depth 1 origin "${LLAMACPP_VERSION}"
git checkout -q FETCH_HEAD
cd -

# Configure with shared libraries
cmake -S "${LLAMACPP_SRC_DIR}" -B "${LLAMACPP_SRC_DIR}/build" \
    ${CROSS_CMAKE_ARGS} \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=ON \
    -DLLAMA_BUILD_SERVER=${LLAMACPP_BUILD_SERVER} \
    -DLLAMA_BUILD_APP=OFF \
    -DLLAMA_BUILD_UI=OFF \
    -DLLAMA_USE_PREBUILT_UI=OFF \
    -DLLAMA_BUILD_TESTS=OFF \
    -DLLAMA_BUILD_EXAMPLES=OFF \
    -DLLAMA_CURL=OFF \
    -DGGML_NATIVE=OFF \
    -DCMAKE_INSTALL_PREFIX="${LLAMACPP_INSTALL_DIR}"

# Build
cmake --build "${LLAMACPP_SRC_DIR}/build" -j$(nproc)

# Install
cmake --install "${LLAMACPP_SRC_DIR}/build"

# Copy artifacts to deploy directory
mkdir -p "${DEPLOY_DIR}/usr/bin" "${DEPLOY_DIR}/usr/lib"
if [ "${LLAMACPP_BUILD_SERVER}" = "ON" ]; then
    cp "${LLAMACPP_INSTALL_DIR}/bin/llama-server" "${DEPLOY_DIR}/usr/bin/"
fi
find "${LLAMACPP_INSTALL_DIR}/lib" -name "*.so*" -exec cp -P {} "${DEPLOY_DIR}/usr/lib/" \;

# Copy headers to system include path (for qai-forge build)
mkdir -p /usr/include/ggml/include
cp -r "${LLAMACPP_SRC_DIR}/ggml/include/"* /usr/include/ggml/include/
cp -r "${LLAMACPP_SRC_DIR}/include/"* /usr/include/ 2>/dev/null || true

# Cleanup
rm -rf "${LLAMACPP_SRC_DIR}"

echo "✓ llama.cpp ${LLAMACPP_VERSION} installed"
