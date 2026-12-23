#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the texture / vertex rows of the Mesa texture-vertex audit (W-136): OUT/mtltexvtx with
# OUT/mtltexvtx.metallib.
# Usage: build-texvtxrows.sh OUT   (arm64e, macOS 14, ad-hoc signed; TEXVTXROWS_SANITIZE=address|undefined
#   instruments mtltexvtx for host runs)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-texvtxrows.sh OUT}
mkdir -p "$out"
cflags=(-target arm64e-apple-macos14.0 -O2 -Wall -Wextra -Werror -fobjc-arc)
if [ -n "${TEXVTXROWS_SANITIZE:-}" ]; then
    cflags+=(-fsanitize="$TEXVTXROWS_SANITIZE" -fno-omit-frame-pointer -fno-sanitize-recover=all)
fi
xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -c "$here/mtltexvtx.metal" \
    -o "$out/mtltexvtx.air"
xcrun -sdk macosx metallib "$out/mtltexvtx.air" -o "$out/mtltexvtx.metallib"
rm -f "$out/mtltexvtx.air"
xcrun -sdk macosx clang "${cflags[@]}" "$here/mtltexvtx.m" -framework Foundation -framework Metal \
    -o "$out/mtltexvtx"
codesign -f -s - --timestamp=none "$out/mtltexvtx" 2>/dev/null
echo "build-texvtxrows: $out/mtltexvtx $out/mtltexvtx.metallib"
