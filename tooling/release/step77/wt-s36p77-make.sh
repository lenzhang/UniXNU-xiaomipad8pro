#!/bin/bash
# Assemble and seal Step 3.6.77 pad1: new KC + Step 76 userland + camera package.
# Default is dry. --build is host-only; it does not run the generated installer.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: wt-s36p77-make.sh [--dry-run|--build] TIP [WHAT]}
WHAT=${3:-video-camera KC and built-in camera}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: wt-s36p77-make.sh [--dry-run|--build] TIP [WHAT]" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
NW=${PRODUCER77_WT:-$SCRATCH/wt-nam-s37}
B=$SCRATCH/nam-s37
R=${RELEASE77_WT:-$SCRATCH/wt-s36p55}
HERE=$(cd "$(dirname "$0")" && pwd -P)
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
KCD=/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77
PACKAGE=$R/out/camera-s36p77-package
FULL_SEED=${PIANO_FULL_SEED:-}
END=$SCRATCH/s36p77-make.end
if [ "$MODE" = --dry-run ]; then
  echo "DRY MAKE77 TIP=$TIP release=$R producer=$NW KC=$KCD package=$PACKAGE full-seed=${FULL_SEED:-<required PIANO_FULL_SEED>}"
  echo "DRY: stage Step 76 userland, camera-layer77, seed-from-live77, compose/derive, seal; no install"
  exit 0
