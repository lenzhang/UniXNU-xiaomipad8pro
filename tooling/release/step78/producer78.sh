#!/bin/bash
# One foreground host producer for Step 3.6.78. Default: dry run.
# --build runs host builds/signing only; RAM proof and install remain separate.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: producer78.sh [--dry-run|--build] TIP}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: producer78.sh [--dry-run|--build] TIP" >&2; exit 64;; esac
HERE=$(cd "$(dirname "$0")" && pwd -P)
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
R=${RELEASE78_WT:-$SCRATCH/wt-s36p55}
NW=${PRODUCER78_WT:-$SCRATCH/wt-nam-s37}
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
END=$SCRATCH/producer78.end
if [ "$MODE" = --dry-run ]; then
  echo "DRY PRODUCER78 TIP=$TIP: landdb1x -> KC78 -> Metal -> camera -> register -> make/seal -> verify -> RAM image"
  echo "DRY: no RAM boot or install; camera approval and full-seed inputs are required only for --build"
  exit 0
fi
: "${PIANO_CAMERA_APPROVAL:?set the genuine B-TC approval capture before --build}"
: "${PIANO_FULL_SEED:?set a full sparse seed matching Step 77 pad1 geometry before --build}"
[ -f "$PIANO_FULL_SEED" ] || { echo "PRODUCER78 full seed not found" >&2; exit 1; }
[ "${RAM78_MODE:-}" = installed-store ] || { echo "PRODUCER78 requires the lead's explicit RAM78_MODE=installed-store decision" >&2; exit 1; }
[ -f "$R/out/step36p77-pad1/manifest.json" ] || { echo "PRODUCER78 needs the sealed Step 77 kit" >&2; exit 1; }
[ -z "$(git -C "$R" status --porcelain)" ] || { echo "PRODUCER78 release tree dirty" >&2; exit 1; }
rm -f "$END"
trap 'rc=$?; if [ ! -f "$END" ]; then printf "%s\n" "PRODUCER78-END rc=$rc failed line $LINENO" > "$END"; fi' EXIT
bash "$HERE/chain-landdb1x.sh" --run "$TIP" > "$SCRATCH/queue-lane/chain-landdb1x.out" 2>&1
grep -q '^RENDER rc=0$' "$SCRATCH/queue-lane/chain-landdb1x.out"
grep -q "tip $TIP" "$SCRATCH/queue-lane/chain-landdb1x.out"
bash "$HERE/build-kc78.sh" --build "$TIP"
[ -z "$(git -C "$NW" status --porcelain)" ] || { echo "PRODUCER78 producer tree dirty" >&2; exit 1; }
git -C "$NW" fetch -q "$REPO" "$TIP"
git -C "$NW" checkout -q --detach "$TIP"
B=$SCRATCH/nam-s37
EXPECT_HEAD=$TIP bash "$B/build.sh" > "$B/build.out" 2>&1
grep -q '^PRECHECK PASS' "$B/build.out" && grep -q 'BUILD OK' "$B/build.out" && grep -q "HEAD $TIP" "$B/build.out"
PB=$NW/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle/Contents/MacOS
PURE=$(shasum -a 256 "$PB/NativeAdrenoMetal" | cut -d' ' -f1)
DYL=$(shasum -a 256 "$PB/libpiano_a830_direct.dylib" | cut -d' ' -f1)
WP=$(sed -n 's/^PURE //p' "$SCRATCH/queue-lane/chain-landdb1x.out" | tail -1)
WD=$(sed -n 's/^DYLIB //p' "$SCRATCH/queue-lane/chain-landdb1x.out" | tail -1)
[ "$PURE" = "$WP" ] && [ "$DYL" = "$WD" ] || { echo "PRODUCER78 Metal hashes differ between land and producer builds" >&2; exit 1; }
bash "$HERE/package-camera78.sh" --build "$TIP"
SUM77=$(sed -n 's/^EXPECTED_STAGE_SUM=//p' "$SCRATCH/run-pad1-s36p77-install.sh")
[ ${#SUM77} = 64 ] || { echo "PRODUCER78 cannot read the Step 77 staging sum" >&2; exit 1; }
python3 -I "$HERE/register78.py" "$SUM77" "${TIP:0:9}" --repo "$R"
bash "$HERE/wt-s36p78-make.sh" --build "$TIP" "video-camera KC ${TIP:0:9}"
python3 -I "$HERE/verify78.py" "$TIP" --source-repo "$REPO" --repo "$R" --source-tree "$NW"
bash "$HERE/build-ram78.sh" --build "$TIP"
RAM_RECORD=${RAM78_OUT:-/Volumes/extssd2tb/scratch/s36p78-staging/ram-pad1}/ram-record.json
python3 -I "$HERE/verify78.py" "$TIP" --source-repo "$REPO" --repo "$R" --source-tree "$NW" --ram-record "$RAM_RECORD"
printf '%s\n' "PRODUCER78-END $(date '+%F %T') rc=0 TIP=$TIP PURE=$PURE DIRECT=$DYL RAM=$RAM_RECORD" > "$END"
echo "PRODUCER78 READY: run the mandatory RAM proof before the generated installer"
