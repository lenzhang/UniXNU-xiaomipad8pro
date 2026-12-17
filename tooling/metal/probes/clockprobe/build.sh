#!/bin/bash
# SPDX-License-Identifier: MIT
# Build standalone arm64 clockprobe (min macOS 14, ad-hoc signed, no private entitlements).
# Usage: build.sh OUT_BINARY
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: $0 OUT_BINARY}
mkdir -p "$(dirname "$out")"
sdk=$(xcrun --sdk macosx --show-sdk-path)
xcrun --sdk macosx clang++ -std=c++17 -O2 -Wall -Wextra -Werror \
    -arch arm64 -mmacosx-version-min=14.0 -isysroot "$sdk" -fobjc-arc \
    "$here/clockprobe.mm" \
    -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics \
    -framework ImageIO -framework QuartzCore -framework CoreText \
    -o "$out"
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
