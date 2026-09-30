ARG T2E_QNP_VER=2.47.0.260601
ARG FASTRPC_VERSION=v1.0.7

###############################################
# Dedicated QNN SDK Downloader Stage
# Downloads and extracts the Qualcomm Neural Network (QNN) SDK.
# This stage is highly optimized for caching to prevent redundant downloads.
###############################################
FROM --platform=linux/arm64 python:3.10-slim AS qnn_sdk_downloader

ARG T2E_QNP_VER
ENV T2E_QNP_VER=${T2E_QNP_VER}

# Install system dependencies required for QNN SDK download and unzip
RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends                                                     \
        wget unzip ca-certificates                                                              && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/* /var/tmp/*

# Environment variables for build and deploy directories
ENV T2E_BUILD_DIR="/mnt/work/build"
ENV T2E_DEPLOY_DIR="/mnt/work/deploy"

ENV T2E_ADSP_DIR=${T2E_DEPLOY_DIR}/usr/lib/rfsa/adsp

# qnp-sdk: fetch and copy the needed headers and libraries
ENV T2E_DOWNLOAD_DIR="/mnt/work/downloads"
ENV T2E_QNN_LIB_PATH=${T2E_DOWNLOAD_DIR}/qairt/${T2E_QNP_VER}/lib
ENV T2E_QNN_BIN_PATH=${T2E_DOWNLOAD_DIR}/qairt/${T2E_QNP_VER}/bin
ENV T2E_QNP_SDK=v${T2E_QNP_VER}.zip

RUN wget -t 20 -T 120 -P ${T2E_DOWNLOAD_DIR}                                                       \
        https://softwarecenter.qualcomm.com/api/download/software/sdks/Qualcomm_AI_Runtime_Community/All/${T2E_QNP_VER}/${T2E_QNP_SDK} && \
    cd ${T2E_DOWNLOAD_DIR}                                                                      && \
    unzip ${T2E_QNP_SDK}                                                                        && \
    rm -f ${T2E_QNP_SDK}                                                                        && \
    cp -r ${T2E_QNN_LIB_PATH}/aarch64-oe-linux-gcc11.2/libGenie.so /usr/lib/                    && \
    cp -r ${T2E_DOWNLOAD_DIR}/qairt/${T2E_QNP_VER}/include/Genie/* /usr/include/                && \
    mkdir -p ${T2E_DEPLOY_DIR}/usr/include                                                      && \
    cp -r ${T2E_DOWNLOAD_DIR}/qairt/${T2E_QNP_VER}/include/SNPE/* /usr/include/                 && \
    cp -r ${T2E_DOWNLOAD_DIR}/qairt/${T2E_QNP_VER}/include/SNPE/* ${T2E_DEPLOY_DIR}/usr/include/ && \
    mkdir -p ${T2E_ADSP_DIR}                                                                    && \
    mkdir -p ${T2E_DEPLOY_DIR}/usr/bin                                                          && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v66/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v68/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v69/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v73/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v75/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/hexagon-v79/unsigned/* ${T2E_ADSP_DIR}/                              && \
    cp ${T2E_QNN_LIB_PATH}/aarch64-oe-linux-gcc11.2/libGenie.so ${T2E_DEPLOY_DIR}/usr/lib/      && \
    cp ${T2E_QNN_LIB_PATH}/aarch64-oe-linux-gcc11.2/* ${T2E_DEPLOY_DIR}/usr/lib/                && \
    cp ${T2E_QNN_BIN_PATH}/aarch64-oe-linux-gcc11.2/* ${T2E_DEPLOY_DIR}/usr/bin/

#######################
# Stage 1: Build Stage
#######################

FROM --platform=linux/arm64 debian:trixie-slim AS builder
WORKDIR /usr/src/app

# Install system dependencies, python3, and python3-venv for builder stage
RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends                                                     \
        build-essential g++ python3 python3-venv python3-pip python3-dev                        && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/* /var/tmp/*

# Create python virtual environment
RUN python3 -m venv /venv
ENV PATH="/venv/bin:$PATH"

# Upgrade pip
RUN pip install --upgrade pip

# Install tokenizers ahead of the package install so pip can resolve it from cache
RUN python3 -m pip install "tokenizers==0.21.1"

# Copy source code
COPY web-api web-api
COPY pyproject.toml pyproject.toml
COPY setup.cfg setup.cfg

# Install web-api server as python package
RUN pip install --no-cache-dir .

###############################################
# Stage 2: LiteRT Builder
# Builds LiteRT from the official LiteRT source tree with Bazel and Qualcomm
# NPU/FastRPC support enabled.  Build artifacts are staged under
# /mnt/work/deploy/usr for clean extraction by the service stage.
#
# Runs natively on arm64 — no cross-compilation toolchain required.
# The QAIRT SDK version is pinned to T2E_QNP_VER (default 2.44.0.260225)
# and kept in sync with the qnn_sdk_downloader stage via the sed patch on
# third_party/qairt/workspace.bzl.
###############################################

FROM --platform=linux/arm64 ubuntu:22.04 AS litert_builder

ARG T2E_QNP_VER
ENV T2E_QNP_VER=${T2E_QNP_VER}

RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends                                                     \
        build-essential                                                                            \
        clang                                                                                      \
        lld                                                                                        \
        llvm                                                                                       \
        libc++-dev                                                                                 \
        libc++abi-dev                                                                              \
        libunwind-14-dev                                                                           \
        g++                                                                                        \
        wget                                                                                       \
        git                                                                                        \
        unzip                                                                                      \
        zip                                                                                        \
        python3                                                                                    \
        python3-dev                                                                                \
        python3-numpy                                                                              \
        python-is-python3                                                                          \
        ca-certificates                                                                            \
        patch                                                                                      \
        pkg-config                                                                                 \
        file                                                                                       \
        default-jdk-headless                                                                    && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/*

# Copy pre-downloaded QAIRT SDK from qnn_sdk_downloader stage to bypass network fetching
COPY --from=qnn_sdk_downloader /mnt/work/downloads/qairt /mnt/work/downloads/qairt

# Configure the local QAIRT SDK path for Bazel (trailing slash is mandatory!)
ENV LITERT_QAIRT_SDK=/mnt/work/downloads/

# ✅ Use ARM64 Bazelisk
ENV BAZELISK_VERSION=v1.28.1
RUN wget -t 3 -T 120 --no-verbose -O /usr/local/bin/bazel                                          \
        "https://github.com/bazelbuild/bazelisk/releases/download/${BAZELISK_VERSION}/bazelisk-linux-arm64" && \
    chmod +x /usr/local/bin/bazel

ENV LITERT_SRC_DIR=/mnt/work/src/litert
ENV LITERT_DEPLOY_DIR=/mnt/work/deploy/usr
# Ubuntu 22.04 ships Python 3.10 via apt — no source compilation needed.
ENV HERMETIC_PYTHON_VERSION=3.10
ENV PYTHON_BIN_PATH=/usr/bin/python3
ENV PYTHON_LIB_PATH=/usr/lib/python3/dist-packages
# Select "no" for every optional TF/LiteRT configure feature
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

# Get LiteRT.
# To prevent network disruptions (e.g. RPC failed, early EOF) during recursive
# cloning, we set robust, retry-safe Git configurations and use an explicit
# shell loop with retry logic to ensure high resilience and reproducibility.
# After successful acquisition, unavoidable source modifications are applied
# deterministically via checked-in patches (failing loudly if they do not apply).
RUN git config --global http.postBuffer 1048576000                                              && \
    git config --global http.lowSpeedLimit 0                                                    && \
    git config --global http.lowSpeedTime 999999                                                && \
    git config --global core.compression 0                                                      && \
    for i in {1..5}; do                                                                            \
        git clone --branch v2.1.5 --depth 1 https://github.com/google-ai-edge/LiteRT.git           \
                "${LITERT_SRC_DIR}" && break || {                                                  \
            echo "Clone failed, retrying in 15 seconds...";                                        \
            rm -rf "${LITERT_SRC_DIR}";                                                            \
            sleep 15;                                                                              \
        };                                                                                         \
    done                                                                                        && \
    cd "${LITERT_SRC_DIR}"                                                                      && \
    for i in {1..5}; do                                                                            \
        git submodule update --init --recursive --depth 1 && break || {                            \
            echo "Submodule update failed, retrying in 15 seconds...";                             \
            sleep 15;                                                                              \
        };                                                                                         \
    done                                                                                        && \
    if [ -f configure ]; then yes n | ./configure;                                                 \
    elif [ -f configure.py ]; then yes n | python3 configure.py;                                   \
    else echo "No configure script found; using env-based configuration";                          \
    fi

# Make LiteRT follow the QAIRT/QNN SDK version selected by this Dockerfile.
# LiteRT documentation(litert/vendors/qualcomm/doc/BUILD_INSTRUCTIONS.md)
# requires updating third_party/qairt/workspace.bzl when
# using a different QAIRT SDK version. Patch strip_prefix and url from T2E_QNP_VER
# so that LiteRT's Bazel workspace fetches exactly the same QAIRT SDK version
# that was downloaded in the qnn_sdk_downloader stage.
RUN sed -i -E                                                                                      \
        -e "s|strip_prefix = \"qairt/[^\"]+\"|strip_prefix = \"qairt/${T2E_QNP_VER}\"|g"           \
        -e "s|url = \"https://softwarecenter.qualcomm.com/api/download/software/sdks/Qualcomm_AI_Runtime_Community/All/[^\"]+/v[^\"]+\\.zip\"|url = \"https://softwarecenter.qualcomm.com/api/download/software/sdks/Qualcomm_AI_Runtime_Community/All/${T2E_QNP_VER}/v${T2E_QNP_VER}.zip\"|g" \
        "${LITERT_SRC_DIR}/third_party/qairt/workspace.bzl"                                     && \
    grep -nE "strip_prefix|url" "${LITERT_SRC_DIR}/third_party/qairt/workspace.bzl"

WORKDIR ${LITERT_SRC_DIR}

# Prepare Bazel cache outside /dev/shm. Docker's shared-memory mount is often
# too small for a LiteRT/TensorFlow/XLA build and can fail with ENOSPC.
RUN mkdir -p /bazel-cache

# ✅ Native arm64 build — no cross-compilation config needed.
RUN bazel build -c opt                                                                             \
    --repo_env=LITERT_QAIRT_SDK=/mnt/work/downloads/                                               \
    --copt=-DLITERT_HAS_FASTRPC_SUPPORT_DEFAULT=1                                                  \
    --cxxopt=-DLITERT_HAS_FASTRPC_SUPPORT_DEFAULT=1                                                \
    --copt=-DLITERT_ENABLE_NPU                                                                     \
    --cxxopt=-std=c++17                                                                            \
    --linkopt=-Wl,--whole-archive                                                                  \
    --linkopt=-Wl,--no-whole-archive                                                               \
    //litert/c:litert_runtime_c_api_so                                                             \
    //litert/c:litert_tensor_buffer                                                                \
    //litert/runtime:tensor_buffer                                                                 \
    //litert/vendors/qualcomm/dispatch:dispatch_api_so                                             \
    //litert/vendors/qualcomm/compiler:qnn_compiler_plugin_so

# Stage LiteRT shared libraries, plugins, binaries, and public headers.
# Bazel often exposes outputs below bazel-bin as symlinks; "find -type f"
# misses those symlinked libraries. Use cquery to enumerate configured target
# outputs, copy regular files and symlinks with dereferencing, then fall back to
# scanning bazel-bin/bazel-out for shared/static libraries.
RUN mkdir -p "${LITERT_DEPLOY_DIR}/lib" "${LITERT_DEPLOY_DIR}/include"                          && \
    bazel cquery                                                                                   \
        -c opt                                                                                     \
        --repo_env=HERMETIC_PYTHON_VERSION=${HERMETIC_PYTHON_VERSION}                              \
        --repo_env=LITERT_QAIRT_SDK=/mnt/work/downloads/                                           \
        --output=files                                                                             \
        'set(//litert/c:litert_runtime_c_api_so //litert/c:litert_tensor_buffer //litert/runtime:tensor_buffer //litert/vendors/qualcomm/dispatch:dispatch_api_so //litert/vendors/qualcomm/compiler:qnn_compiler_plugin_so)' \
        > /tmp/litert_bazel_outputs.txt                                                         && \
    echo "Configured LiteRT Bazel outputs:"                                                     && \
    cat /tmp/litert_bazel_outputs.txt                                                           && \
    while IFS= read -r output; do                                                                  \
        if [ -e "$output" ] || [ -L "$output" ]; then                                              \
            case "$output" in                                                                      \
                *.so|*.so.*|*.a) cp -avL "$output" "${LITERT_DEPLOY_DIR}/lib/" ;;                  \
            esac;                                                                                  \
        fi;                                                                                        \
    done < /tmp/litert_bazel_outputs.txt                                                        && \
    cp -a litert "${LITERT_DEPLOY_DIR}/include/"                                                && \
    cp -a tflite "${LITERT_DEPLOY_DIR}/include/"                                                && \
    echo "Staged LiteRT libraries and tools:"                                                   && \
    ls -lah "${LITERT_DEPLOY_DIR}/lib"                                                          && \
    test "$(find "${LITERT_DEPLOY_DIR}/lib" -maxdepth 1 -type f | wc -l)" -gt 0                 && \
    test -n "$(find "${LITERT_DEPLOY_DIR}/lib" -maxdepth 1 -type f \( -iname '*litert*.so' -o -iname '*litert*.so.*' -o -iname '*LiteRt*.so' -o -iname '*LiteRt*.so.*' -o -iname '*litert*.a' -o -iname '*LiteRt*.a' \) | head -1)" && \
    test -n "$(find "${LITERT_DEPLOY_DIR}/lib" -maxdepth 1 -type f \( -iname '*dispatch*.so' -o -iname '*dispatch*.so.*' -o -iname '*qnn*plugin*.so' -o -iname '*qnn*plugin*.so.*' -o -iname '*dispatch*.a' -o -iname '*qnn*plugin*.a' \) | head -1)"

# Strip debug symbols from LiteRT shared libraries to reduce image size.
# || true: some .so files may already be stripped or have non-strippable sections.
RUN find "${LITERT_DEPLOY_DIR}/lib" -name "*.so*" -exec strip --strip-unneeded {} \; || true

###############################################
# Stage 3: FastRPC Base Layer Builder
###############################################

FROM --platform=linux/arm64 debian:trixie-slim AS fastrpc-builder

ARG FASTRPC_VERSION

# Install build dependencies for fastrpc
RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends build-essential                                  && \
    apt-get install -y git wget unzip libtool libbsd-dev libyaml-dev pkg-config m4 autoconf        \
        automake                                                                                && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/*

# Build and install fastrpc
RUN git clone --branch ${FASTRPC_VERSION} --depth 1 https://github.com/quic/fastrpc.git         && \
    cd fastrpc                                                                                  && \
    autoreconf -is                                                                              && \
    CFLAGS='-UMACHINE_NAME_PATH -DMACHINE_NAME_PATH=\"/run/device-model\"'                         \
            ./configure --prefix=/usr --libdir=/usr/lib                                         && \
    make -j"$(nproc)"                                                                           && \
    make install                                                                                && \
    install -Dm644 "$(find . -type f -name remote.h -print -quit)" /opt/fastrpc/include/remote.h


###############################################
# Stage 4: amd64 Dependencies Base
# Adds the amd64 runtime libraries required by the Hexagon QAIC host tool.
###############################################

FROM --platform=linux/arm64 ubuntu:24.04 AS amd64_deps_ubuntu

RUN <<'AMD64_DEPS'
set -eu

dpkg --add-architecture amd64
UBUNTU_CODENAME="$(. /etc/os-release && echo "${VERSION_CODENAME}")"
{
    echo "deb [arch=amd64] http://archive.ubuntu.com/ubuntu ${UBUNTU_CODENAME} main restricted universe multiverse"
    echo "deb [arch=amd64] http://archive.ubuntu.com/ubuntu ${UBUNTU_CODENAME}-updates main restricted universe multiverse"
    echo "deb [arch=amd64] http://archive.ubuntu.com/ubuntu ${UBUNTU_CODENAME}-security main restricted universe multiverse"
} > /etc/apt/sources.list.d/amd64.list
if [ -s /etc/apt/sources.list.d/ubuntu.sources ]; then
    sed -i '/^Types:/i Architectures: arm64' /etc/apt/sources.list.d/ubuntu.sources
fi
if [ -s /etc/apt/sources.list ]; then
    sed -i 's/^deb /deb [arch=arm64] /' /etc/apt/sources.list
fi
apt-get update
apt-get install -y --no-install-recommends \
    libc6:amd64 libstdc++6:amd64 libgmp10:amd64
rm -rf /var/lib/apt/lists/*
AMD64_DEPS

###############################################
# Stage 5: llama.cpp Builder
# Builds shared llama.cpp libraries with the Hexagon SDK.
###############################################

FROM amd64_deps_ubuntu AS llamacpp_builder

ENV LLAMACPP_VERSION=b10182                                                                        \
    HEXAGON_SDK_VERSION=6.6.0.0                                                                    \
    HEXAGON_TOOLS_VERSION=19.0.02                                                                  \
    HEXAGON_ARCH=v73

COPY --from=fastrpc-builder /opt/fastrpc/include/remote.h /usr/include/remote.h
COPY --from=fastrpc-builder /usr/lib/libcdsprpc.so* /usr/lib/

RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends                                                     \
            autoconf automake build-essential ca-certificates cmake git libbsd-dev libgomp1        \
            libtool libyaml-dev m4 ninja-build pkg-config qemu-user-static unzip wget           && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/* /var/tmp/*

RUN <<'LLAMACPP_BUILD'
set -eu

DEPLOY_ROOT=/mnt/deploy/usr
WORK_DIR=/mnt/work/

mkdir -p "${DEPLOY_ROOT}/lib"
mkdir -p "${WORK_DIR}"

echo "Building llama.cpp ${LLAMACPP_VERSION} with Hexagon backend"

    wget --no-check-certificate                                                                    \
            "https://softwarecenter.qualcomm.com/api/download/software/sdks/Hexagon_SDK/Linux/Debian/${HEXAGON_SDK_VERSION}/Hexagon_SDK_Linux.zip" \
            -O /tmp/hexagon_sdk.zip
    unzip -q /tmp/hexagon_sdk.zip -d /opt
    rm /tmp/hexagon_sdk.zip

    wget --no-check-certificate                                                                    \
            "https://softwarecenter.qualcomm.com/api/download/software/tools/Hexagon_open_access/Linux/ARM64/Debian/${HEXAGON_TOOLS_VERSION}/Hexagon_open_access.Core.${HEXAGON_TOOLS_VERSION}.Linux-ARM64.tar.gz" \
            -O /tmp/hexagon_tools.tar.gz
    mkdir -p /opt/hexagon
    tar -xzf /tmp/hexagon_tools.tar.gz -C /opt/hexagon/
    rm /tmp/hexagon_tools.tar.gz

    HEXAGON_SDK_ROOT="/opt/Hexagon_SDK/${HEXAGON_SDK_VERSION}"
    HEXAGON_CMAKE_ROOT="${HEXAGON_SDK_ROOT}/build/cmake"
    HEXAGON_TOOLS_ROOT=/opt/hexagon
    export HEXAGON_SDK_ROOT HEXAGON_CMAKE_ROOT HEXAGON_TOOLS_ROOT
    export PATH="/opt/hexagon/Tools/bin:${PATH}"

    cp /usr/include/remote.h                                                                       \
            "${HEXAGON_SDK_ROOT}/ipc/fastrpc/remote/ship/UbuntuARM_aarch64/"
    cp /usr/include/remote.h                                                                       \
            "${HEXAGON_SDK_ROOT}/ipc/fastrpc/remote/ship/android_aarch64/"                         \
            2>/dev/null || true
    sed -i 's/string(FIND ${PREBUILT_LIB_DIR} /string(FIND "${PREBUILT_LIB_DIR}" /g'               \
        "${HEXAGON_SDK_ROOT}/build/cmake/hexagon_fun.cmake"

    mkdir -p "${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic/bin"
    printf '%s\n'                                                                                  \
            '#!/bin/sh'                                                                            \
            "exec qemu-x86_64-static ${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic/Ubuntu/qaic \"\$@\""     \
            > "${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic/bin/qaic"
    chmod +x "${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic/bin/qaic"

    git clone --depth 1 --branch "${LLAMACPP_VERSION}"                                             \
            https://github.com/ggerganov/llama.cpp.git ${WORK_DIR}/llama.cpp
    sed -i 's/GGML_SCHED_MAX_SPLIT_INPUTS [0-9]*/GGML_SCHED_MAX_SPLIT_INPUTS 256/'                 \
            ${WORK_DIR}/llama.cpp/ggml/src/ggml-backend.cpp

    cmake -S ${WORK_DIR}/llama.cpp -B ${WORK_DIR}/llama.cpp/build                                  \
            -DCMAKE_BUILD_TYPE=Release                                                             \
            -DGGML_HEXAGON=ON                                                                      \
            -DGGML_NATIVE=OFF                                                                      \
            -DGGML_BACKEND_DL=OFF                                                                  \
            -DBUILD_SHARED_LIBS=ON                                                                 \
            -DLLAMA_BUILD_COMMON=OFF                                                               \
            -DLLAMA_BUILD_TESTS=OFF                                                                \
            -DLLAMA_BUILD_EXAMPLES=OFF                                                             \
            -DLLAMA_BUILD_SERVER=OFF                                                               \
            -DLLAMA_BUILD_TOOLS=OFF                                                                \
            -DLLAMA_BUILD_APP=OFF                                                                  \
            -DHEXAGON_SDK_ROOT="${HEXAGON_SDK_ROOT}"                                               \
            -DHEXAGON_TOOLS_ROOT="${HEXAGON_TOOLS_ROOT}"                                           \
            -DHEXAGON_CMAKE_ROOT="${HEXAGON_CMAKE_ROOT}"                                           \
            -DHEXAGON_ARCH="${HEXAGON_ARCH}"                                                       \
            -DPREBUILT_LIB_DIR=linux_aarch64                                                       \
            -DCMAKE_INSTALL_PREFIX="${DEPLOY_ROOT}"                                                \
            -GNinja
    cmake --build ${WORK_DIR}/llama.cpp/build -j"$(nproc)"
    cmake --install ${WORK_DIR}/llama.cpp/build

    if ! find "${DEPLOY_ROOT}/lib" -maxdepth 1 -name '*.so' -print -quit | grep -q .; then
            find ${WORK_DIR}/llama.cpp/build -name '*.so' -type f                                  \
            -exec cp {} "${DEPLOY_ROOT}/lib/" \;
    fi
    mkdir -p "${DEPLOY_ROOT}/lib/rfsa/adsp"
    find "${DEPLOY_ROOT}/lib" -maxdepth 1 -name 'libggml-htp-v*.so'                                \
            -exec cp {} "${DEPLOY_ROOT}/lib/rfsa/adsp/" \;                                         \
            2>/dev/null || true

