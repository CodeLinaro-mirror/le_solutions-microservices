#!/bin/sh
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

set -eu

# ============================================================================
# cherry-pick-system-libs.sh
#
# Cherry-picks required system libraries from the build environment into the
# deployment directory for the minimal runtime image.
# Includes additional libraries for gRPC and protobuf support.
# ============================================================================

EXPORT_DIR="${EXPORT_DIR:-/export}"

echo "=== Cherry-picking system libraries ==="

# Create target directory
mkdir -p "${EXPORT_DIR}/usr/lib"

# List of required system libraries (base + gRPC/protobuf + nghttp2).
# libcurl and libzip are not here: both are built from source (QAIServe/Dockerfile)
# and arrive with the builder's deploy tree. libcurl has only HTTP/HTTPS, HTTP/2
# and OpenSSL (Debian's would add RTMP/IDN/LDAP/SSH/Kerberos and, through them,
# the LGPL GnuTLS stack, libunistring and libkeyutils); libzip has zlib only
# (Debian's links liblzma, libzstd and libbz2). libzstd also stays out of this
# list: the runtime base image already ships it for libcrypto.
# NOTE: libssl/libcrypto are deliberately excluded — the actual runtime
# image (distroless/cc-debian13) already ships libssl.so.3/libcrypto.so.3 under
# /usr/lib/aarch64-linux-gnu/.
REQUIRED_LIBS="libyaml-0 libbsd libmd libjsoncpp libz libatomic libnghttp2 libgrpc++ libgrpc libgpr libaddress_sorting libprotobuf libre2 libcares libupb libgomp"

# Cherry-pick only the required system .so files (with symlinks preserved).
# These are libraries not already bundled via the builder deploy tree:
#   fastrpc deps:  libyaml-0-2, libbsd, libmd
#   Drogon deps:   libjsoncpp, libz (libssl/libcrypto come from the
#                  runtime base image, see note above)
#   C++ atomics:   libatomic
#   gRPC/protobuf: libgrpc++, libgrpc, libprotobuf, and their transitive deps
#                  (abseil, re2, c-ares, gpr, upb, address_sorting)
#   llama.cpp:     libgomp (OpenMP runtime required by llama-server)
# distroless/cc-debian13 already ships: libc6, libstdc++6, libgcc-s1, libm
#
# Uses find to locate .so files regardless of whether Debian placed them under
# /usr/lib/aarch64-linux-gnu/, /usr/lib/, or /lib/ — all three are searched.
for lib in $REQUIRED_LIBS; do
    find /usr/lib /usr/lib/aarch64-linux-gnu /lib -name "${lib}.so*" -exec cp -dp {} "${EXPORT_DIR}/usr/lib/" \; 2>/dev/null || true
done && \
    find /usr/lib /lib -name "libabsl_*.so*" -exec cp -dp {} /export/usr/lib/ \;
# Debian packages abseil as dozens of separately-named component libraries
# (libabsl_base.so.*, libabsl_strings.so.*, libabsl_synchronization.so.*, ...)
# rather than a single libabsl.so — the plain "${lib}.so*" glob above never
# matches any of them, so it is cherry-picked separately right above.

# Ship the license (Debian copyright file) of every package a library came from.
for f in $(for lib in $REQUIRED_LIBS; do find /usr/lib /usr/lib/aarch64-linux-gnu /lib -name "${lib}.so*" 2>/dev/null; done; \
           find /usr/lib /lib -name "libabsl_*.so*" 2>/dev/null); do
    dpkg -S "$f" 2>/dev/null | cut -d: -f1
done | sort -u | while read -r pkg; do
    [ -f "/usr/share/doc/${pkg}/copyright" ] || continue
    # Under usr/share/licenses, not usr/share/doc: the runtime base image
    # may already have a non-directory entry there (e.g. libgomp1).
    mkdir -p "${EXPORT_DIR}/usr/share/licenses/${pkg}"
    cp -L "/usr/share/doc/${pkg}/copyright" "${EXPORT_DIR}/usr/share/licenses/${pkg}/copyright"
done

echo "✓ System libraries cherry-picked to ${EXPORT_DIR}/usr/lib"
