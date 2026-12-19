#!/bin/bash
# Trunk candidate 1x: Step 3.6.78 = 1w + Apps grid userland + Photo Booth destination fix (Direct) + KC-side yuv default 0 (derived from chain-landdb1w.sh)
# Usage: chain-landdb1x.sh TIP
export PATH=$HOME/scratch/zcode-runs/guard-bin:$PATH
unset GITEA_TOKEN CLAUDE_CODE_MESSAGING_TOKEN
trap 'ec=$?; echo "CHAIN1X-END rc=$ec"; exit $ec' EXIT
cd $HOME/scratch/queue-lane || exit 1
REPO=$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano
TIP=$(git -C "$REPO" rev-parse --verify "${1:?usage: chain-landdb1x.sh TIP}^{commit}") || exit 1
echo "== $(date +%T) tip $TIP"
LAND_WT=$HOME/scratch/wt-rc1b-heap \
  bash land.sh landdb1x "$TIP"
echo "CHAIN land landdb1x: $(tail -1 land-landdb1x.log) $(date +%T)"
grep -q "^LANDCHAIN PASS" land-landdb1x.log || exit 1
W=$HOME/scratch/wt-rc1b-heap; cd "$W" || exit 1
[ "$(git rev-parse HEAD)" = "$TIP" ] || { echo "CHAIN FAIL worktree not at tip"; exit 1; }
export PATH="$HOME/scratch/zcode-runs/guard-bin:/opt/homebrew/opt/llvm@23/bin:/opt/homebrew/bin:$PATH" PIANO_TEST_NO_REAL_DEVICE=1 DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer TMPDIR=$PWD/out/tmp/
P=$W/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle
TAGH=$W/out/direct-a830/mesa/src/piano-direct-a830/piano/DirectBuildTag.h
TAG=$(sed -n 's/^#define PIANO_DIRECT_BUILD_TAG "\([0-9a-f]*\)"$/\1/p' "$TAGH")
python3 - "$TAG" "$P/Contents/MacOS/libpiano_a830_direct.dylib" "$W/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib" <<'PY' || exit 1
from pathlib import Path
import re, sys
tag, *paths = sys.argv[1:]
assert re.fullmatch(r'[0-9a-f]{64}', tag), f'bad Direct build tag {tag!r}'
for name in paths:
    data = Path(name).read_bytes()
    missing = [mark for mark in ('info:', 'air:', 'render:') if (mark + tag).encode() not in data]
    assert not missing, f'{name}: stale Direct dylib; missing {missing} for current build tag {tag}'
print(f'DIRECT_BUILD_TAG {tag} embedded in bundle and bench dylibs')
PY
echo "PURE $(shasum -a 256 "$P/Contents/MacOS/NativeAdrenoMetal" | cut -c1-64)"
echo "DYLIB $(shasum -a 256 "$P/Contents/MacOS/libpiano_a830_direct.dylib" | cut -c1-64)"
rm -rf $HOME/scratch/queue-lane/ca-landdb1x
timeout 3000 bash tooling/metal/c179/direct/test-ca-desktop-host.sh "$P" out/direct-a830/arm64e $HOME/scratch/queue-lane/ca-landdb1x base surf static noblur shapes shadow blur partial selectors shape-mask swap-sync fbf-waitset > $HOME/scratch/queue-lane/ca-landdb1x.log 2>&1; rc=$?
tail -14 $HOME/scratch/queue-lane/ca-landdb1x.log | cut -c1-200
echo "CA-FULL rc=$rc $(date +%T)"
rm -rf $HOME/scratch/queue-lane/bh-landdb1x
timeout 2400 bash tooling/metal/c179/direct/test-bundle-host.sh "$P" out/direct-a830/arm64e $HOME/scratch/queue-lane/bh-landdb1x > $HOME/scratch/queue-lane/bh-landdb1x.log 2>&1; brc=$?
grep -E "stats verified|dm-3[789]|dm-91|^PASS|^FAIL" $HOME/scratch/queue-lane/bh-landdb1x.log | tail -10 | cut -c1-200
echo "BUNDLE rc=$brc"
rrc=$((rc+brc))
echo "RENDER rc=$rrc"
[ "$rrc" = 0 ] && exit 0 || exit 1
