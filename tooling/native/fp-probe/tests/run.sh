#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Host tests of fp-probe. PIANO_FPAPP=FILE also runs the stock command handler on the request, in an emulator (python3 with unicorn;
# PYTHON names another interpreter).
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd); B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -o "$B/message_host" "$T/message_host.c"
"$B/message_host" >"$B/request"
python3 "$T/test_on_tablet.py"
if [ -n "${PIANO_FPAPP:-}" ]; then "${PYTHON:-python3}" -I "$T/run_handler.py" "$PIANO_FPAPP" "$B/request"
else echo "skipped: the stock handler (PIANO_FPAPP is not set)"; fi
