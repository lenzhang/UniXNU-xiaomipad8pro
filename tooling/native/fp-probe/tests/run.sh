#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Host tests of fp-probe and fp-gfpia. PIANO_FPAPP=FILE, and PIANO_GFPIA=FILE with PIANO_GF_HAL=FILE (joined images and odm's
# libgf_hal.so), also run the stock command handlers on our messages, in an emulator (python3 with unicorn; PYTHON names another one).
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd); B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -o "$B/message_host" "$T/message_host.c"
"$B/message_host" >"$B/request"
python3 "$T/test_on_tablet.py"
python3 "$T/test_gfpia_on_tablet.py"
if [ -n "${PIANO_FPAPP:-}" ]; then "${PYTHON:-python3}" -I "$T/run_handler.py" "$PIANO_FPAPP" "$B/request"
else echo "skipped: the stock handler (PIANO_FPAPP is not set)"; fi
if [ -n "${PIANO_GFPIA:-}" ] && [ -n "${PIANO_GF_HAL:-}" ]; then
  "${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -shared -fPIC -o "$B/gf_lib" "$T/gf_lib.c"
  "${PYTHON:-python3}" -I "$T/run_gfpia.py" "$PIANO_GFPIA" "$PIANO_GF_HAL" "$B/gf_lib"
else echo "skipped: the stock gfpia (PIANO_GFPIA and PIANO_GF_HAL are not set)"; fi
