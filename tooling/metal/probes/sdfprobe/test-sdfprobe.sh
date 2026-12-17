#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test for sdfprobe: build, signature/arch/minos checks, determinism across 2 runs,
# and --compare verification for formats 63 (RG16Uint), 80 (BGRA8Unorm), and 115 (RGBA16Float).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/sdfprobe-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

bin="$tmp/sdfprobe"
"$here/build.sh" "$bin" >/dev/null

# 1. Verify arm64, min macOS 14.0, ad-hoc signature, no private entitlements.
file_out=$(file "$bin")
grep -q 'Mach-O 64-bit executable arm64' <<<"$file_out"
otool_out=$(otool -l "$bin")
lc_bv=$(grep -A3 LC_BUILD_VERSION <<<"$otool_out")
grep -q 'minos 14\.0' <<<"$lc_bv"
cs_out=$(codesign -dvv "$bin" 2>&1)
grep -q 'Signature=adhoc' <<<"$cs_out"
ent=$(codesign -d --entitlements :- "$bin" 2>/dev/null || true)
[ -z "$ent" ] || { echo "FAIL: unexpected entitlements: $ent" >&2; exit 1; }

# 2. Run twice on host Mac and verify 100% bitwise determinism across all passes + field.raw.
"$bin" "$tmp/run1" >"$tmp/run1.out"
"$bin" "$tmp/run2" >"$tmp/run2.out"
"$bin" --compare "$tmp/run1" "$tmp/run2" >"$tmp/cmp_eq.out"
grep -q 'pass=01.*EQUAL.*bitwise=yes' "$tmp/cmp_eq.out"
grep -q 'pass=02.*EQUAL.*bitwise=yes' "$tmp/cmp_eq.out"
grep -q 'pass=08.*EQUAL.*bitwise=yes' "$tmp/cmp_eq.out"
grep -q 'pass=field.*EQUAL.*bitwise=yes' "$tmp/cmp_eq.out"

# 3. Synthetic --compare tests for formats 63, 80, and 115 (tolerance + diff detection).
python3 - "$bin" "$tmp/synA" "$tmp/synB" <<'PY'
import struct, subprocess, sys
from pathlib import Path

bin_path, dirA, dirB = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
dirA.mkdir(); dirB.mkdir()

manifest = "\n".join([
    "# synthetic test",
    "pass=01 file=pass01.raw fmt=80(BGRA8Unorm) size=4x2 usage=0x5 storage=2 c1=none draws=1 pipe=p80 nonzero=1/8 first4=- sha256=0",
    "pass=02 file=pass02.raw fmt=63(RG16Uint) size=4x2 usage=0x5 storage=2 c1=none draws=1 pipe=p63 nonzero=1/8 first4=- sha256=0",
    "pass=03 file=pass03.raw fmt=115(RGBA16Float) size=4x2 usage=0x5 storage=2 c1=none draws=1 pipe=p115 nonzero=1/8 first4=- sha256=0",
]) + "\n"
(dirA / "passes.txt").write_text(manifest)
(dirB / "passes.txt").write_text(manifest)

# Case A: exact match for 80/63, within-tolerance (0.004 < 0.01) for 115
p80 = bytearray(4 * 2 * 4)
p63 = bytearray(4 * 2 * 4)
p115_a = bytearray(struct.pack("<4e", 1.0, 2.0, 3.0, 4.0) * 8)
p115_b = bytearray(struct.pack("<4e", 1.003, 2.0, 3.0, 4.0) * 8)
(dirA / "pass01.raw").write_bytes(p80); (dirB / "pass01.raw").write_bytes(p80)
(dirA / "pass02.raw").write_bytes(p63); (dirB / "pass02.raw").write_bytes(p63)
(dirA / "pass03.raw").write_bytes(p115_a); (dirB / "pass03.raw").write_bytes(p115_b)

r = subprocess.run([bin_path, "--compare", str(dirA), str(dirB)], capture_output=True, text=True)
assert r.returncode == 0, f"expected rc=0 within tol, got {r.returncode}\n{r.stdout}\n{r.stderr}"
assert "pass=03    EQUAL" in r.stdout and "bitwise=no" in r.stdout, r.stdout

# Case B: inject 1 diff in each format at known pixel coords
p80_b = bytearray(p80); p80_b[(1 * 4 + 2) * 4 + 0] = 77   # (2,1)
p63_b = bytearray(p63); struct.pack_into("<HH", p63_b, (0 * 4 + 3) * 4, 123, 456)  # (3,0)
p115_c = bytearray(p115_a); struct.pack_into("<4e", p115_c, (1 * 4 + 1) * 8, 1.5, 2.0, 3.0, 4.0)  # (1,1)
(dirB / "pass01.raw").write_bytes(p80_b)
(dirB / "pass02.raw").write_bytes(p63_b)
(dirB / "pass03.raw").write_bytes(p115_c)

r = subprocess.run([bin_path, "--compare", str(dirA), str(dirB)], capture_output=True, text=True)
assert r.returncode == 1, f"expected rc=1 on diffs, got {r.returncode}"
assert "pass=01    DIFF" in r.stdout and "diff_pixels=1/8" in r.stdout and "first=(2,1)" in r.stdout, r.stdout
assert "pass=02    DIFF" in r.stdout and "diff_pixels=1/8" in r.stdout and "first=(3,0)" in r.stdout and "B=(123,456)" in r.stdout, r.stdout
assert "pass=03    DIFF" in r.stdout and "diff_pixels=1/8" in r.stdout and "first=(1,1)" in r.stdout, r.stdout
print("synthetic --compare checks OK")
PY

echo "PASS: sdfprobe build, determinism, and --compare tests passed"
