#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build on macOS. The binary runs on the machine whose VideoToolbox is under test.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
output=$root/out/native-tools/video-4k-multi
if [ "$#" -gt 0 ]; then output=$1; fi
mkdir -p "$(dirname "$output")"
xcrun clang++ -std=c++17 -arch arm64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror \
  -Wno-deprecated-declarations -fobjc-arc -I "$root/package/PianoVideo" "$root/tooling/native/video-4k-multi.mm" \
  -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o "$output"
codesign -f -s - "$output"
printf 'Built %s\n' "$output"
