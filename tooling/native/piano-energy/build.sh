#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build piano-energy (README.md) into one folder for the tablet: thin arm64, macOS 14+, signed ad hoc. The folder has piano-ux-goals too,
# whose session half opens the page and scrolls it.
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
bash "$H/../piano-ux-goals/build.sh" "$O"
cc() { xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror "$@"; }
sign() { codesign --force --sign - --identifier "com.unixnu.piano.$1" --pagesize 4096 "$2" 2>/dev/null; codesign --verify --strict "$2"; }
cc "$H/energytrace.c" -o "$O/energytrace" -framework CoreFoundation -framework IOKit
cc -fobjc-arc "$H/energyact.m" -o "$O/energyact" -framework AppKit -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework QuartzCore
sign energytrace "$O/energytrace"
sign energyact "$O/energyact"
[ -s "$O/clip-1080p30.mp4" ] || "$O/energyact" makeclip "$O/clip-1080p30.mp4"
install -m 0755 "$H/piano-energy.sh" "$O/piano-energy.sh"
echo "$O: piano-energy.sh, clip $(($(stat -f %z "$O/clip-1080p30.mp4") / 1000000)) MB"
