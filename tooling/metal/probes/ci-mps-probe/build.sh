#!/bin/sh
set -eu

src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:-${TMPDIR:-/tmp}/ci-mps-probe}
sdk=$(xcrun --sdk macosx --show-sdk-path)

xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -isysroot "$sdk" \
    -fobjc-arc -O2 -Wall -Wextra -Werror "$src/probe.m" -o "$out" \
    -framework Foundation -framework SystemConfiguration -framework CoreGraphics \
    -framework CoreImage -framework CoreVideo -framework IOSurface -framework Metal -framework MetalPerformanceShaders -lbsm
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
