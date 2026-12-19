#!/bin/bash
# rekit77.sh TIP: Step 3.6.77 = display batch 1x over pad1's installed Step 3.6.76: its own audited beta1 KC kit
# (KC map 77 -> 77, one-lane mode; KC77_KIT or the default staging path), new Pure + Direct Metal userland, the tip's
# userland units, and the B-TC camera package when CAMERA77_PACKAGE + CAMERA77_LAYER are exported (passed to the make).
# Derived from rc1/rekit76.sh as of 2026-12-19 14:28.
# Waits for CHAIN1X-END in queue-lane/chain-landdb1x.out, rebuilds the producer at TIP, proves the current
# PIANO_DIRECT_BUILD_TAG is embedded in both Direct dylibs, requires the land build's Pure and Direct hashes,
# registers Step 3.6.77 after 76 in wt-s36p55 via register77.py, and seals the pad1 kit via wt-s36p77-make.sh.
# Userland (2026-12-19): the kit's userland units come from the tip (wt-s36p77-make.sh steps 2a/3a/3b), and the sealed kit
# must PASS rc1/check-kit-trunk-userland.py against it (hard gate, rc=8). The userland tip is T; when
# $HOME/scratch/rc1/userland77.tip names a commit that contains T and differs from it only under tooling/userland,
# tooling/regress, tooling/release, docs or configs/userland.toml, that commit's userland is staged instead.
# End: $HOME/scratch/rc1/rekit77.end ("REKIT77-END ... rc=0 T=<sha9> PURE <sha256> DYLIB <sha256> UL=<sha9>")
set -u; export PATH=/opt/homebrew/bin:$HOME/bin:$PATH; unset GITEA_TOKEN CLAUDE_CODE_MESSAGING_TOKEN
REPO=$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano
TIP_ARG=${1:?usage: rekit77.sh TIP}
E=$HOME/scratch/rc1/rekit77.end; rm -f "$E"
end() { echo "REKIT77-END $(date '+%F %T') $*" > "$E"; echo "$*"; exit 0; }
T=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}" 2>/dev/null) || end "rc=1 bad tip $TIP_ARG"
C=$HOME/scratch/queue-lane/chain-landdb1x.out
until grep -q CHAIN1X-END "$C" 2>/dev/null; do sleep 15; done
grep -q '^RENDER rc=0$' "$C" || end "rc=1 the 1x chain did not pass"
grep -q "tip $T" "$C" || end "rc=1 the 1x chain ran on another tip (expected $T)"
WP=$(sed -n 's/^PURE //p' "$C" | tail -1)
WD=$(sed -n 's/^DYLIB //p' "$C" | tail -1)
[ ${#WP} = 64 ] && [ ${#WD} = 64 ] || end "rc=1 no land hashes in $C"
B=$HOME/scratch/nam-s37; NW=$HOME/scratch/wt-nam-s37; R=$HOME/scratch/wt-s36p55
git -C "$NW" status --porcelain | grep -q . && end "rc=1 wt-nam-s37 dirty"
git -C "$NW" fetch -q "$REPO" "$T" 2>/dev/null || true
git -C "$NW" checkout -q --detach "$T" || end "rc=1 checkout $T"
[ -f "$B/build.out" ] && cp "$B/build.out" "$B/build.out.prev-$(date +%H%M%S)"
EXPECT_HEAD=$T bash "$B/build.sh" > "$B/build.out" 2>&1
grep -q "^PRECHECK PASS" "$B/build.out" && grep -q "BUILD OK" "$B/build.out" && grep -q "HEAD $T" "$B/build.out" || end "rc=2 build: $(tail -3 "$B/build.out" | tr '\n' ' ' | cut -c1-200)"
BUNDLE=$NW/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle
codesign --verify --deep --strict "$BUNDLE" || end "rc=3 codesign"
PB=$BUNDLE/Contents/MacOS
BENCH=$NW/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib
TAGH=$NW/out/direct-a830/mesa/src/piano-direct-a830/piano/DirectBuildTag.h
TAG=$(sed -n 's/^#define PIANO_DIRECT_BUILD_TAG "\([0-9a-f]*\)"$/\1/p' "$TAGH")
python3 - "$TAG" "$PB/libpiano_a830_direct.dylib" "$BENCH" <<'PY' || end "rc=5 Direct dylib was not rebuilt from $T"
from pathlib import Path
import re, sys
tag, *paths = sys.argv[1:]
assert re.fullmatch(r'[0-9a-f]{64}', tag), f'bad Direct build tag {tag!r}'
for name in paths:
    data = Path(name).read_bytes()
    missing = [mark for mark in ('info:', 'air:', 'render:') if (mark + tag).encode() not in data]
    assert not missing, f'{name}: missing {missing} for build tag {tag}'
print(f'Direct build tag {tag} verified in bundle and bench dylibs')
PY
P=$(shasum -a 256 "$PB/NativeAdrenoMetal" | cut -d' ' -f1)
Y=$(shasum -a 256 "$PB/libpiano_a830_direct.dylib" | cut -d' ' -f1)
[ "$P" = "$WP" ] && [ "$Y" = "$WD" ] || end "rc=4 producer ${P:0:8}/${Y:0:8} is not the land build ${WP:0:8}/${WD:0:8}"
SUM76=$(sed -n 's/^EXPECTED_STAGE_SUM=//p' $HOME/scratch/run-pad1-s36p76-install.sh)
[ ${#SUM76} = 64 ] || end "rc=6 no S36p76 stage sum"
python3 $HOME/scratch/rc1/register77.py "$SUM76" "${T:0:9}" --repo "$R" --apply > $HOME/scratch/rc1/register77.out 2>&1 \
  || end "rc=6 register77: $(tail -3 $HOME/scratch/rc1/register77.out | tr '\n' ' ' | cut -c1-200)"
# The userland tip is read here, after the producer build, so it can still be set or removed while the build runs.
UT=$T; UF=$HOME/scratch/rc1/userland77.tip
if [ -s "$UF" ]; then
  UT=$(git -C "$REPO" rev-parse --verify "$(head -1 "$UF" | tr -d '[:space:]')^{commit}" 2>/dev/null) || end "rc=1 bad userland tip in $UF"
  git -C "$REPO" merge-base --is-ancestor "$T" "$UT" || end "rc=1 userland tip ${UT:0:9} does not contain the tip ${T:0:9}"
  BAD=$(git -C "$REPO" diff --name-only "$T" "$UT" | grep -vE '^(tooling/(userland|regress|release)/|docs/|configs/userland\.toml$)' | head -3 | tr '\n' ' ')
  [ -z "$BAD" ] || end "rc=1 userland tip ${UT:0:9} changes more than userland: $BAD"
fi
RELS=77 PADS=pad1 USERLAND_TIP=$UT bash $HOME/scratch/wt-s36p77-make.sh "$T" "display batch 1x ${T:0:9}" > $HOME/scratch/s36p77-make.out 2>&1
grep -q 'rc=0' $HOME/scratch/s36p77-make.end 2>/dev/null || end "rc=7 kit: $(cat $HOME/scratch/s36p77-make.end 2>/dev/null) $(grep -E '^FAIL|^kit-userland: FAIL' $HOME/scratch/s36p77-make.out | tail -1 | cut -c1-160)"
# Hard gate: the sealed kit carries the tip's userland (every copied file by sha256, every default-on unit by its rows).
python3 $HOME/scratch/rc1/check-kit-trunk-userland.py "$R/out/step36p77-pad1" --tip "$UT" --repo "$REPO" > $HOME/scratch/rc1/rekit77-userland.out 2>&1 \
  || end "rc=8 kit userland is not the tip's (${UT:0:9}): $(tail -1 $HOME/scratch/rc1/rekit77-userland.out | cut -c1-200); see rc1/rekit77-userland.out"
end "rc=0 T=${T:0:9} PURE $P DYLIB $Y UL=${UT:0:9}"
