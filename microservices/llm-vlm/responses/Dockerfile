# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

# ─────────────────────────────────────────────────────────────────────────────
# Build arguments for modular backend configuration
# ─────────────────────────────────────────────────────────────────────────────
ARG BUILD_LITERT_LM=true
ARG BUILD_LITERT_LM_CLI_TOOLS=false
ARG LITERT_VERSION=2.1.6
ARG LITERT_LM_VERSION=0.14.0
ARG BAZEL_JOBS=4
ARG BUILD_LLAMACPP=false
ARG QAIRT_SDK_VERSION=2.51.0.260929
ARG BUILD_GENIE=true
ARG BUILD_QNN=true
# ─────────────────────────────────────────────────────────────────────────────
# responses/Dockerfile — builds the Responses API server image.
#
# Build context: llm-vlm/ (needs qai-forge/ + responses/ siblings)
#   docker build -f responses/Dockerfile -t genai-responses-server .
#
# QAIRT SDK fetched from softwarecenter.qualcomm.com; fastrpc built from
# source for /run/device-model DSP RPC path; Drogon built from source with
# DB/cache backends disabled (avoids libpq via apt).
#
# Stages: qairt_fetcher, 0 litert_builder, 0b litert_lm_builder (LiteRT and
# LiteRT-LM are built exactly as in QAIServe/Dockerfile), 1 llamacpp_builder
# (conditional via shell if), 2 builder (compile+strip), 3 stager
# (cherry-pick runtime .so), 4 runtime (distroless/cc-debian13). Privilege
# drop by the C++ binary.
#
# Match QAIServe's trixie builder/stager and Debian 13 runtime so llama.cpp
# uses the same compiler and the deployed libraries share a compatible ABI.
# ─────────────────────────────────────────────────────────────────────────────

# qairt_fetcher: downloads the QAIRT SDK once, reused by later stages.
FROM --platform=$BUILDPLATFORM ubuntu:22.04 AS qairt_fetcher

ARG QAIRT_SDK_VERSION

