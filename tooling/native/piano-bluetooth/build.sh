#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
# Build piano-bt-probe (configs/userland.toml unit piano-bt-probe; docs/drivers/bluetooth.md 8.9 and 8.10): thin arm64, macOS 14+,
# signed ad hoc as com.unixnu.piano.bluetooth.probe with piano-bt-probe.entitlements: com.apple.private.tcc.allow with Bluetooth, and
# Input Monitoring for the keyboard reports of --hid-watch, + no-container. AMFI runs it only from the trust cache (the tablet's ESP).
# Prints the output path; the CDHash goes to stderr. After yzddmr6/onepluspad-2pro-macos userland/bt-probe/build.py (NOTICE-btdiag.md).
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
B=$O/piano-bt-probe
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror \
  "$H/probe.m" -framework Foundation -framework IOBluetooth -framework CoreBluetooth -framework CoreAudio -framework IOKit -o "$B.tmp"
codesign --force --sign - --identifier com.unixnu.piano.bluetooth.probe --pagesize 4096 --entitlements "$H/piano-bt-probe.entitlements" "$B.tmp" 2>/dev/null
codesign --verify --strict "$B.tmp"
chmod 755 "$B.tmp"
mv -f "$B.tmp" "$B"
codesign -dvvv "$B" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2 || true
echo "$B"
