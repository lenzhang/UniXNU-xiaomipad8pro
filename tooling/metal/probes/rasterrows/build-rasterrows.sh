#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the raster rows of the Mesa raster audit (W-136): OUT/mtlraster with OUT/mtlraster.metallib (Metal draws)
# and, through the gltexfmt build, OUT/glprims (the same rows through Apple's OpenGL renderer).
# Usage: build-rasterrows.sh OUT   (arm64e, macOS 14, ad-hoc signed; RASTERROWS_SANITIZE=address|undefined
#   instruments mtlraster and glprims for host runs)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-rasterrows.sh OUT}
mkdir -p "$out"
cflags=(-target arm64e-apple-macos14.0 -O2 -Wall -Wextra -Werror -fobjc-arc)
if [ -n "${RASTERROWS_SANITIZE:-}" ]; then
    cflags+=(-fsanitize="$RASTERROWS_SANITIZE" -fno-omit-frame-pointer -fno-sanitize-recover=all)
fi
xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -c "$here/mtlraster.metal" \
    -o "$out/mtlraster.air"
xcrun -sdk macosx metallib "$out/mtlraster.air" -o "$out/mtlraster.metallib"
rm -f "$out/mtlraster.air"
xcrun clang "${cflags[@]}" "$here/mtlraster.m" -framework Foundation -framework Metal -o "$out/mtlraster"
GLTEXFMT_SANITIZE=${RASTERROWS_SANITIZE:-} "$here/../gltexfmt/build-gltexfmt.sh" "$out" >/dev/null
codesign -f -s - --timestamp=none "$out/mtlraster" 2>/dev/null
echo "build-rasterrows: $out/mtlraster $out/mtlraster.metallib $out/glprims"
