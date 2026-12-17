#!/bin/sh
set -eu

src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:-$src/pitchsweep}
sdk=$(xcrun --sdk macosx --show-sdk-path)

mkdir -p "$(dirname -- "$out")"
xcrun --sdk macosx clang++ -std=c++20 -arch arm64 -mmacosx-version-min=14.0 -isysroot "$sdk" \
    -fobjc-arc -O2 -Wall -Wextra -Werror "$src/pitchsweep.mm" -o "$out" \
    -framework Foundation -framework IOSurface -framework Metal
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