fi
: "${PIANO_CAMERA_APPROVAL:?set the genuine B-TC approval capture directory}"
[ -n "$FULL_SEED" ] && [ -d "$PIANO_CAMERA_APPROVAL" ] && [ -f "$FULL_SEED" ] && [ -f "$PACKAGE/cdhashes.json" ] || { echo "MAKE77 missing camera/seed inputs (PIANO_FULL_SEED is required)" >&2; exit 1; }
[ -f "$R/out/step36p76-pad1/manifest.json" ] || { echo "MAKE77 requires the sealed Step 76 kit" >&2; exit 1; }
[ "$(git -C "$NW" rev-parse HEAD)" = "$TIP" ] && [ -z "$(git -C "$NW" status --porcelain)" ] || { echo "MAKE77 producer is not clean at TIP" >&2; exit 1; }
grep -q '^PRECHECK PASS' "$B/build.out" && grep -q 'BUILD OK' "$B/build.out" && grep -q "HEAD $TIP" "$B/build.out"
python3 -I - "$KCD" "$TIP" "$PACKAGE" <<'PY'
import json
from pathlib import Path
import sys
kcd, tip, package = Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3])
p = json.loads((kcd / 'kc-provenance.json').read_text())
assert p['release'] == 'Step 3.6.77' and p['source_commit'] == tip
assert p['lane_mode'] == 'one-lane' and p['lanes']['beta1']['audit']['result'] == 'PASS'
c = json.loads((package / 'cdhashes.json').read_text())
assert c['source_commit'] == tip and len(c['executables']) == 3
print('MAKE77 inputs PASS', p['lanes']['beta1']['kc']['sha256'])
PY
(cd "$KCD" && shasum -a 256 -c SHA256SUMS >/dev/null)
PB=$NW/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle
BENCH_DIR=$NW/out/direct-a830/stage-arm64e
codesign --verify --deep --strict "$PB"
PURE=$(shasum -a 256 "$PB/Contents/MacOS/NativeAdrenoMetal" | cut -d' ' -f1)
DYL=$(shasum -a 256 "$PB/Contents/MacOS/libpiano_a830_direct.dylib" | cut -d' ' -f1)
BENCH=$(shasum -a 256 "$BENCH_DIR/libpiano_a830_direct.dylib" | cut -d' ' -f1)
M=/Volumes/extssd2tb/scratch/s36p77-staging/direct-metal-s36p77
[ ! -e "$M" ] || mv "$M" "$M.prev-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$M/pure-direct" "$M/piano-direct-metal"
cp -Rp "$PB" "$M/pure-direct/"
cp -p "$PB/Contents/MacOS/libpiano_a830_direct.dylib" "$M/libpiano_a830_direct.dylib"
cp -p "$BENCH_DIR"/* "$M/piano-direct-metal/"
rm -f "$M/piano-direct-metal/SHA256SUMS"
(cd "$M/piano-direct-metal" && shasum -a 256 * > SHA256SUMS)
(cd "$M" && find . -type f ! -name SHA256SUMS ! -path './piano-direct-metal/SHA256SUMS' | sed 's|^\./||' | sort | xargs shasum -a 256 > SHA256SUMS)
(cd "$M" && shasum -a 256 -c SHA256SUMS >/dev/null)
cd "$R"
[ -z "$(git status --porcelain)" ]
git cat-file -e "$TIP^{commit}" 2>/dev/null || git fetch -q "$REPO" "$TIP"
python3 -I - "$TIP" "$PURE" "$DYL" <<'PY'
from pathlib import Path
import os
import re
import sys
tip, pure, dyl = sys.argv[1:]
p = Path('tooling/release/stage-step36p16.py')
s = p.read_text()
for pattern, replacement in ((r"^DIRECT_SOURCE_77 = '[0-9a-fA-Z]+'", f"DIRECT_SOURCE_77 = '{tip}'"),
    (r"^UNIFIED_EXECUTABLES\[77\] = \{'pure-direct': '[0-9a-fA-Z]+'\}", f"UNIFIED_EXECUTABLES[77] = {{'pure-direct': '{pure}'}}"),
    (r"^DIRECT_DYLIBS\[77\] = '[0-9a-fA-Z]+'", f"DIRECT_DYLIBS[77] = '{dyl}'")):
    s, n = re.subn(pattern, replacement, s, flags=re.M)
    assert n == 1, pattern
tmp = p.with_name(p.name + '.new'); tmp.write_text(s); os.replace(tmp, p)
PY
for test in test-compose-esp-firmware.py test-derive-step36p16-installers.py test-stage-step36p16-fresh.py; do
  PIANO_TEST_NO_REAL_DEVICE=1 python3 "tooling/release/$test" > "$SCRATCH/s77-$test.log" 2>&1
  echo "MAKE77 ok $test"
done
git add -A tooling/release
python3 scripts/ci/privacy-scan.py --staged
git diff --cached --quiet || git commit -q -m "release: Step 3.6.77 (video-camera KC; new beta1 KC and camera layer)" -m "Producer $TIP ($WHAT): Pure ${PURE:0:8}, Direct ${DYL:0:8}" -m "Co-Authored-By: Claude Code <noreply@anthropic.com>"
O=$R/out/step36p76-pad1
K=$R/out/step36p77-pad1
[ ! -e "$K" ] || mv "$K" "$K.prev-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$K/logs" "$K/tmp" "$SCRATCH/s77pad1-wrap"
cp -p "$SCRATCH/s46ul-wrap/run-pad1-s36p15-install.sh" "$SCRATCH/s77pad1-wrap/"
for f in run-stage.sh stage-args.sh piano-rotated-rebuild-check.py run-compose.sh; do cp -p "$O/logs/$f" "$K/logs/"; done
cp -p "$O/logs/seal-s36p76-pad1.py" "$K/logs/seal-s36p77-pad1.py"
python3 -I "$HERE/rename77.py" pad1 "$K" "$TIP" "$PURE" "$DYL" "$BENCH" "$WHAT" 75 76 77 "${TIP:0:9}"
SELECTOR=${SELECTOR_PAD1:-$REPO/out/selector-v2-pad1-1213/boot-piano-selector-v2-pad1-1213-signed.img}
python3 -I - "$K/logs/run-compose.sh" "$SELECTOR" <<'PY'
from pathlib import Path
import re
import sys
p = Path(sys.argv[1]); s = p.read_text()
s, n = re.subn(r'--selector-v2 pad1=\S+', '--selector-v2 pad1=' + sys.argv[2], s)
assert n == 1
p.with_name(p.name + '.new').write_text(s); (p.parent / (p.name + '.new')).replace(p)
PY
DEVELOPER_DIR=/Library/Developer/CommandLineTools PIANO_TEST_NO_REAL_DEVICE=1 python3 "$K/logs/piano-rotated-rebuild-check.py" > "$K/logs/piano-rotated-rebuild-check.log" 2>&1
sed -n 's/^REASON piano-rotated=//p' "$K/logs/piano-rotated-rebuild-check.log" > "$K/logs/rotated-reason.txt"
[ -s "$K/logs/rotated-reason.txt" ]
(source "$K/logs/stage-args.sh" && bash "$K/logs/run-stage.sh" "${ARGS[@]}")
python3 -I "$HERE/camera-layer77.py" "$TIP" --source-repo "$REPO" --repo "$R" --source-tree "$NW" --kit "$K" --package "$PACKAGE" --apply > "$K/logs/camera-layer.log" 2>&1
python3 -I "$HERE/seed-from-live77.py" "$TIP" --source-repo "$REPO" --repo "$R" --source-tree "$NW" --kit "$K" --base-seed "$FULL_SEED" --camera-approval "$PIANO_CAMERA_APPROVAL" --apply > "$K/logs/seed.log" 2>&1
bash "$K/logs/run-compose.sh"
python3 "$K/logs/seal-s36p77-pad1.py"
cp "$K/scripts/run-pad1-s36p77-install.sh" "$SCRATCH/run-pad1-s36p77-install.sh"
python3 "$SCRATCH/s36p36-checks/tools/patch-wrapper.py" pad1 "$SCRATCH/run-pad1-s36p77-install.sh"
printf '%s\n' "S36P77-MAKE-END $(date '+%F %T') rc=0 producer $TIP Pure $PURE Direct $DYL kit $K" > "$END"
echo "MAKE77 DONE $K"
