#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0175 (piano-panic-record/piano_panic_record.h: what a panic leaves in the retained RAM and how the next boot
# reads it): the C cases plain and with ASan and UBSan, the two CPUs with TSan, and the patch's copy of the header.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-panic-record.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-panic-record
FLAGS=(-std=c11 -Wall -Wextra -Werror)
"${CC:-cc}" "${FLAGS[@]}" -O2 "$S/test_piano_panic_record.c" -o "$T/plain"
"${CC:-cc}" "${FLAGS[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$S/test_piano_panic_record.c" -o "$T/san"
"${CC:-cc}" "${FLAGS[@]}" -O1 -g -fsanitize=thread "$S/test_piano_panic_record.c" -o "$T/tsan"
"$T/plain" > "$T/plain.log" & plain=$!
"$T/san" > "$T/san.log" 2>&1 & san=$!
"$T/tsan" --two-cpus > "$T/tsan.log" 2>&1 & tsan=$!
rc=0
wait "$plain" || rc=1
wait "$san" || rc=1
wait "$tsan" || rc=1
cat "$T/plain.log"
tail -1 "$T/san.log"
tail -1 "$T/tsan.log"
[ "$rc" = 0 ] || { cat "$T/san.log" "$T/tsan.log"; exit 1; }
python3 "$D/tooling/k27/check-policy-header.py" osfmk/console/piano_panic_record.h "$S/piano_panic_record.h" "$D"/patches/k27/0175-*.patch