RUN apt-get update && apt-get install -y --no-install-recommends \
        wget \
        unzip \
        ca-certificates \
    && apt-get clean \
    && rm -rf /var/lib/apt/lists/*

RUN mkdir -p /opt/qairt-sdk && \
    cd /opt/qairt-sdk && \
    i=1; \
    while [ "$i" -le 10 ]; do \
        wget -c -t 1 -T 120 --no-verbose -O "v${QAIRT_SDK_VERSION}.zip" \
            "https://softwarecenter.qualcomm.com/api/download/software/sdks/Qualcomm_AI_Runtime_Community/All/${QAIRT_SDK_VERSION}/v${QAIRT_SDK_VERSION}.zip" && break; \
        echo "Download attempt $i failed, retrying in 15 seconds..."; \
        sleep 15; \
        i=$((i + 1)); \
    done && \
    [ -f "v${QAIRT_SDK_VERSION}.zip" ] || { echo "ERROR: QAIRT SDK download failed after 10 attempts"; exit 1; } && \
    unzip "v${QAIRT_SDK_VERSION}.zip" && \
    rm -f "v${QAIRT_SDK_VERSION}.zip"

# litert_builder: LiteRT with QNN dispatch and compiler plugin, as in QAIServe.
# Skipped (empty tree) unless BUILD_LITERT_LM=true.
FROM --platform=$BUILDPLATFORM ubuntu:22.04 AS litert_builder

ARG BUILD_LITERT_LM
ARG QAIRT_SDK_VERSION
ARG LITERT_VERSION
ARG BAZEL_JOBS
ENV BAZEL_JOBS=${BAZEL_JOBS}

RUN if [ "$BUILD_LITERT_LM" = "true" ]; then \
        apt-get update && apt-get install -y --no-install-recommends \
            build-essential \
            clang \
            clang-15 \
            lld \
            lld-15 \
            llvm \
            g++ \
            crossbuild-essential-arm64 \
            wget \
            git \
            git-lfs \
            unzip \
            zip \
            python3 \
            python3-dev \
            python3-numpy \
            python-is-python3 \
            ca-certificates \
            patch \
            pkg-config \
            file \
            patchelf \
            default-jdk-headless \
        && apt-get clean \
        && rm -rf /var/lib/apt/lists/*; \
    fi

ENV BAZELISK_VERSION=v1.28.1
RUN if [ "$BUILD_LITERT_LM" = "true" ]; then \
        BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)" && \
        wget -t 3 -T 120 --no-verbose \
            -O /usr/local/bin/bazel \
            "https://github.com/bazelbuild/bazelisk/releases/download/${BAZELISK_VERSION}/bazelisk-linux-${BUILD_ARCH}" && \
        chmod +x /usr/local/bin/bazel; \
    fi

ENV LITERT_VERSION=${LITERT_VERSION}
ENV QAIRT_LITERT_VERSION=${QAIRT_SDK_VERSION}
ENV LITERT_SRC_DIR=/mnt/work/src/litert
ENV LITERT_DEPLOY_DIR=/mnt/work/deploy/usr
ENV QAIRT_LITERT_DIR=/tmp/qairt-litert
ENV LITERT_QAIRT_SDK=/tmp/qairt-litert/
ENV HERMETIC_PYTHON_VERSION=3.10
ENV PYTHON_BIN_PATH=/usr/bin/python3
ENV PYTHON_LIB_PATH=/usr/lib/python3/dist-packages
ENV TF_NEED_CUDA=0
ENV TF_NEED_ROCM=0
ENV TF_NEED_TENSORRT=0
ENV TF_NEED_OPENCL_SYCL=0
ENV TF_NEED_OPENCL=0
ENV TF_NEED_MPI=0
ENV TF_NEED_COMPUTECPP=0
ENV TF_NEED_CLANG=1
ENV CLANG_COMPILER_PATH=/usr/bin/clang
ENV TF_SET_ANDROID_WORKSPACE=0
ENV TF_DOWNLOAD_CLANG=0
ENV TF_ENABLE_XLA=0

COPY --from=qairt_fetcher /opt/qairt-sdk ${QAIRT_LITERT_DIR}

# Platform-aware aarch64 toolchain (see build-litert.sh).
RUN { \
      echo '# SPDX-License-Identifier: BSD-3-Clause-Clear'; \
      echo 'package(default_visibility = ["//visibility:public"])'; \
      echo ''; \
      echo 'toolchain('; \
      echo '    name = "cc_toolchain_aarch64",'; \
      echo '    exec_compatible_with = ['; \
      echo '        "@platforms//cpu:x86_64",'; \
      echo '        "@platforms//os:linux",'; \
      echo '    ],'; \
      echo '    target_compatible_with = ['; \
      echo '        "@platforms//cpu:aarch64",'; \
      echo '        "@platforms//os:linux",'; \
      echo '    ],'; \
      echo '    toolchain = "@local_config_embedded_arm//:cc-compiler-aarch64",'; \
      echo '    toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",'; \
      echo ')'; \
    } > /tmp/litert-cross-compile-toolchains-BUILD

COPY qai-forge/scripts/deps/build-litert.sh /tmp/
RUN mkdir -p ${LITERT_DEPLOY_DIR}/lib ${LITERT_DEPLOY_DIR}/bin ${LITERT_DEPLOY_DIR}/include && \
    chmod +x /tmp/build-litert.sh && \
    if [ "$BUILD_LITERT_LM" = "true" ]; then \
        /tmp/build-litert.sh; \
    else \
        echo "=== Skipping LiteRT build (BUILD_LITERT_LM=false) ==="; \
    fi && \
    rm /tmp/build-litert.sh /tmp/litert-cross-compile-toolchains-BUILD

# litert_lm_builder: LiteRT-LM on top of LiteRT. Identical to QAIServe.
FROM litert_builder AS litert_lm_builder

ARG BUILD_LITERT_LM
ARG BUILD_LITERT_LM_CLI_TOOLS
ARG LITERT_LM_VERSION
ARG BAZEL_JOBS
ENV BUILD_LITERT_LM_CLI_TOOLS=${BUILD_LITERT_LM_CLI_TOOLS}
ENV LITERT_LM_VERSION=${LITERT_LM_VERSION}
ENV BAZEL_JOBS=${BAZEL_JOBS}

ENV LITERT_SRC_DIR=/mnt/work/src/litert
ENV LITERT_LM_SRC_DIR=/mnt/work/src/litert-lm
ENV LITERT_LM_DEPLOY_DIR=/mnt/work/deploy/usr

RUN mkdir -p ${LITERT_LM_DEPLOY_DIR}/lib ${LITERT_LM_DEPLOY_DIR}/bin ${LITERT_LM_DEPLOY_DIR}/include ${LITERT_LM_DEPLOY_DIR}/share/licenses

RUN { \
      echo '# SPDX-License-Identifier: BSD-3-Clause-Clear'; \
      echo 'package(default_visibility = ["//visibility:public"])'; \
      echo ''; \
      echo 'toolchain('; \
      echo '    name = "cc_toolchain_aarch64",'; \
      echo '    exec_compatible_with = ['; \
      echo '        "@platforms//cpu:x86_64",'; \
      echo '        "@platforms//os:linux",'; \
      echo '    ],'; \
      echo '    target_compatible_with = ['; \
      echo '        "@platforms//cpu:aarch64",'; \
      echo '        "@platforms//os:linux",'; \
      echo '    ],'; \
      echo '    toolchain = "@local_config_embedded_arm//:cc-compiler-aarch64",'; \
      echo '    toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",'; \
      echo ')'; \
    } > /tmp/litert-cross-compile-toolchains-BUILD

COPY qai-forge/scripts/deps/build-litert-lm-incremental.sh /tmp/
COPY qai-forge/scripts/deps/build-rust-wrappers.sh /tmp/
RUN chmod +x /tmp/build-litert-lm-incremental.sh /tmp/build-rust-wrappers.sh && \
    if [ "$BUILD_LITERT_LM" = "true" ]; then \
        /tmp/build-litert-lm-incremental.sh; \
    else \
        echo "=== Skipping LiteRT-LM build (BUILD_LITERT_LM=false) ==="; \
    fi && \
    rm /tmp/build-litert-lm-incremental.sh /tmp/build-rust-wrappers.sh /tmp/litert-cross-compile-toolchains-BUILD

# Stage 1: llama.cpp Builder (conditional via shell if) — cross-compiles
# with Hexagon NPU backend for AArch64 when BUILD_LLAMACPP=true, no QEMU
# (see QAIServe/Dockerfile's builder stage for the full rationale). When
# false, only creates minimal directory structure (zero build cost).
FROM --platform=$BUILDPLATFORM debian:trixie-slim AS llamacpp_builder

# Re-declare ARG after FROM
ARG BUILD_LLAMACPP=false

# Pre-create the script's own default output dirs (not overridden below —
# see the comment further down) so the builder stage's COPY --from= steps
# always have a source to read, even when BUILD_LLAMACPP=false and the
# script's RUN step below is a no-op.
ENV LLAMACPP_INSTALL_DIR=/build/llamacpp-install
ENV DEPLOY_DIR=/build/deploy
RUN mkdir -p ${DEPLOY_DIR}/usr/bin ${DEPLOY_DIR}/usr/lib/rfsa/adsp ${DEPLOY_DIR}/usr/share/licenses ${LLAMACPP_INSTALL_DIR}/include

# dpkg --add-architecture arm64 + :arm64 -dev packages: cross-compiles to
# aarch64 rather than QEMU; libatomic1:arm64/zlib1g:arm64 are runtime deps
# of hexagon-clang (fails to start without them). Debian's existing sources
# support both architectures, matching QAIServe's builder setup.
RUN if [ "$BUILD_LLAMACPP" = "true" ]; then \
        echo "=== Building llama.cpp (BUILD_LLAMACPP=true) ===" && \
        dpkg --add-architecture arm64 && \
        apt-get update && \
        apt-get install -y --no-install-recommends \
            build-essential \
            cmake \
            ninja-build \
            pkg-config \
            git \
            wget \
            unzip \
            ca-certificates \
            crossbuild-essential-arm64 \
            autoconf \
            automake \
            libtool \
            m4 \
            libbsd-dev:arm64 \
            libmd-dev:arm64 \
            libyaml-dev:arm64 \
            libatomic1:arm64 \
            zlib1g:arm64 \
            binutils \
            python3 \
            python-is-python3 \
        && apt-get clean \
        && rm -rf /var/lib/apt/lists/*; \
    else \
        echo "=== Skipping llama.cpp build (BUILD_LLAMACPP=false) ==="; \
    fi

# Build llama.cpp using modular script (only if BUILD_LLAMACPP=true).
# LLAMACPP_VERSION intentionally left unset here — the script pins its own
# known-good commit (see build-llamacpp-hexagon.sh's header comment); do not
# override it to "master", which can drift to a commit incompatible with
# qai-forge's llama.cpp worker (src/worker/llamacpp/main.cpp).
ENV HEXAGON_SDK_VERSION=6.6.0.0
ENV HEXAGON_TOOLS_VERSION=19.0.02
ENV HEXAGON_ARCH=v73
COPY qai-forge/scripts/deps/build-llamacpp-hexagon.sh /tmp/
RUN if [ "$BUILD_LLAMACPP" = "true" ]; then \
        chmod +x /tmp/build-llamacpp-hexagon.sh && \
        /tmp/build-llamacpp-hexagon.sh && \
        rm /tmp/build-llamacpp-hexagon.sh; \
    fi

# Stage 2: Builder — cross-compiles fastrpc/Drogon/qai-forge/responses-server
# to aarch64 natively on $BUILDPLATFORM instead of QEMU (same rationale as
# QAIServe/Dockerfile's builder stage).
FROM --platform=$BUILDPLATFORM debian:trixie-slim AS builder

ARG QAIRT_SDK_VERSION

# Use trixie's apt CMake, matching QAIServe's builder.
# dpkg --add-architecture arm64 + :arm64 -dev packages give aarch64
# headers/libs for the cross compiler. Debian's existing sources support
# both architectures, including native arm64 builds.
RUN dpkg --add-architecture arm64 && \
    apt-get update && \
    apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        ninja-build \
        pkg-config \
        git \
        wget \
        unzip \
        ca-certificates \
        crossbuild-essential-arm64 \
        libssl-dev:arm64 \
        libjsoncpp-dev:arm64 \
        zlib1g-dev:arm64 \
        autoconf \
        automake \
        libtool \
        m4 \
        libbsd-dev:arm64 \
        libmd-dev:arm64 \
        libyaml-dev:arm64 \
        binutils \
        binutils-aarch64-linux-gnu \
        python3 \
        python-is-python3 \
    && apt-get clean \
    && rm -rf /var/lib/apt/lists/*

ENV DEPLOY_DIR=/build/deploy

# Build fastrpc from source using modular script
COPY qai-forge/scripts/deps/build-fastrpc.sh /tmp/
RUN chmod +x /tmp/build-fastrpc.sh && /tmp/build-fastrpc.sh && rm /tmp/build-fastrpc.sh

# Build Drogon from source using modular script
ENV DROGON_VERSION=v1.9.6
COPY responses/scripts/build-drogon.sh /tmp/
RUN chmod +x /tmp/build-drogon.sh && /tmp/build-drogon.sh && rm /tmp/build-drogon.sh

# Fetch and install QAIRT SDK using modular script
ENV QAIRT_VERSION=${QAIRT_SDK_VERSION}
ENV QAIRT_DOWNLOAD_DIR=/tmp/qairt-download
COPY --from=qairt_fetcher /opt/qairt-sdk ${QAIRT_DOWNLOAD_DIR}
COPY qai-forge/scripts/deps/fetch-qairt-sdk.sh /tmp/
RUN chmod +x /tmp/fetch-qairt-sdk.sh && /tmp/fetch-qairt-sdk.sh && rm /tmp/fetch-qairt-sdk.sh

# Remove unnecessary libraries from deploy directory
RUN rm -f \
    "${DEPLOY_DIR}/usr/lib/libQnnGpu.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnGpuNetRunExtensions.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnGpuProfilingReader.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV68CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV69CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV69Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV73CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV75CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV79CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV79Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV81CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnHtpV81Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnLpai.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnLpaiNetRunExtensions.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnLpaiProfilingReader.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnLpaiStub.so" \
    "${DEPLOY_DIR}/usr/lib/libQnnTFLiteDelegate.so" \
    "${DEPLOY_DIR}/usr/lib/libSNPE.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeDspV66Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHta.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpPrepare.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV68CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV68Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV73CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV73Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV75CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV75Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV79CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV79Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV81CalculatorStub.so" \
    "${DEPLOY_DIR}/usr/lib/libSnpeHtpV81Stub.so" \
    "${DEPLOY_DIR}/usr/lib/libcalculator.so" \
    "${DEPLOY_DIR}/usr/lib/libhta_hexagon_runtime_snpe.so"

# Copy LiteRT-LM artifacts
ENV LITERT_LM_DEPLOY_DIR=/mnt/work/deploy/usr
COPY --from=litert_lm_builder ${LITERT_LM_DEPLOY_DIR}/lib /usr/lib
COPY --from=litert_lm_builder ${LITERT_LM_DEPLOY_DIR}/lib ${DEPLOY_DIR}/usr/lib
COPY --from=litert_lm_builder ${LITERT_LM_DEPLOY_DIR}/include /usr/include
# LiteRT and LiteRT-LM license texts (litert_lm_builder is built FROM litert_builder, so both are in this tree)
COPY --from=litert_lm_builder ${LITERT_LM_DEPLOY_DIR}/share/licenses ${DEPLOY_DIR}/usr/share/licenses

# Copy llama.cpp artifacts. Sources are the llamacpp_builder stage's own
# default output paths (LLAMACPP_INSTALL_DIR=/build/llamacpp-install for
# headers, DEPLOY_DIR=/build/deploy for runtime bin/lib — see that stage's
# ENV declarations) rather than the LLAMACPP_DEPLOY_DIR scaffold dir, which
# the build script never writes to.
#
# Headers are copied to a dedicated LLAMACPP_HEADERS_DIR, NOT /usr/include:
# 1. ggml's CMakeLists.txt installs ggml*.h/gguf.h a second time, flatly,
#    via its PUBLIC_HEADER target property, alongside the build script's
#    own nested ggml/include/ copy that qai-forge's CMakeLists.txt expects.
#    Both would land in /usr/include at once, and qai-forge adds both
#    LLAMACPP_INCLUDE_PATH and LLAMACPP_INCLUDE_PATH/ggml/include to its
#    include path — so "llama.h" -> "ggml.h" resolves to one physical file
#    while a direct #include "ggml.h" resolves to the other, defeating
#    #pragma once and causing "multiple definition" errors.
# 2. The build script stages its own vendored nlohmann/json.hpp here
#    specifically so code built against libllama-common.so agrees with it
#    on nlohmann's ABI-tagged namespace. /usr/include is one of GCC's
#    builtin system include dirs, and GCC silently demotes explicit -I
#    flags that match a builtin system dir to last in search order
#    regardless of command-line position — so qai-forge's own (differently
#    versioned) nlohmann/json, pulled in via its nlohmann_json::nlohmann_json
#    link target, would win over the vendored copy meant to take priority,
#    producing undefined-reference link errors from an ABI-namespace
#    mismatch (e.g. common_chat_msgs_parse_oaicompat). A dedicated
#    non-system directory keeps GCC's normal, as-specified -I ordering.
ENV LLAMACPP_INSTALL_DIR=/build/llamacpp-install
ENV LLAMACPP_BUILDER_DEPLOY_DIR=/build/deploy
ENV LLAMACPP_HEADERS_DIR=/opt/llamacpp/include
COPY --from=llamacpp_builder ${LLAMACPP_BUILDER_DEPLOY_DIR}/usr/bin ${DEPLOY_DIR}/usr/bin
COPY --from=llamacpp_builder ${LLAMACPP_BUILDER_DEPLOY_DIR}/usr/lib /usr/lib
COPY --from=llamacpp_builder ${LLAMACPP_BUILDER_DEPLOY_DIR}/usr/lib ${DEPLOY_DIR}/usr/lib
COPY --from=llamacpp_builder ${LLAMACPP_BUILDER_DEPLOY_DIR}/usr/lib/rfsa/adsp ${DEPLOY_DIR}/usr/lib/rfsa/adsp
COPY --from=llamacpp_builder ${LLAMACPP_BUILDER_DEPLOY_DIR}/usr/share/licenses ${DEPLOY_DIR}/usr/share/licenses
COPY --from=llamacpp_builder ${LLAMACPP_INSTALL_DIR}/include ${LLAMACPP_HEADERS_DIR}

# ── Pre-fetch nlohmann/json / stb / minja (NOT via CMake FetchContent) ───────
# qai-forge/CMakeLists.txt requires NLOHMANN_JSON_SOURCE_DIR and
# STB_SOURCE_DIR unconditionally, and MINJA_SOURCE_DIR whenever
# QAI_FORGE_BUILD_LITERT_LM=ON — all must be staged on disk *before* the
# `cmake -S` configure step below so that configuration never performs
# git/network activity. Pins match the commits previously hardcoded in
# qai-forge/CMakeLists.txt's FetchContent calls.
ENV NLOHMANN_JSON_SRC_DIR=/opt/third_party/nlohmann_json
ENV NLOHMANN_JSON_GIT_REF=9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03
RUN git clone https://github.com/nlohmann/json.git ${NLOHMANN_JSON_SRC_DIR} && \
    cd ${NLOHMANN_JSON_SRC_DIR} && git checkout ${NLOHMANN_JSON_GIT_REF}

ENV STB_SRC_DIR=/opt/third_party/stb
ENV STB_GIT_REF=2c980bb59875b0d32144a71867fbdebb2f77cd20
RUN git clone https://github.com/nothings/stb.git ${STB_SRC_DIR} && \
    cd ${STB_SRC_DIR} && git checkout ${STB_GIT_REF}

ENV MINJA_SRC_DIR=/opt/third_party/minja
ENV MINJA_GIT_REF=021c2293c187789ef13d56c6cfd89c9b134fd80f
ARG BUILD_LITERT_LM
RUN if [ "$BUILD_LITERT_LM" = "true" ]; then \
        git clone https://github.com/google/minja.git ${MINJA_SRC_DIR} && \
        cd ${MINJA_SRC_DIR} && git checkout ${MINJA_GIT_REF}; \
    fi

# Build qai-forge
WORKDIR /build
COPY qai-forge /build/qai-forge

ARG BUILD_LLAMACPP
ARG BUILD_GENIE
ARG BUILD_QNN

# Pins to the aarch64 cross compiler; falls back to the system compiler on
# a native arm64 build host (same BUILD_ARCH gate as QAIServe/Dockerfile).
RUN BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)" && \
    if [ "${BUILD_ARCH}" = "arm64" ]; then \
        CROSS_CMAKE_ARGS=""; \
    else \
        CROSS_CMAKE_ARGS="-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++"; \
    fi && \
    cmake -S /build/qai-forge -B /build/qai-forge/build \
        ${CROSS_CMAKE_ARGS} \
        -DCMAKE_BUILD_TYPE=Release \
        -DGENIE_INCLUDE_PATH=/usr/include \
        -DGENIE_LIB_PATH=/usr/lib \
        -DNLOHMANN_JSON_SOURCE_DIR=${NLOHMANN_JSON_SRC_DIR} \
        -DSTB_SOURCE_DIR=${STB_SRC_DIR} \
        -DMINJA_SOURCE_DIR=${MINJA_SRC_DIR} \
        -DQAI_FORGE_BUILD_GENIE=${BUILD_GENIE} \
        -DQNN_INCLUDE_PATH=/usr/include \
        -DQAI_FORGE_BUILD_QNN=${BUILD_QNN} \
        -DQAI_FORGE_BUILD_LITERT_LM=${BUILD_LITERT_LM} \
        -DLITERT_LM_INCLUDE_PATH=/usr/include \
        -DQAI_FORGE_BUILD_LLAMACPP=${BUILD_LLAMACPP} \
        -DLLAMACPP_INCLUDE_PATH=${LLAMACPP_HEADERS_DIR} \
        -DLLAMACPP_LIB_PATH=${DEPLOY_DIR}/usr/lib \
        -DCMAKE_INSTALL_PREFIX=${DEPLOY_DIR}/usr \
        -DCMAKE_PREFIX_PATH=${DEPLOY_DIR}/usr && \
    cmake --build /build/qai-forge/build -j$(nproc) && \
    cmake --install /build/qai-forge/build --prefix ${DEPLOY_DIR}/usr

# Build responses server
COPY responses /build/responses

# Same cross-compiler pinning as the qai-forge cmake call above.
RUN BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)" && \
    if [ "${BUILD_ARCH}" = "arm64" ]; then \
        CROSS_CMAKE_ARGS=""; \
    else \
        CROSS_CMAKE_ARGS="-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++"; \
    fi && \
    cmake -S /build/responses -B /build/responses/build \
        ${CROSS_CMAKE_ARGS} \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=${DEPLOY_DIR}/usr \
        -DCMAKE_PREFIX_PATH=${DEPLOY_DIR}/usr && \
    cmake --build /build/responses/build -j$(nproc) && \
    cmake --install /build/responses/build

# readelf -d (static ELF inspection), not ldd — ldd executes the target
# file, which fails for a cross-compiled aarch64 .so on this x86_64 host.
RUN echo "Verifying LiteRT-LM library dependencies:" \
    && if [ -f "${DEPLOY_DIR}/usr/lib/liblitert_lm_c_api.so" ]; then \
           readelf -d ${DEPLOY_DIR}/usr/lib/liblitert_lm_c_api.so || { \
               echo "ERROR: liblitert_lm_c_api.so has unresolved dependencies"; \
               exit 1; \
           }; \
       fi \
    && echo "✓ LiteRT-LM dependencies verified"

# Fail the build if the Rust bridge symbols are missing from the C API library.
RUN if [ -f "${DEPLOY_DIR}/usr/lib/liblitert_lm_c_api.so" ]; then \
        missing="$(aarch64-linux-gnu-nm -D --undefined-only ${DEPLOY_DIR}/usr/lib/liblitert_lm_c_api.so \
            | grep -E 'litert\$lm\$cxxbridge1\$|cxxbridge1\$(box|rust_vec)\$litert' || true)"; \
        if [ -n "${missing}" ]; then \
            echo "ERROR: liblitert_lm_c_api.so has undefined LiteRT-LM Rust bridge symbols:"; \
            echo "${missing}" | head -5; \
            exit 1; \
        fi; \
    fi

# Uses aarch64 cross-strip when cross-compiling (native `strip` can't
# operate on cross-compiled ELF files).
RUN BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)" && \
    if [ "${BUILD_ARCH}" = "arm64" ]; then \
        STRIP_BIN=strip; \
    else \
        STRIP_BIN=aarch64-linux-gnu-strip; \
    fi && \
    find ${DEPLOY_DIR}/usr/bin -type f \
        -exec "${STRIP_BIN}" --strip-unneeded {} \; 2>/dev/null || true && \
    find ${DEPLOY_DIR}/usr/lib -maxdepth 1 -type f -name "*.so*" \
        -exec "${STRIP_BIN}" --strip-unneeded {} \; 2>/dev/null || true

# License texts of the components built from source (the others — Drogon, fastrpc, llama.cpp — are
# saved by their own build steps). Shipped in the image under /usr/share/licenses.
RUN mkdir -p ${DEPLOY_DIR}/usr/share/licenses && \
    for p in nlohmann_json stb minja; do \
        if [ -d /opt/third_party/$p ]; then \
            mkdir -p ${DEPLOY_DIR}/usr/share/licenses/$p && \
            cp /opt/third_party/$p/LICENSE* ${DEPLOY_DIR}/usr/share/licenses/$p/; \
        fi; \
    done

# The runtime base image, named so the stager can read its package list (copyleft notice below)
# and the runtime stage can build on it.
FROM --platform=linux/arm64 gcr.io/distroless/cc-debian13 AS runtime_base

# Stage 3: Stager — installs runtime apt packages solely to obtain .so
# files, cherry-picked into /export. $BUILDPLATFORM: no target-arch code
# ever executes.
FROM --platform=$BUILDPLATFORM debian:trixie-slim AS stager

ENV DEPLOY_DIR=/build/deploy

# Same multiarch setup as QAIServe's stager.
RUN dpkg --add-architecture arm64

# Install runtime deps
RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        libyaml-0-2:arm64 \
        libbsd0:arm64 \
        libmd0:arm64 \
        libjsoncpp26:arm64 \
        libssl3:arm64 \
        zlib1g:arm64 \
        libatomic1:arm64 \
        libgomp1:arm64 \
    && apt-get clean \
    && rm -rf /var/lib/apt/lists/*

# Assemble /export tree
RUN mkdir -p /export/usr/bin \
             /export/usr/lib/rfsa/adsp \
             /export/etc/fastrpc

COPY --from=builder ${DEPLOY_DIR}/usr/bin /export/usr/bin
COPY --from=builder ${DEPLOY_DIR}/usr/lib /export/usr/lib
COPY --from=builder ${DEPLOY_DIR}/usr/share/licenses /export/usr/share/licenses

# Cherry-pick system libraries using modular script
ENV EXPORT_DIR=/export
COPY responses/scripts/cherry-pick-system-libs.sh /tmp/
RUN chmod +x /tmp/cherry-pick-system-libs.sh && /tmp/cherry-pick-system-libs.sh && rm /tmp/cherry-pick-system-libs.sh

# ── Copyleft notice ───────────────────────────────────────────────────────────
# Lists the packages (the ones copied in above and the runtime base image's own) whose Debian
# copyright file names a GPL/LGPL license, with exact versions and the Debian source of each.
# The runtime base is read here for its package list only; nothing from it is shipped twice.
COPY --from=runtime_base /var/lib/dpkg/status.d /tmp/base-status.d
COPY --from=runtime_base /usr/share/doc /tmp/base-doc
RUN mkdir -p /export/usr/share/licenses && \
    { \
      for d in /export/usr/share/licenses/*/; do \
        p=$(basename "$d"); \
        grep -q GPL "$d/copyright" 2>/dev/null || continue; \
        info=$(dpkg-query -W -f='${Version} ${source:Package}' "$p:arm64" 2>/dev/null) || continue; \
        echo "$p ${info%% *} ${info##* }"; \
      done; \
      for f in /tmp/base-status.d/*; do \
        case "$f" in *.md5sums) continue ;; esac; \
        p=$(basename "$f"); \
        grep -q GPL "/tmp/base-doc/$p/copyright" 2>/dev/null || continue; \
        v=$(sed -n 's/^Version: //p' "$f" | head -n1); \
        s=$(sed -n 's/^Source: *\([^ ]*\).*/\1/p' "$f" | head -n1); \
        echo "$p $v ${s:-$p}"; \
      done; \
    } | sort -u > /tmp/copyleft.list && \
    { \
      echo "Copyleft (GPL/LGPL) packages in this image"; \
      echo; \
      echo "These are unmodified Debian packages, used as shared libraries. The list is every package whose"; \
      echo "Debian copyright file names a GPL or LGPL license (for some, only on part of the package or on"; \
      echo "build files). The source of each exact version is published by Debian at the link shown, and"; \
      echo "also through apt-get source. License texts: /usr/share/doc/<package>/copyright"; \
      echo "(or /usr/share/licenses/<package>/copyright for packages added by this image)."; \
      echo; \
      printf '%-28s %-32s %s\n' PACKAGE VERSION SOURCE; \
      while read -r p v s; do \
        sv=${v#*:}; sv=${sv%+b[0-9]*}; \
        printf '%-28s %-32s https://sources.debian.org/src/%s/%s/\n' "$p" "$v" "$s" "$sv"; \
      done < /tmp/copyleft.list; \
    } > /export/usr/share/licenses/COPYLEFT-NOTICE.txt && \
    rm -rf /tmp/copyleft.list /tmp/base-status.d /tmp/base-doc

