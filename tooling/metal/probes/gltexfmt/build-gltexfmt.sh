#!/bin/bash
# SPDX-License-Identifier: MIT
# Build gltexfmt (a GL texture-format sampling check through Apple's OpenGL-on-Metal renderer) and, for
# host runs only, direct-answers-proxy.dylib (Apple's renderer on this Mac's GPU, asking the Direct
# device's capability answers).
# Usage: build-gltexfmt.sh OUT  -> OUT/gltexfmt, OUT/glprims and OUT/glwr (arm64e, macOS 14, ad-hoc),
#   OUT/direct-answers-proxy.dylib
#   tablet:  OUT/gltexfmt --list | OUT/gltexfmt CASE [nearest|linear [fetch|sample [image|sub|pbo]]]
#   tablet:  OUT/glprims --list | OUT/glprims MODE   (point, line and triangle coverage, W-093)
#   tablet:  OUT/glwr --list | OUT/glwr MODE         (WebRender's tiles, copies and blends beyond the matrix, W-093)
#   host:    DYLD_INSERT_LIBRARIES=OUT/direct-answers-proxy.dylib GLTEXFMT_FAMILIES=direct OUT/gltexfmt CASE ...
#   GLTEXFMT_SANITIZE=address|undefined builds both instrumented (host runs only).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-gltexfmt.sh OUT}
dev="$here/../../c179/direct/DirectDevice.inc"
# The Direct device's supportsFamily: answer, read from this tree so the host proxy asks the same set.
families=$(awk '/^- \(BOOL\)supportsFamily:/ {on = 1} on {print} on && /^}/ {exit}' "$dev" |
    grep -o 'MTLGPUFamily[A-Za-z0-9]*' | grep -vx MTLGPUFamily | sort -u | paste -sd, -)
[ -n "$families" ] || { echo "build-gltexfmt: no family answer found in $dev" >&2; exit 1; }
mkdir -p "$out"
cflags=(-target arm64e-apple-macos14.0 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations)
if [ -n "${GLTEXFMT_SANITIZE:-}" ]; then
    cflags+=(-fsanitize="$GLTEXFMT_SANITIZE" -fno-omit-frame-pointer -fno-sanitize-recover=all)
fi
xcrun clang "${cflags[@]}" "$here/gltexfmt.m" -framework OpenGL -o "$out/gltexfmt"
xcrun clang "${cflags[@]}" "$here/glprims.m" -framework OpenGL -o "$out/glprims"
xcrun clang "${cflags[@]}" "$here/glwr.m" -framework OpenGL -framework IOSurface -framework CoreFoundation -o "$out/glwr"
xcrun clang++ "${cflags[@]}" -std=c++17 -fobjc-arc -dynamiclib "-DGLTEXFMT_DIRECT_FAMILIES=$families" \
    "$here/direct-answers-proxy.mm" -framework Foundation -framework Metal -o "$out/direct-answers-proxy.dylib"
codesign -f -s - --timestamp=none "$out/gltexfmt" "$out/glprims" "$out/glwr" "$out/direct-answers-proxy.dylib" 2>/dev/null
echo "build-gltexfmt: $out/gltexfmt (families asked by the host proxy: $families)"
