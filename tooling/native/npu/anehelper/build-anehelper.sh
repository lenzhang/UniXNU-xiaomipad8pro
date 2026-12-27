#!/bin/bash
# Build the neural-engine helper (piano-aned-helper) and its client probe for the tablet (arm64 macOS).
# The proof line has its own script: proof/build-proof.sh.
# usage: build-anehelper.sh OUT_DIR [CONTROL_HEADER_DIR]   (absolute paths)
#   CONTROL_HEADER_DIR holds PianoAneControl.h (default: package/PianoAne of this checkout).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-anehelper.sh OUT_DIR [CONTROL_HEADER_DIR]}"
ctl="${2:-$here/../../../../package/PianoAne}"
[ -f "$ctl/PianoAneControl.h" ] || { echo "build-anehelper: no PianoAneControl.h in $ctl" >&2; exit 1; }
mkdir -p "$out"
flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK)
cd "$here"
xcrun clang "${flags[@]}" -I "$ctl" -o "$out/piano-aned-helper" anehelper_main.c -framework CoreFoundation -framework IOKit
xcrun clang -arch arm64 -fobjc-arc -O1 -Wall -o "$out/ane_client_probe" tests/ane_client_probe.m -framework Foundation -framework IOSurface
built=("$out/piano-aned-helper" "$out/ane_client_probe")
codesign -s - -f "${built[@]}" 2>/dev/null
shasum -a 256 "${built[@]}" | sed "s|$out/||"
