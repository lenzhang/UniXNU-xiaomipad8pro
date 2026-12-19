#!/bin/bash
# wt-s36p77-make.sh T 'what': Step 3.6.77 = display batch 1x over pad1's installed Step 3.6.76:
#   its OWN audited beta1 KC kit (KC map 77 -> 77, one-lane mode: kPianoDpuYuvDefault 0, kernel 1140cdb5 reused),
#   new Pure + Direct Metal userland (Photo Booth destination fix), the tip's userland units (Apps grid), and, when
#   CAMERA77_PACKAGE names a verified B-TC package built at T, the re-signed camera apps (camera-layer77.py).
# Derived from wt-s36p76-make.sh as of 2026-12-19 14:25 (uses wt-s36p55/out/step36p76-pad1 as the sealed template kit).
#   1 producer: wt-nam-s37 at T (BUILD OK + PRECHECK PASS), staged into /Volumes/extssd2tb/scratch/s36p77-staging/direct-metal-s36p77
#   2 wt-s36p55 (Step 3.6.77 registered by rc1/register77.py): pin DIRECT_SOURCE_77 / UNIFIED_EXECUTABLES[77] / DIRECT_DYLIBS[77],
#     run the 3 release tests + privacy scan, commit
#   3 pad1 kit over installed Step 3.6.76 (--predecessor-step 76 --step76): rename77.py, rotated proof, stage, [camera layer],
#     compose + derive, seal, wrapper -> $HOME/scratch/run-pad1-s36p77-install.sh (patched by patch-wrapper.py).
# KC kit: KC77_KIT (default /Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77). Its source commit must have the
#   same KC inputs as T (package, patches, configs, tooling/k27, tooling/k273, firmware: git diff empty), else rebuild the KC.
# CAMERA77_LAYER=/path/to/camera-layer77.py + CAMERA77_PACKAGE=/path/to/package: both or neither (CAMERA77_SOURCE_WT: a tree at T, default the producer).
# Userland from the tip (2026-12-19, RCA-appsgrid-icons-3.md: the 74 and 75 kits carried the release tree's userland, so the
# trunk's piano-boot-quiet and the new unit piano-iconcache-sync never reached the tablet):
#   2a rc1/kit-userland.py patch-stager (the stager learns --add-unit) and sync (the ready units' sources and
#      configs/userland.toml of UT into wt-s36p55, committed with the release commit). UT = USERLAND_TIP, default T.
#   3a rc1/kit-userland.py plan: units whose installed bytes are not UT's are rebuilt, default-on units the installed kit
#      lacks are added (one ARGS+= line in the kit's stage-args.sh).
#   3b hard gate before compose and seal: rc1/check-kit-trunk-userland.py KIT --tip UT must PASS (logs/userland-tip-check.log).
# End: $HOME/scratch/s36p77-make.end
set -euo pipefail
REPO=$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano
T=$(git -C "$REPO" rev-parse --verify "${1:?commit}^{commit}"); WHAT=${2:?what}
B=$HOME/scratch/nam-s37; NW=$HOME/scratch/wt-nam-s37; W=$NW/out; R=$HOME/scratch/wt-s36p55
END=$HOME/scratch/s36p77-make.end; rm -f "$END"
UT=$(git -C "$REPO" rev-parse --verify "${USERLAND_TIP:-$T}^{commit}"); UL=$HOME/scratch/rc1/kit-userland.py; CK=$HOME/scratch/rc1/check-kit-trunk-userland.py
trap 'rc=$?; [ -f "$END" ] || echo "S36P77-MAKE-END $(date "+%F %T") rc=$rc FAILED at line $LINENO" > "$END"' EXIT
RELS=${RELS:-77}
kcd() { case $1 in 57|59|60|61|62|63|64) echo /Volumes/extssd2tb/scratch/s36p54-staging/audited-kcs-s36p54;; 58) echo /Volumes/extssd2tb/scratch/s36p56-staging/audited-kcs-s36p56;; 65|66|67|68|69|70|71|72|73|74|75|76) echo /Volumes/extssd2tb/scratch/s36p65-staging/audited-kcs-s36p65;; 77) echo "${KC77_KIT:-/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77}";; esac; }
kcrel() { case $1 in 57|59|60|61|62|63|64) echo 'Step 3.6.54';; 58) echo 'Step 3.6.56';; 65|66|67|68|69|70|71|72|73|74|75|76) echo 'Step 3.6.65';; 77) echo 'Step 3.6.77';; esac; }
for REL in $RELS; do
  KCD=$(kcd "$REL")
  python3 -c "import json,sys;d=json.load(open(sys.argv[1]));assert d['release']==sys.argv[2],d['release'];assert d['lanes']['beta1']['audit']['result']=='PASS',d['lanes']['beta1']['audit'];print(d['source_commit'])" "$KCD/kc-provenance.json" "$(kcrel "$REL")" > "/tmp/s$REL-kc9" || { echo "KC batch $KCD is not audited PASS $(kcrel "$REL")"; exit 1; }
  (cd "$KCD" && shasum -a 256 -c SHA256SUMS >/dev/null) || { echo "KC batch $KCD SHA256SUMS mismatch"; exit 1; }
  # The KC kit may come from another commit only when every KC input is identical to T's (lead 2026-12-19).
  KCSRC=$(cat "/tmp/s$REL-kc9")
  git -C "$REPO" diff --quiet "$KCSRC" "$T" -- package patches configs tooling/k27 tooling/k273 firmware || { echo "KC kit $KCD was built from $KCSRC, whose KC inputs differ from $T: rebuild the KC"; exit 1; }
  echo "== REL $REL KCs $KCD kc_source $(cut -c1-9 "/tmp/s$REL-kc9") (KC inputs identical to ${T:0:9})"
