#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the software-decode probe: one arm64 file (min macOS 14, shaders inside, ad-hoc signed, no entitlements).
# Usage: build.sh OUT_BINARY
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: $0 OUT_BINARY}
arch=${PROBE_ARCH:-arm64}   # arm64e: to load an arm64e Metal driver bundle into it on a host
mkdir -p "$(dirname "$out")"
work=$(mktemp -d "${TMPDIR:-/tmp}/swdecode-probe.XXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun --sdk macosx metal -std=metal3.0 -mmacosx-version-min=14.0 -o "$work/probe.metallib" "$here/swdecode-probe.metal"
xcrun --sdk macosx clang -O2 -Wall -Wextra -Werror -arch "$arch" -mmacosx-version-min=14.0 -fobjc-arc \
    -isysroot "$(xcrun --sdk macosx --show-sdk-path)" "$here/swdecode-probe.m" \
    -sectcreate __DATA __metallib "$work/probe.metallib" \
    -framework AVFoundation -framework Foundation -framework Metal -framework VideoToolbox -framework CoreVideo -framework CoreMedia \
    -framework CoreImage -framework QuartzCore -framework IOSurface -framework CoreGraphics -o "$out"
codesign --force -s - "$out"
codesign --verify --strict "$out"
printf '%s\n' "$out"
