#!/bin/bash
# SPDX-License-Identifier: MIT
# Build standalone arm64 perfrows (min macOS 14, ad-hoc signed, no entitlements); the shader library is embedded, so
# the tablet needs this one file. Usage: build.sh OUT_BINARY
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: $0 OUT_BINARY}
mkdir -p "$(dirname "$out")"
work=$(mktemp -d "${TMPDIR:-/tmp}/perfrows-build.XXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -c "$here/perfrows.metal" -o "$work/perfrows.air"
xcrun --sdk macosx metallib "$work/perfrows.air" -o "$work/perfrows.metallib"
xcrun --sdk macosx clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -arch arm64 -mmacosx-version-min=14.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -fobjc-arc \
    "$here/perfrows.mm" -framework Foundation -framework Metal \
    -Wl,-sectcreate,__DATA,__metallib,"$work/perfrows.metallib" -o "$out"
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