done
SELECTOR_PAD1=${SELECTOR_PAD1:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano/out/selector-v2-pad1-1213/boot-piano-selector-v2-pad1-1213-signed.img}
echo "== $(date +%T) S36p77 producer ${T:0:9} ($WHAT) RELS=$RELS PADS=${PADS:-pad1} pad1 selector $(basename "$SELECTOR_PAD1")"
[ "$(git -C "$NW" rev-parse HEAD)" = "$T" ] && test -z "$(git -C "$NW" status --porcelain)" || { echo "wt-nam-s37 is not clean at $T"; exit 1; }
grep -q "^PRECHECK PASS" "$B/build.out" && grep -q "BUILD OK" "$B/build.out" && grep -q "HEAD $T" "$B/build.out" || { echo "build.out is not BUILD OK + PRECHECK PASS at $T"; exit 1; }
PB=$W/metal-unified/pure-direct/NativeAdrenoMetal.bundle
BENCH_DIR=$W/direct-a830/stage-arm64e
codesign --verify --deep --strict "$PB" || { echo "producer codesign failed"; exit 1; }
TAGH=$W/direct-a830/mesa/src/piano-direct-a830/piano/DirectBuildTag.h
TAG=$(sed -n 's/^#define PIANO_DIRECT_BUILD_TAG "\([0-9a-f]*\)"$/\1/p' "$TAGH")
python3 - "$TAG" "$PB/Contents/MacOS/libpiano_a830_direct.dylib" "$BENCH_DIR/libpiano_a830_direct.dylib" <<'PY' || { echo "FAIL: Direct dylib was not rebuilt from $T"; exit 1; }
from pathlib import Path
import re, sys
tag, *paths = sys.argv[1:]
assert re.fullmatch(r'[0-9a-f]{64}', tag), f'bad Direct build tag {tag!r}'
for name in paths:
    data = Path(name).read_bytes()
    missing = [mark for mark in ('info:', 'air:', 'render:') if (mark + tag).encode() not in data]
    assert not missing, f'{name}: stale Direct dylib; missing {missing} for current build tag {tag}'
