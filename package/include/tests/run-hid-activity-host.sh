#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests of package/include/PianoHidActivity.h, the user-activity tickle the input drivers give IOHIDSystem after a report macOS
# took (ledger 25; ASan/UBSan):
#   hid_activity_host.cpp  the limiter itself: one tickle per device per 100 ms, every report rate, every thread;
#   hid_delivery_host.cpp  the four delivery points that use it, each compiled out of its kext's own source (a delivery point
#                          that stops tickling fails here, and with it its kext's build, which runs this script), and PianoKeyboard's
#                          power changes: the reports releaseAll makes are delivered and never tickle, a report of the cover's still does.
#   contact_boost_host.cpp PianoContactBoost.h, on the same contact rules: when a touch surface asks for the GPU's touch floor.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" "$P/tests/hid_activity_host.cpp" -o "$T/hid_activity_host"
"$T/hid_activity_host"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" "$P/tests/contact_boost_host.cpp" -o "$T/contact_boost_host"
"$T/contact_boost_host"
python3 "$P/tests/hid_delivery_sources.py" "$T"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" -I "$P/../PianoKeyboard" \
  -DPIANO_HID_DELIVERY_TOUCH="\"$T/piano_touch_send_native.inc\"" \
  -DPIANO_HID_DELIVERY_KEYBOARD="\"$T/piano_keyboard_send.inc\"" -DPIANO_HID_DELIVERY_KEYBOARD_MT="\"$T/piano_keyboard_send_mt.inc\"" \
  -DPIANO_HID_DELIVERY_DWC3="\"$T/piano_dwc3_hid_send.inc\"" \
  -DPIANO_HID_DELIVERY_APPLY_COVER="\"$T/piano_keyboard_apply_cover.inc\"" \
  -DPIANO_HID_DELIVERY_RELEASE_ALL="\"$T/piano_keyboard_release_all.inc\"" \
  "$P/tests/hid_delivery_host.cpp" -o "$T/hid_delivery_host"
"$T/hid_delivery_host"
