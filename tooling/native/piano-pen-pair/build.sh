#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# Build piano-pen-pair (configs/userland.toml unit piano-pen-pair): thin arm64, macOS 14+, signed ad hoc with piano-pen-pair.entitlements,
# so AMFI runs it only from the trust cache. Prints the output path; the CDHash goes to stderr.
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
B=$O/piano-pen-pair
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror \
  "$H/piano-pen-pair.m" -framework Foundation -framework CoreBluetooth -framework IOKit -o "$B.tmp"
codesign --force --sign - --identifier com.unixnu.piano.pen.pair --pagesize 4096 --entitlements "$H/piano-pen-pair.entitlements" "$B.tmp" 2>/dev/null
codesign --verify --strict "$B.tmp"
chmod 755 "$B.tmp"
mv -f "$B.tmp" "$B"
codesign -dvvv "$B" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2 || true
echo "$B"
