#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the fragment rows of the Mesa fragment audit (W-136): OUT/mtlfrag with OUT/mtlfrag.metallib.
# Usage: build-fragrows.sh OUT   (arm64e, macOS 14, ad-hoc signed; FRAGROWS_SANITIZE=address|undefined
#   instruments mtlfrag for host runs)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-fragrows.sh OUT}
mkdir -p "$out"
cflags=(-target arm64e-apple-macos14.0 -O2 -Wall -Wextra -Werror -fobjc-arc)
if [ -n "${FRAGROWS_SANITIZE:-}" ]; then
    cflags+=(-fsanitize="$FRAGROWS_SANITIZE" -fno-omit-frame-pointer -fno-sanitize-recover=all)
fi
xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -c "$here/mtlfrag.metal" \
    -o "$out/mtlfrag.air"
xcrun -sdk macosx metallib "$out/mtlfrag.air" -o "$out/mtlfrag.metallib"
rm -f "$out/mtlfrag.air"
xcrun clang "${cflags[@]}" "$here/mtlfrag.m" -framework Foundation -framework Metal -o "$out/mtlfrag"
codesign -f -s - --timestamp=none "$out/mtlfrag" 2>/dev/null
echo "build-fragrows: $out/mtlfrag $out/mtlfrag.metallib"
