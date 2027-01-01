#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build cursorprobe (piano-cursor-probe) for the tablet: arm64e against the host's macOS SDK, no private framework linked at
# build time (MobileGestalt and SkyLight are opened with dlopen at run time). Read-only tool; see README.md.
# Usage: build.sh [OUTPUT]      (default: cursorprobe beside this script; never commit the binary)
#        build.sh --drag [OUTPUT]   dragprobe instead: the left button and the pointer, one line per change
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
if [ "${1:-}" = --drag ]; then
    exec xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror \
        "$here/dragprobe.c" -o "${2:-$here/dragprobe}" -framework ApplicationServices
fi
exec xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror -fobjc-arc \
    "$here/cursorprobe.m" -o "${1:-$here/cursorprobe}" -framework CoreFoundation -framework IOKit
