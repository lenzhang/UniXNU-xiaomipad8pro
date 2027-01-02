#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds PianoVideoEncoders.bundle (PianoVideoEncoders.c says what it is for). Both slices: Apple's programs are arm64e, others arm64.
# VideoToolbox takes an encoder bundle only when its signature is Apple's or its CDHash is in the trust cache, which is where stage.py puts
# every slice's; on a stock Mac the bundle is ignored.
# Usage: bash tooling/native/piano-video-encoders/build.sh [OUT_DIR]
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd)
O=${1:-$S/../../../out/piano-video-encoders}
B=$O/PianoVideoEncoders.bundle/Contents
mkdir -p "$B/MacOS"
xcrun --sdk macosx clang -arch arm64e -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fvisibility=hidden -bundle \
  ${TEST_CFLAGS:-} "$S/PianoVideoEncoders.c" -framework VideoToolbox -framework CoreFoundation -o "$B/MacOS/PianoVideoEncoders"
install -m 0644 "$S/Info.plist" "$B/Info.plist"
codesign --force --sign - --pagesize 4096 "$O/PianoVideoEncoders.bundle" 2>/dev/null
codesign --verify --strict "$O/PianoVideoEncoders.bundle"