# Create fastrpc config
RUN { \
      echo '# SPDX-License-Identifier: BSD-3-Clause-Clear'; \
      echo '# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.'; \
      echo 'machines:'; \
      echo '  Qualcomm Technologies, Inc. Monaco Monza addons:'; \
      echo '    DSP_LIBRARY_PATH: qcs8300/Qualcomm/QCS8300-RIDE/dsp'; \
      echo '  Qualcomm Technologies, Inc. Addons IQ 9075 EVK:'; \
      echo '    DSP_LIBRARY_PATH: sa8775p/Qualcomm/SA8775P-RIDE/dsp'; \
      echo '  Qualcomm Technologies, Inc. IQ8 8275 Pro SKU EVK:'; \
      echo '    DSP_LIBRARY_PATH: qcs8300/Qualcomm/QCS8300-RIDE/dsp'; \
    } > /export/etc/fastrpc/hexagon-dsp-binaries.yaml

# ─────────────────────────────────────────────────────────────────────────────
# Stage 4: Runtime (distroless)
# ─────────────────────────────────────────────────────────────────────────────
FROM runtime_base AS responses-runtime

COPY --from=stager /export /

# Set environment defaults
ENV RESPONSES_PORT=9002
ENV GENAI_MODELS_DIR=/mnt/work/models
ENV GENAI_WORKER_BINARY=/usr/bin/genai-inference-worker
ENV GENAI_VLM_WORKER_BINARY=/usr/bin/genai-vlm-inference-worker
ENV LLAMACPP_WORKER_BINARY=/usr/bin/llamacpp-inference-worker
ENV LITERT_LM_WORKER_BINARY=/usr/bin/litert-lm-inference-worker
ENV LITERT_LM_BACKEND=npu
ENV LITERT_DISPATCH_DIR=/usr/lib
ENV LITERT_COMPILER_PLUGIN_DIR=/usr/lib
# Directory PluginLoader scans at startup for qaiforge_plugin_*.so files
# (RuntimePluginRegistry). Matches QAI_FORGE_PLUGIN_INSTALL_SUBDIR's install
# location relative to CMAKE_INSTALL_PREFIX in qai-forge/CMakeLists.txt —
# already the compiled-in default, set explicitly here for clarity/override.
ENV QAI_FORGE_PLUGIN_DIR=/usr/lib/qai-forge/plugins
ENV LOG_LEVEL=ERROR
ENV GENAI_WORKER_ACTIVE_TIMEOUT=600

EXPOSE 9002

WORKDIR /mnt/work/models

ENTRYPOINT ["/usr/bin/responses-server"]

ENV ADSP_LIBRARY_PATH=/usr/lib/rfsa/adsp
ENV CDSP_LIBRARY_PATH=/usr/lib/rfsa/adsp
