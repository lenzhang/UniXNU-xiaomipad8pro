#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the pen's path through PianoTouch.cpp (ASan/UBSan): pen_delivery_host.cpp over the functions pen_delivery_sources.py takes
# out of the kext's source. macOS only: it reads the events by the SDK's own IOLLEvent.h. PIANO_TOUCH_SOURCE: another PianoTouch.cpp.
set -euo pipefail
[ "$(uname)" = Darwin ] || { echo "SKIP: needs the macOS SDK's IOLLEvent.h"; exit 0; }
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 "$P/tests/pen_delivery_sources.py" "${PIANO_TOUCH_SOURCE:-$P/PianoTouch.cpp}" "$T/pen_delivery.inc"
"${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-elaborated-enum-base -fsanitize=address,undefined -fno-sanitize-recover=all \
  -fno-omit-frame-pointer -I "$P" -I "$P/../include" -DPIANO_PEN_DELIVERY="\"$T/pen_delivery.inc\"" "$P/tests/pen_delivery_host.cpp" \
  -o "$T/pen_delivery_host"
"$T/pen_delivery_host"
