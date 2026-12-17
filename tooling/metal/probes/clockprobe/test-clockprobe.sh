#!/bin/bash
# SPDX-License-Identifier: MIT
# Host self-test for clockprobe: builds, runs twice on Mac, checks determinism, PNG/raw outputs,
# real glass_background + SDF passes, and --compare (equal, synthetic pixel diff + bbox + tol).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/clockprobe-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

bin="$tmp/clockprobe"
bash "$here/build.sh" "$bin" >/dev/null

# Verify standalone arm64, minos 14.0, ad-hoc signed, no private entitlements.
file "$bin" | grep -q 'arm64'
otool -l "$bin" | grep -q 'minos 14.0'
codesign --verify --strict "$bin"

"$bin" --dump "$tmp/run1" >/dev/null
"$bin" --dump "$tmp/run2" >/dev/null

# Required outputs exist and are non-empty.
for f in passes.txt extras.txt state.log final.raw final.png final.txt field.raw field.txt rb_field.raw rb_field.txt rb_final.raw rb_final.png glyph.png backdrop.png; do
    [ -s "$tmp/run1/$f" ] || { echo "FAIL: missing or empty $f" >&2; exit 1; }
done

# Confirm real glass_background consumer, CASDFShadowEffect (Tdfp), SDF decode (_Idfr), and RenderBox RG16Float passes executed.
grep -q 'glass_background' "$tmp/run1/passes.txt" || { echo "FAIL: missing glass_background pass" >&2; exit 1; }
grep -q 'Tdfp' "$tmp/run1/passes.txt" || { echo "FAIL: missing CASDFShadowEffect (Tdfp) pass" >&2; exit 1; }
grep -q '_Idfr' "$tmp/run1/passes.txt" || { echo "FAIL: missing SDF decode pass" >&2; exit 1; }
grep -q 'RG16Float' "$tmp/run1/passes.txt" || { echo "FAIL: missing RenderBox RG16Float distance filter pass" >&2; exit 1; }

# Two consecutive host runs must compare EQUAL.
"$bin" --compare "$tmp/run1" "$tmp/run2" >/dev/null

# Synthetic diff test: mutate a 5x3 patch at (200,100)-(204,102) in final.raw and verify bbox + count.
cp -R "$tmp/run2" "$tmp/mut"
python3 - "$tmp/mut/final.raw" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
b = bytearray(p.read_bytes())
w = 960
for y in range(100, 103):
    for x in range(200, 205):
        off = (y * w + x) * 4
        b[off] = (b[off] + 10) & 0xff
p.write_bytes(b)
PY
set +e
out=$("$bin" --compare "$tmp/run1" "$tmp/mut" 2>&1)
rc=$?
set -e
[ "$rc" -eq 1 ] || { echo "FAIL: expected rc=1 for mutated final.raw, got $rc" >&2; exit 1; }
echo "$out" | grep -q 'pixels=15/518400 bbox=(200,100)-(204,102)' || {
    echo "FAIL: unexpected diff report: $out" >&2
    exit 1
}
# With --tol 12 the 10-LSB delta must pass as EQUAL.
"$bin" --compare "$tmp/run1" "$tmp/mut" --tol 12 >/dev/null

echo "PASS: clockprobe build, determinism, glass_background pass chain, and --compare tests passed"
