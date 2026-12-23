#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0177 (piano-waits/piano_waits_core.h: the pure part of piano_print_waits, the USB console's "waits"): the C
# cases plain and with ASan and UBSan; the patch's copies of the core header and of the KPI header (package/include/PianoWaits.h)
# byte for byte; the reference table in the patch's piano_waits.c names the lines its functions are on.
#   test-piano-waits.sh [--sample]    --sample also prints the modelled stall's lines
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-waits.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-waits
P=("$D"/patches/k27/0177-*.patch)
FLAGS=(-std=c11 -Wall -Wextra -Werror)
"${CC:-cc}" "${FLAGS[@]}" -O2 "$S/test_piano_waits.c" -o "$T/plain"
"${CC:-cc}" "${FLAGS[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$S/test_piano_waits.c" -o "$T/san"
"$T/plain" ${1:+"$1"}
"$T/san" > "$T/san.log" 2>&1 || { cat "$T/san.log"; exit 1; }
echo "sanitized (address, undefined): $(tail -1 "$T/san.log")"
python3 "$D/tooling/k27/check-policy-header.py" osfmk/arm64/piano_waits_core.h "$S/piano_waits_core.h" "${P[@]}"
python3 "$D/tooling/k27/check-policy-header.py" osfmk/arm64/piano_waits.h "$D/package/include/PianoWaits.h" "${P[@]}"
python3 - "${P[@]}" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
body = text.split('+++ b/osfmk/arm64/piano_waits.c\n', 1)[1].split('\ndiff --git', 1)[0]
lines = [l[1:] for l in body.split('\n')[1:] if l.startswith('+')]
defs = {}
for n, l in enumerate(lines, 1):
    m = re.match(r'(pw_\w+|piano_print_waits)\(', l)
    if m:
        defs.setdefault(m.group(1), n)
cited = re.findall(r'\b(pw_\w+):(\d+)\b', '\n'.join(lines[:40]))
bad = [f'{f}:{n} (defined at {defs.get(f)})' for f, n in cited if defs.get(f) != int(n)]
if not cited or bad:
    raise SystemExit('piano_waits.c reference table: ' + (', '.join(bad) or 'no rows'))
print(f'piano_waits.c reference table: {len(cited)} rows name the lines of their functions')
PY
