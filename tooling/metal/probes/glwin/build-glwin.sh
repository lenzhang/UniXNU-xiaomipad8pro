#!/bin/bash
# SPDX-License-Identifier: MIT
# Build glwin (a plain NSOpenGLView window: the windowed-GL drawable check on a tablet).
# Usage: build-glwin.sh OUT   -> OUT/glwin (arm64, macOS 14, ad-hoc). Run on the tablet in the console user's session:
#   sudo launchctl asuser 501 /path/glwin SECONDS   (an orange window, a turning triangle; prints frames drawn)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-glwin.sh OUT}
mkdir -p "$out"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -Wall -Werror -framework Cocoa -framework OpenGL \
    "$here/glwin.m" -o "$out/glwin"
codesign -f -s - "$out/glwin"