print(f'Direct build tag {tag} verified in bundle and bench dylibs')
PY
PURE=$(shasum -a 256 "$PB/Contents/MacOS/NativeAdrenoMetal" | cut -d' ' -f1)
DYL=$(shasum -a 256 "$PB/Contents/MacOS/libpiano_a830_direct.dylib" | cut -d' ' -f1)
BENCH=$(shasum -a 256 "$BENCH_DIR/libpiano_a830_direct.dylib" | cut -d' ' -f1)
echo "== $(date +%T) producer ${T:0:9}: Pure ${PURE:0:8} Direct ${DYL:0:8} bench ${BENCH:0:8} tag ${TAG:0:8}"
for REL in $RELS; do
  M=/Volumes/extssd2tb/scratch/s36p$REL-staging/direct-metal-s36p$REL
  [ -d "$M" ] && mv "$M" "$M.prev-$(date +%H%M%S)"; mkdir -p "$M/pure-direct" "$M/piano-direct-metal"
  cp -Rp "$PB" "$M/pure-direct/"; cp -p "$PB/Contents/MacOS/libpiano_a830_direct.dylib" "$M/libpiano_a830_direct.dylib"
  cp -p "$BENCH_DIR"/* "$M/piano-direct-metal/"
  rm -f "$M/piano-direct-metal/SHA256SUMS"
  (cd "$M/piano-direct-metal" && shasum -a 256 * > SHA256SUMS)
  (cd "$M" && find . -type f ! -name SHA256SUMS ! -path './piano-direct-metal/SHA256SUMS' | sed 's|^\./||' | sort | xargs shasum -a 256 > SHA256SUMS)
  codesign --verify --deep --strict "$M/pure-direct/NativeAdrenoMetal.bundle"
  (cd "$M" && shasum -a 256 -c SHA256SUMS >/dev/null)
  echo "producer staged for $REL: $(wc -l < "$M/SHA256SUMS") rows"
done
cd "$R"; test -z "$(git status --porcelain)"
git cat-file -e "$T^{commit}" 2>/dev/null || git fetch -q "$REPO" "$T"
python3 - "$T" "$PURE" "$DYL" $RELS <<'PY'
import re, sys
new, pure, dyl, *rels = sys.argv[1:]
p = 'tooling/release/stage-step36p16.py'; s = open(p).read()
for rel in rels:
    for pat, rep in ((rf"^DIRECT_SOURCE_{rel} = '[0-9a-fA-Z]+'", f"DIRECT_SOURCE_{rel} = '{new}'"),
                     (rf"^UNIFIED_EXECUTABLES\[{rel}\] = \{{'pure-direct': '[0-9a-fA-Z]+'\}}", f"UNIFIED_EXECUTABLES[{rel}] = {{'pure-direct': '{pure}'}}"),
                     (rf"^DIRECT_DYLIBS\[{rel}\] = '[0-9a-fA-Z]+'", f"DIRECT_DYLIBS[{rel}] = '{dyl}'")):
        s, n = re.subn(pat, rep, s, flags=re.M); assert n == 1, pat
open(p, 'w').write(s)
PY
git cat-file -e "$UT^{commit}" 2>/dev/null || git fetch -q "$REPO" "$UT"
python3 "$UL" patch-stager --repo "$R"
python3 "$UL" sync --repo "$R" --tip "$UT"
for t in test-compose-esp-firmware.py test-derive-step36p16-installers.py test-stage-step36p16-fresh.py; do
  PIANO_TEST_NO_REAL_DEVICE=1 python3 "tooling/release/$t" > "/tmp/s77m-$t.log" 2>&1 || { echo "FAIL $t"; tail -20 "/tmp/s77m-$t.log"; exit 1; }; echo "ok $t"; done
python3 scripts/ci/privacy-scan.py --diff claude/next | tail -1
git add -A tooling/release
git diff --cached --quiet || git commit -q -m "release: Step 3.6.$(echo "$RELS" | tr " " "/") (display batch 1x: own beta1 KC, yuv default 0, + userland over installed 76); Metal producer ${T:0:9} ($WHAT): Pure ${PURE:0:8}, Direct ${DYL:0:8}" -m "Userland unit sources and configs/userland.toml from the tip ${UT:0:9} (rc1/kit-userland.py); the stager stages units the predecessor does not carry (--add-unit)." -m "Co-Authored-By: Claude Code <noreply@anthropic.com>"
test -z "$(git status --porcelain)" || { echo "FAIL: $R is not clean after the release commit"; git status --short | head -5; exit 1; }
echo "== $(date +%T) build/s36p55 $(git log --oneline -1 | cut -c1-120)"
mkdir -p out; for d in step36p35-pad2 piano-rotated work; do [ -e "out/$d" ] || { echo "FAIL: missing out/$d in $R"; exit 1; }; done
for REL in $RELS; do
 KC9=$(cut -c1-9 "/tmp/s$REL-kc9")
 for PAD in ${PADS:-pad1}; do
  case $PAD in
    pad1) POLD=75; INST=${INST1:-76}; mkdir -p "$HOME/scratch/s${REL}pad1-wrap"
          cp -p $HOME/scratch/s46ul-wrap/run-pad1-s36p15-install.sh "$HOME/scratch/s${REL}pad1-wrap/";;
    *) echo "FAIL: unknown or unsupported pad $PAD (Step 3.6.77 is pad1-only)"; exit 1;;
  esac
  O=$R/out/step36p76-$PAD; K=out/step36p$REL-$PAD
  test -f "$O/manifest.json" || { echo "FAIL: $PAD's S36p76 template kit $O is not sealed"; exit 1; }
  test -f "$HOME/scratch/wt-s36p$INST/out/step36p$INST-$PAD/manifest.json" || test -f "$R/out/step36p$INST-$PAD/manifest.json" || { echo "FAIL: $PAD's installed S36p$INST kit is not sealed"; exit 1; }
  [ -d "$K" ] && mv "$K" "$K.prev-$(date +%H%M%S)"; mkdir -p "$K/logs" "$K/tmp"
  for f in run-stage.sh stage-args.sh piano-rotated-rebuild-check.py run-compose.sh; do cp -p "$O/logs/$f" "$K/logs/"; done
  cp -p "$O/logs/seal-s36p76-$PAD.py" "$K/logs/seal-s36p$REL-$PAD.py"
  python3 $HOME/scratch/rc1/rename77.py "$PAD" "$K" "$T" "$PURE" "$DYL" "$BENCH" "$WHAT" "$POLD" "$INST" "$REL" "$KC9"
  if [ "$PAD" = pad1 ]; then python3 - "$K/logs/run-compose.sh" "$SELECTOR_PAD1" <<'PY'
import re, sys
p, sel = sys.argv[1:]; s = open(p).read()
s, n = re.subn(r'--selector-v2 pad1=\S+', '--selector-v2 pad1=' + sel, s); assert n == 1, 'selector arg'
open(p, 'w').write(s)
PY
  fi
  grep -n 'step4[4-9]\|step5[0-6]\|step6[0-9]\|step7[0-9]\|predecessor\|audited\|direct-metal\|wrap\|selector-v2' "$K/logs/run-stage.sh" "$K/logs/run-compose.sh" | cut -c1-200
  IK=$HOME/scratch/wt-s36p$INST/out/step36p$INST-$PAD; [ -f "$IK/manifest.json" ] || IK=$R/out/step36p$INST-$PAD
  python3 "$UL" plan --check "$CK" --pred-kit "$IK" --tip "$UT" --git-repo "$R" --args-file "$K/logs/stage-args.sh"
  DEVELOPER_DIR=/Library/Developer/CommandLineTools PIANO_TEST_NO_REAL_DEVICE=1 python3 "$K/logs/piano-rotated-rebuild-check.py" > "$K/logs/piano-rotated-rebuild-check.log" 2>&1 || { echo "FAIL rotated proof $REL $PAD"; tail -5 "$K/logs/piano-rotated-rebuild-check.log"; exit 1; }
  sed -n 's/^REASON piano-rotated=//p' "$K/logs/piano-rotated-rebuild-check.log" > "$K/logs/rotated-reason.txt"; test -s "$K/logs/rotated-reason.txt"
  ( source "$K/logs/stage-args.sh" && bash "$K/logs/run-stage.sh" "${ARGS[@]}" ) || { echo "FAIL stage $REL $PAD"; tail -8 "$K/logs/stage.log"; exit 1; }
  grep -E "^PASS no Vulkan|^PASS [0-9]+ install rows|^added |^replaced " "$K/logs/stage.log" | cut -c1-200 || true
  if [ -n "${CAMERA77_PACKAGE:-}" ]; then
    # B-TC camera package (built and verified at T by package-camera77.sh): exactly the nine carried camera rows are replaced,
    # the archive, apply script, live record and trust cache are regenerated; the capture client stays off the trust cache.
    python3 -I "${CAMERA77_LAYER:?CAMERA77_LAYER}" "$T" --source-repo "$REPO" --repo "$R" --source-tree "${CAMERA77_SOURCE_WT:-$NW}" --kit "$R/$K" --package "$CAMERA77_PACKAGE" --apply > "$K/logs/camera-layer.log" 2>&1 \
      || { echo "FAIL camera layer $REL $PAD"; tail -6 "$K/logs/camera-layer.log" | cut -c1-300; exit 1; }
    tail -1 "$K/logs/camera-layer.log"
  fi
  python3 "$CK" "$R/$K" --tip "$UT" --repo "$R" --source-head "$(git rev-parse HEAD)" > "$K/logs/userland-tip-check.log" 2>&1 \
    || { echo "FAIL kit userland is not the tip's ($REL $PAD, tip ${UT:0:9})"; tail -12 "$K/logs/userland-tip-check.log" | cut -c1-300; exit 1; }
  tail -1 "$K/logs/userland-tip-check.log"
  bash "$K/logs/run-compose.sh" || { echo "FAIL compose/derive $REL $PAD"; tail -8 "$K/logs/compose.log" "$K/logs/derive.log"; exit 1; }
  python3 "$K/logs/seal-s36p$REL-$PAD.py" | tail -2
  cp "$K/scripts/run-$PAD-s36p$REL-install.sh" "$HOME/scratch/run-$PAD-s36p$REL-install.sh"
  python3 $HOME/scratch/s36p36-checks/tools/patch-wrapper.py "$PAD" "$HOME/scratch/run-$PAD-s36p$REL-install.sh"
  echo "== $(date +%T) $REL $PAD kit sealed: manifest $(shasum -a 256 "$K/manifest.json" | cut -c1-16)"
 done
done
echo "S36P77-MAKE-END $(date '+%F %T') rc=0 producer ${T:0:9} Pure ${PURE:0:8} Direct ${DYL:0:8} RELS $RELS pads ${PADS:-pad1} userland ${UT:0:9}" > "$END"
echo "== $(date +%T) S36P77 MAKE DONE"