rm -rf ${WORK_DIR}/llama.cpp

LLAMACPP_BUILD

#########################
# Stage 6: Runtime Stage
#########################

FROM --platform=linux/arm64 debian:trixie-slim AS service
WORKDIR /root/app/site-packages

# Installing Runtime dependencies
RUN apt-get update                                                                              && \
    apt-get install -y --no-install-recommends libatomic1 libbsd0 libmd0 libc++1 libc++abi1        \
            libgomp1                                                                            && \
    rm -rf /var/lib/apt/lists/* /var/tmp/*

# Create directory structure for application and make it world-accessible
# Setting HOME to /tmp prevents KeyError: getpwuid() when running as arbitrary unnamed UID
ENV HOME=/tmp

# Create directory
RUN mkdir -p /iot-user/app/site-packages                                                        && \
    chmod -R 777 /iot-user

# Copy the virtual environment with web-api package installed with dependencies
COPY --from=builder /venv /venv

# Copy QNN libraries from builder stage
COPY --from=qnn_sdk_downloader /mnt/work/deploy/usr /usr

# Copy FastRPC libraries for CDSP communication
COPY --from=fastrpc-builder /usr/lib/libcdsprpc.so* /usr/lib/
COPY --from=fastrpc-builder /usr/lib/aarch64-linux-gnu/libyaml* /usr/lib/

# Copy the pinned llama.cpp and GGML shared libraries.
COPY --from=llamacpp_builder /mnt/deploy/usr /usr

# Install python3 as a runtime dependency (pip not needed — venv is pre-built)
RUN apt-get update                                                                              && \
    apt-get install -y                                                                             \
        python3                                                                                 && \
    apt-get clean                                                                               && \
    rm -rf /var/lib/apt/lists/*

# Copy LiteRT libraries built from source with external delegate support
# This overlays on top of the QNN libraries so the source-built libLiteRt.so
# (with TFLITE_ENABLE_EXTERNAL_DELEGATE=ON) takes precedence over pip version
COPY --from=litert_builder /mnt/work/deploy/usr /usr

ENV PATH=/venv/bin:$PATH
ENV LITERT_DISPATCH_DIR=/usr/lib
ENV LITERT_COMPILER_PLUGIN_DIR=/usr/lib
ENV T2E_DISPATCH_DIR=/usr/lib
ENV ADSP_LIBRARY_PATH=/usr/lib/rfsa/adsp
ENV CDSP_LIBRARY_PATH=/usr/lib/rfsa/adsp
ENV LD_LIBRARY_PATH=/usr/lib:$LD_LIBRARY_PATH
ENV T2E_PREFER_HTP=1
ENV T2E_REQUIRE_HTP=1

# Bake fastrpc DSP path config for all supported devices into a safe path
# that is never bind-mounted. The entrypoint copies it to
# /usr/share/qcom/conf.d/ at runtime after the bind-mount is in place.
RUN mkdir -p /etc/fastrpc                                                                       && \
    {                                                                                              \
      echo '# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.';               \
      echo '# SPDX-License-Identifier: BSD-3-Clause-Clear';                                      \
      echo 'machines:';                                                                            \
      echo '  Qualcomm Technologies, Inc. Monaco Monza addons:';                                  \
      echo '    DSP_LIBRARY_PATH: qcs8300/Qualcomm/QCS8300-RIDE/dsp';                             \
      echo '  Qualcomm Technologies, Inc. Addons IQ 9075 EVK:';                                   \
      echo '    DSP_LIBRARY_PATH: sa8775p/Qualcomm/SA8775P-RIDE/dsp';                               \
      echo '  Qualcomm Technologies, Inc. IQ8 8275 Pro SKU EVK:';                                 \
      echo '    DSP_LIBRARY_PATH: qcs8300/Qualcomm/QCS8300-RIDE/dsp';                             \
    } > /etc/fastrpc/hexagon-dsp-binaries.yaml

# Copy the Python entrypoint and make it executable
COPY entrypoint.py /entrypoint.py
RUN chmod +x /entrypoint.py

WORKDIR /mnt/work/models

# Container starts as root so entrypoint.py can adjust group IDs,
# then drops to iot-user before executing the application command.
ENTRYPOINT ["python3", "/entrypoint.py"]
