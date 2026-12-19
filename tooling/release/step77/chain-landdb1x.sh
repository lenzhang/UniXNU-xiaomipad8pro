#!/bin/bash
# Trunk candidate landdb1x: Step 3.6.77 Metal + camera host gate.
# Default is dry. --run builds host products only; it never accesses a tablet.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: chain-landdb1x.sh [--dry-run|--run] TIP}
case "$MODE" in --dry-run|--run) ;; *) echo "usage: chain-landdb1x.sh [--dry-run|--run] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
Q=$SCRATCH/queue-lane
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
W=$SCRATCH/wt-rc1b-heap
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
for fix in 95fc7208a 74b397a38 cdd6f93b2 56fbdb15c d4e6545db; do
  git -C "$REPO" merge-base --is-ancestor "$fix" "$TIP" || { echo "CHAIN1X-END rc=1 missing $fix" >&2; exit 1; }
done
[ -f "$Q/land.sh" ] || { echo "no $Q/land.sh" >&2; exit 1; }
OUT=$Q/chain-landdb1x.out
if [ "$MODE" = --dry-run ]; then
  echo "DRY CHAIN1X tip $TIP: land.sh landdb1x; CA + bundle host tests; camera run-host default and --local-buffers; output $OUT"
  exit 0
fi
export PATH="$SCRATCH/zcode-runs/guard-bin:/opt/homebrew/opt/llvm@23/bin:/opt/homebrew/bin:$PATH"
unset GITEA_TOKEN CLAUDE_CODE_MESSAGING_TOKEN
trap 'rc=$?; echo "CHAIN1X-END rc=$rc"; exit $rc' EXIT
echo "== $(date +%T) tip $TIP"
cd "$Q"
LAND_WT="$W" bash land.sh landdb1x "$TIP"
echo "CHAIN land landdb1x: $(tail -1 land-landdb1x.log) $(date +%T)"
grep -q '^LANDCHAIN PASS' land-landdb1x.log
cd "$W"
[ "$(git rev-parse HEAD)" = "$TIP" ] && [ -z "$(git status --porcelain)" ]
export PIANO_TEST_NO_REAL_DEVICE=1 DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer TMPDIR=$PWD/out/tmp/
P=$W/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle
TAGH=$W/out/direct-a830/mesa/src/piano-direct-a830/piano/DirectBuildTag.h
TAG=$(sed -n 's/^#define PIANO_DIRECT_BUILD_TAG "\([0-9a-f]*\)"$/\1/p' "$TAGH")
python3 -I - "$TAG" "$P/Contents/MacOS/libpiano_a830_direct.dylib" "$W/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib" <<'PY'
from pathlib import Path
import re
import sys
tag, *paths = sys.argv[1:]
assert re.fullmatch(r'[0-9a-f]{64}', tag), f'bad Direct build tag {tag!r}'
for name in paths:
    data = Path(name).read_bytes()
    missing = [mark for mark in ('info:', 'air:', 'render:') if (mark + tag).encode() not in data]
    assert not missing, f'{name}: stale Direct dylib; missing {missing} for {tag}'
print(f'DIRECT_BUILD_TAG {tag} embedded in bundle and bench dylibs')
PY
echo "PURE $(shasum -a 256 "$P/Contents/MacOS/NativeAdrenoMetal" | cut -c1-64)"
echo "DYLIB $(shasum -a 256 "$P/Contents/MacOS/libpiano_a830_direct.dylib" | cut -c1-64)"
for suite in ca bh; do
  dir=$Q/$suite-landdb1x
  if [ -e "$dir" ]; then mv "$dir" "$dir.prev-$(date +%Y%m%d-%H%M%S)"; fi
done
set +e
timeout 3000 bash tooling/metal/c179/direct/test-ca-desktop-host.sh "$P" out/direct-a830/arm64e "$Q/ca-landdb1x" base surf static noblur shapes shadow blur partial selectors shape-mask swap-sync fbf-waitset > "$Q/ca-landdb1x.log" 2>&1
CA=$?
timeout 2400 bash tooling/metal/c179/direct/test-bundle-host.sh "$P" out/direct-a830/arm64e "$Q/bh-landdb1x" > "$Q/bh-landdb1x.log" 2>&1
BH=$?
bash tooling/camera/extension/tests/run-host.sh > "$Q/camera-landdb1x.log" 2>&1
C1=$?
bash tooling/camera/extension/tests/run-host.sh --local-buffers > "$Q/camera-local-landdb1x.log" 2>&1
C2=$?
python3 -I tooling/camera/extension/test-bake-sysext.py > "$Q/camera-bake-landdb1x.log" 2>&1
C3=$?
set -e
echo "CA-FULL rc=$CA BUNDLE rc=$BH CAMERA rc=$C1 CAMERA_LOCAL rc=$C2 CAMERA_BAKE rc=$C3"
RC=$((CA + BH + C1 + C2 + C3))
echo "RENDER rc=$RC"
[ "$RC" = 0 ]
