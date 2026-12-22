#!/bin/bash
# SPDX-License-Identifier: MIT
# Build standalone arm64 dualsource (min macOS 14, ad-hoc signed, no entitlements). The shader
# library, with Chromium's own Graphite functions, is embedded: the tablet needs this one file.
# Usage: build.sh OUT_BINARY [METAL_FLAG ...]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: $0 OUT_BINARY [METAL_FLAG ...]}
shift
mkdir -p "$(dirname "$out")"
work=$(mktemp -d "${TMPDIR:-/tmp}/dualsource-build.XXXXXX")
trap 'rm -rf "$work"' EXIT
airs=()
for source in "$here/dualsource.metal" "$here/../../direct-a830/render/GraphiteDualSource.metal"; do
    air="$work/$(basename "$source" .metal).air"
    xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 "$@" -c "$source" -o "$air"
    airs+=("$air")
done
xcrun --sdk macosx metallib "${airs[@]}" -o "$work/dualsource.metallib"
xcrun --sdk macosx clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -arch arm64 -mmacosx-version-min=14.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -fobjc-arc \
    "$here/dualsource.mm" -framework Foundation -framework Metal \
    -Wl,-sectcreate,__DATA,__metallib,"$work/dualsource.metallib" -o "$out"
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
