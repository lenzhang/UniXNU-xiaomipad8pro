#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# Build piano-pen-pair (README.md): thin arm64, macOS 14+, signed ad hoc. Prints the output path; the CDHash goes to stderr.
#   app    PianoPenPair.app, no entitlement: runs without a trust cache entry, and macOS asks once whether it may use Bluetooth
#   image  the bare program with image.entitlements: AMFI runs it only from the boot's trust cache, so only an image can carry it
#   usage: build.sh app|image OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
kind=${1:-} O=${2:-}
case $kind in app|image) ;; *) echo "usage: build.sh app|image OUTDIR" >&2; exit 2;; esac
[ -n "$O" ] || { echo "usage: build.sh app|image OUTDIR" >&2; exit 2; }
mkdir -p "$O"
sign=(--identifier com.unixnu.piano.pen.pair --pagesize 4096)
if [ "$kind" = app ]; then
  out=$O/PianoPenPair.app B=$O/PianoPenPair.app/Contents/MacOS/piano-pen-pair
  mkdir -p "$(dirname "$B")"
  cp "$H/Info.plist" "$out/Contents/Info.plist"
  plutil -lint "$out/Contents/Info.plist" >&2
else
  out=$O/piano-pen-pair B=$O/piano-pen-pair
  sign+=(--entitlements "$H/image.entitlements")
fi
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror \
  "$H/piano-pen-pair.m" -framework AppKit -framework CoreBluetooth -framework IOKit -o "$B"
chmod 755 "$B"
codesign --force --sign - "${sign[@]}" "$out"
codesign --verify --strict "$out"
codesign -dvvv "$out" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2 || true
echo "$out"
