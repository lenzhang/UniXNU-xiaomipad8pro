#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of package/include/PianoHidActivity.h, the user-activity tickle a device gives IOHIDSystem after a report macOS took
# (ledger 25; ASan/UBSan): hid_activity_host.cpp is the limiter itself, one tickle per device per 100 ms, every report rate, every
# thread. Run by the self-tests.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" "$P/tests/hid_activity_host.cpp" -o "$T/hid_activity_host"
"$T/hid_activity_host"
