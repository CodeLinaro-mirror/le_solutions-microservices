#!/bin/sh
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

set -eu

# ============================================================================
# build-drogon.sh
#
# Builds Drogon HTTP framework from source with minimal dependencies.
# Disables all optional database/cache backends (PostgreSQL, MySQL, SQLite3,
# Redis, Brotli) to avoid unnecessary dependencies.
# ============================================================================

DEPLOY_DIR="${DEPLOY_DIR:-/build/deploy}"
DROGON_VERSION="${DROGON_VERSION:-v1.9.6}"

echo "=== Building Drogon ${DROGON_VERSION} ==="

# Native build on arm64; otherwise cross-compile with the aarch64 toolchain
# (crossbuild-essential-arm64). See build-fastrpc.sh for the same pattern.
BUILD_ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
if [ "${BUILD_ARCH}" = "arm64" ]; then
    CROSS_CMAKE_ARGS=""
else
    # CMAKE_SYSTEM_NAME/CMAKE_SYSTEM_PROCESSOR are required so CMake knows
    # it's cross-compiling — otherwise Drogon's FindFilesystem.cmake try_run()s
    # the compiled aarch64 test program on this amd64 host, which fails
    # without qemu-user-static + binfmt_misc set up.
    CROSS_CMAKE_ARGS="-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++"
fi

# Clone Drogon
git clone --depth 1 --branch "${DROGON_VERSION}" \
    https://github.com/drogonframework/drogon.git /tmp/drogon

cd /tmp/drogon
git submodule update --init

# Build without libuuid: it compiles in util-linux's lib/randutils.c, which is licensed LGPL.
# utils::getUuid() makes a random (version 4) UUID from getrandom() instead.
python3 - <<'DROGON_NO_LIBUUID'
import re
def edit(path, fn):
    s = open(path).read()
    t = fn(s)
    assert t != s, path
    open(path, "w").write(t)
edit("CMakeLists.txt", lambda s: re.sub(
    r'if \(NOT \$\{CMAKE_SYSTEM_NAME\} STREQUAL "FreeBSD"\n    AND NOT \$\{CMAKE_SYSTEM_NAME\} STREQUAL "OpenBSD"\n    AND NOT WIN32\)\n    find_package\(UUID REQUIRED\).*?endif \(NOT \$\{CMAKE_SYSTEM_NAME\} STREQUAL "FreeBSD"\n    AND NOT \$\{CMAKE_SYSTEM_NAME\} STREQUAL "OpenBSD"\n    AND NOT WIN32\)\n',
    "", s, flags=re.S))
edit("cmake/templates/DrogonConfig.cmake.in", lambda s: s.replace("find_dependency(UUID REQUIRED)\n", ""))
def utils(s):
    s = s.replace("#include <uuid.h>\n#include <unistd.h>", "#include <sys/random.h>\n#include <cerrno>\n#include <unistd.h>")
    return s.replace(
        "    uuid_t uu;\n    uuid_generate(uu);\n    auto uuid = createUuidString((const char *)uu, 16, lowercase);\n    return uuid;\n",
        "    unsigned char uu[16];\n"
        "    for (size_t got = 0; got < sizeof(uu);)\n"
        "    {\n"
        "        auto n = getrandom(uu + got, sizeof(uu) - got, 0);\n"
        "        if (n > 0)\n"
        "            got += static_cast<size_t>(n);\n"
        "        else if (errno != EINTR)\n"
        "            abort();\n"
        "    }\n"
        "    uu[6] = (uu[6] & 0x0f) | 0x40;\n"
        "    uu[8] = (uu[8] & 0x3f) | 0x80;\n"
        "    return createUuidString((const char *)uu, 16, lowercase);\n")
edit("lib/src/Utilities.cc", utils)
DROGON_NO_LIBUUID

# Configure with minimal dependencies
cmake -S . -B build \
    ${CROSS_CMAKE_ARGS} \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${DEPLOY_DIR}/usr" \
    -DBUILD_SHARED_LIBS=ON \
    -DBUILD_EXAMPLES=OFF \
    -DBUILD_CTL=OFF \
    -DBUILD_TESTING=OFF \
    -DUSE_MYSQL=OFF \
    -DUSE_SQLITE3=OFF \
    -DUSE_POSTGRESQL=OFF \
    -DUSE_REDIS=OFF \
    -DUSE_BROTLI=OFF \
    -DUSE_SPDLOG=OFF \
    -DUSE_YAML_CPP=OFF

# Build and install
cmake --build build -j$(nproc)
cmake --install build

# Cleanup (the license texts are kept for the image)
mkdir -p "${DEPLOY_DIR}/usr/share/licenses/drogon" "${DEPLOY_DIR}/usr/share/licenses/trantor"
cp /tmp/drogon/LICENSE "${DEPLOY_DIR}/usr/share/licenses/drogon/"
cp /tmp/drogon/trantor/License "${DEPLOY_DIR}/usr/share/licenses/trantor/"
rm -rf /tmp/drogon

echo "✓ Drogon ${DROGON_VERSION} installed"
