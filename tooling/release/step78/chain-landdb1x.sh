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
# The driver project's render tests now run upstream. Check the signed pack used here.
set -e
bash tooling/pipeline/bundle.sh out/metal-unified
(cd out/metal-unified && shasum -a 256 -c SHA256SUMS)
echo "DirectMetal staging verified"
