#!/bin/sh
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

set -eu

# ============================================================================
# cherry-pick-system-libs.sh
#
# Cherry-picks required system libraries from the build environment into the
# deployment directory for the minimal runtime image.
# ============================================================================

EXPORT_DIR="${EXPORT_DIR:-/export}"

echo "=== Cherry-picking system libraries ==="

# Create target directory
mkdir -p "${EXPORT_DIR}/usr/lib"

# List of required system libraries
REQUIRED_LIBS="libyaml-0 libbsd libmd libjsoncpp libssl libcrypto libz libatomic libgomp"

# Copy each library and its symlinks
#
# Uses find to locate .so files regardless of whether Debian/Ubuntu placed
# them under /usr/lib/aarch64-linux-gnu/, /usr/lib/, or /lib/ — this stage
# cross-compiles from $BUILDPLATFORM (see Dockerfile), so the aarch64
# packages installed via `:arm64` land under /usr/lib/aarch64-linux-gnu/,
# not the host's own native multiarch path.
for lib in $REQUIRED_LIBS; do
    find /usr/lib /usr/lib/aarch64-linux-gnu /lib -name "${lib}.so*" -exec cp -dp {} "${EXPORT_DIR}/usr/lib/" \; 2>/dev/null || true
done

# Ship the license (Debian copyright file) of every package a library came from.
for f in $(for lib in $REQUIRED_LIBS; do find /usr/lib /usr/lib/aarch64-linux-gnu /lib -name "${lib}.so*" 2>/dev/null; done); do
    dpkg -S "$f" 2>/dev/null | cut -d: -f1
done | sort -u | while read -r pkg; do
    [ -f "/usr/share/doc/${pkg}/copyright" ] || continue
    # Under usr/share/licenses, not usr/share/doc: the runtime base image
    # may already have a non-directory entry there (e.g. libgomp1).
    mkdir -p "${EXPORT_DIR}/usr/share/licenses/${pkg}"
    cp -L "/usr/share/doc/${pkg}/copyright" "${EXPORT_DIR}/usr/share/licenses/${pkg}/copyright"
done

echo "✓ System libraries cherry-picked to ${EXPORT_DIR}/usr/lib"
