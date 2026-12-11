#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
for arch in ${RENDER_ARCHES:-arm64 arm64e}; do
    for sanitize in ${RENDER_SANITIZERS:-none address,undefined}; do
        echo "Direct render host verification: $arch / $sanitize"
        DIRECT_A830_ARCH="$arch" DIRECT_A830_SANITIZE="$sanitize" "$here/../build.sh" --render-test
    done
done
