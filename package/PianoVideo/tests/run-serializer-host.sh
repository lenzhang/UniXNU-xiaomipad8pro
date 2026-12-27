#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The HEVC serializer against the real CoreMedia: run-serializer-host.sh [DIR for the program].
set -euo pipefail
if [ "$(uname -s)" != Darwin ]; then echo "SKIP vt_serializer_host (it needs macOS's CoreMedia)"; exit 0; fi
P=$(cd "$(dirname "$0")/.." && pwd)
if [ $# = 0 ]; then O=$(mktemp -d "${TMPDIR:-/tmp}/piano-video-serializer.XXXXXX"); trap 'rm -r -- "$O"' EXIT; else O=$1; fi
xcrun clang++ -std=c++20 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations \
  "$P/tests/vt_serializer_host.mm" -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
  -o "$O/vt_serializer_host"
"$O/vt_serializer_host"
