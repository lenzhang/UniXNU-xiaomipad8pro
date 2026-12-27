#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Rehearsal of the loader kit on a TEMPORARY copy of the release tree, up to the point where a tablet is needed (host only: no
# device, no pad lock, nothing written outside TMP). Proves, on the real release tree and the real pad1 inputs, that compose +
# derive + the offline verifier accept the loader boot_a, its FD and the boot logo, and that the kit's recovery pair is sound.
#
#   [PAD=pad2 LOADER_IMG=...] rehearse-unit.sh [--logo-esp ESP.img | --logo FILE] [--ledger-logo-esp]   (PAD defaults to pad1)
#
# What it does (the package step N is rehearsed as the registered step REL over the installed step PRED, as the lead's make
# script would run it; the temp ledger names PRED's ESP because the real ledger already names the step installed after it):
#   1 clone the release tree (RELEASE_TREE at RELEASE_COMMIT) into TMP/tree, cherry-pick the loader commits (LOADER_COMMITS)
#   2 register-loader-step.py REL: BOOT_LOGO_STEP = REL, the three release tests green
#   3 stage the kit dir from the sealed REL kit (its userland), a temp ledger naming PRED's ESP (with --ledger-logo-esp: a logo
#     ESP = PRED's ESP + the logo, the 2026-12-17 shape, so the logo is carried forward from the ledger with no --boot-logo)
#   4 compose + derive with the loader (--selector-v2 + --selector-key + --boot-logo + --firmware-volume), then
#     verify-loader-kit.py on the result
# Environment (defaults are pad1's 2026-12-19 inputs; UNIT, the ledger folder name of the unit, is required): UNIT, TMP, RELEASE_TREE, RELEASE_COMMIT, REL, PRED, LOADER_COMMITS, LOADER_IMG,
# LOADER_PUB, FD_DIR, LOGO (a boot-logo.bin) or LOGO_ESP (an ESP carrying one; the file is read out of it with mcopy).
set -uo pipefail
unset "${!GIT_@}"
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd)
TMP=${TMP:-/tmp/lk-rehearsal}
RELEASE_TREE=${RELEASE_TREE:-$HOME/scratch/wt-s36p55}
RELEASE_COMMIT=${RELEASE_COMMIT:-4a6b7c1c0}
REL=${REL:-77}; PAD=${PAD:-pad1}
case $PAD in pad1) PRED=${PRED:-76};; pad2) PRED=${PRED:-75};; *) echo "PAD is pad1 or pad2" >&2; exit 2;; esac
LOADER_COMMITS=${LOADER_COMMITS:-$(git -C "$REPO" log --reverse --format=%h 5f3167593..HEAD -- tooling/release/compose-step36p16.py tooling/release/derive-step36p16-installers.py tooling/switch/check-fd-patch.py | tr '\n' ' ')}
M=${M:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
UNIT=${UNIT:?set UNIT to the unit folder name of pad1: the directory of its installed.json under out/persistent}
if [ "$PAD" = pad1 ]; then LOADER_IMG=${LOADER_IMG:-$M/out/persistent/$UNIT/boot-piano-selector-rc1-loader-pad1-signed.img}
else LOADER_IMG=${LOADER_IMG:?pad2 needs LOADER_IMG: its signed loader (build-loader-boot-a.sh --pad pad2)}; fi
LOADER_PUB=${LOADER_PUB:-$M/out/selector-v2-pad1-1213/pad1-boot-signing.pub.pem}
FD_DIR=${FD_DIR:-$HOME/scratch/rc1-loader/fd}
LOGO=${LOGO:-}; LOGO_ESP=${LOGO_ESP:-$M/out/persistent/$UNIT/esp-s36p55-pad1-k5b4582d6-ci0-logo.img}
LEDGER_LOGO_ESP=0
while [ $# -gt 0 ]; do case $1 in --logo) LOGO=$2; shift 2;; --logo-esp) LOGO_ESP=$2; shift 2;; --ledger-logo-esp) LEDGER_LOGO_ESP=1; shift;; *) echo "unknown $1" >&2; exit 2;; esac; done
if [ "$PAD" = pad1 ]; then PREDKIT=${PREDKIT:-$RELEASE_TREE/out/step36p$PRED-pad1}; else PREDKIT=${PREDKIT:-$HOME/scratch/wt-fable-pad2/out/step36p$PRED-pad2}; fi
RELKIT=${RELKIT:-$RELEASE_TREE/out/step36p$REL-pad1}   # the sealed kit whose userland stage (ul-s36pREL) the rehearsal composes over
BASE=${BASE:-$HOME/scratch/wt-sol-s36p15-final/out/step36p15}
KCDIR=${KCDIR:-/Volumes/extssd2tb/scratch/s36p65-staging/audited-kcs-s36p65}
AVB=${AVB:-$M/private/v1.1.0/upstream/xiaomipad-8pro-mainline-1.1.0/tools/local/aosp-avb/avbtool.py}
ANDROID=${ANDROID:-$M/out/selector-v2-pad1-1213/inputs/android-boot-17e89056.img}
IDENT=${IDENT:-$HOME/.config/piano/$UNIT/mac-identity.toml}
# compose takes the boot menu's private v4 icons from the environment (the release tree has no private/ of its own).
export PATH=/opt/homebrew/bin:$HOME/.local/bin:$PATH PIANO_TEST_NO_REAL_DEVICE=1 PIANO_PRIVATE_BOOTMENU_ICONS=${PIANO_PRIVATE_BOOTMENU_ICONS:-$M/private/assets/bootmenu-v4-icons}
say() { echo "== $(date +%T) $*"; }
fail() { echo "REHEARSAL FAIL: $*" >&2; exit 1; }
for f in "$LOADER_IMG" "$LOADER_PUB" "$FD_DIR/piano-uefi-A-bundled.fd" "$AVB" "$ANDROID" "$IDENT"; do [ -f "$f" ] || fail "missing $f"; done
[ -d "$PREDKIT" ] && [ -d "$RELKIT/ul-s36p$REL" ] || fail "no sealed kits $PREDKIT / $RELKIT"
[ ! -e "$TMP/tree" ] || fail "$TMP/tree exists: remove the temporary rehearsal first"
mkdir -p "$TMP/logs" "$TMP/ledger/$UNIT"
say "1 clone the release tree at $RELEASE_COMMIT and cherry-pick: $LOADER_COMMITS"
git clone -q --shared --no-checkout "$RELEASE_TREE" "$TMP/tree" && git -C "$TMP/tree" checkout -q "$RELEASE_COMMIT" || fail clone
git -C "$TMP/tree" config user.email rehearsal@example.invalid; git -C "$TMP/tree" config user.name rehearsal
git -C "$TMP/tree" fetch -q "$REPO" HEAD || fail fetch
# shellcheck disable=SC2086
git -C "$TMP/tree" cherry-pick $LOADER_COMMITS > "$TMP/logs/cherry-pick.log" 2>&1 || { tail -5 "$TMP/logs/cherry-pick.log"; fail "cherry-pick conflicts"; }
say "2 loader step $REL registered, release tests"
python3 -I "$HERE/register-loader-step.py" "$REL" --repo "$TMP/tree" --apply --no-commit 2>&1 | tail -4 || fail register
say "3 stage the kit dir, the ledger and the logo"
OUT=$TMP/tree/out/step36p$REL-$PAD; mkdir -p "$OUT/tmp" "$OUT/logs"; cp -c -R "$RELKIT/ul-s36p$REL" "$RELKIT/K-s36p$REL.macho.trustcache" "$OUT/" || fail "stage ul-s36p$REL and its trust cache"
LED=$TMP/ledger/$UNIT
cp -p "$M/out/persistent/$UNIT/nvram-binding.bin" "$LED/" 2>/dev/null || fail "no nvram-binding.bin in the real ledger"
if [ "${LEDGER_PRED:-1}" = 1 ]; then  # the real ledger already names the step installed after PRED: the temp ledger names PRED's ESP
PREDESP=$(python3 -I -c "import json,sys; d=json.load(open(sys.argv[1]+'/inst-s36p$REL/pins.json'))['pads']['$PAD']['rollback']; print(d['image'], d['sha256'])" "$RELKIT") || fail "predecessor ESP"
python3 -I - "$M/out/persistent/$UNIT/installed.json" "$LED/installed.json" $PREDESP <<'PY' || fail ledger
import json, sys
src, dst, image, sha = sys.argv[1:]
ledger = json.load(open(src)); ledger.update(image=image, sha256=sha); json.dump(ledger, open(dst, 'w'), indent=2, sort_keys=True)
PY
else cp -p "$M/out/persistent/$UNIT/installed.json" "$LED/"; fi
if [ -z "$LOGO" ]; then
  LOGO=$TMP/boot-logo.bin
  MTOOLS_SKIP_CHECK=1 mcopy -n -i "$LOGO_ESP" ::/EFI/UniXNU/boot-logo.bin "$LOGO" || fail "no boot-logo.bin in $LOGO_ESP"
fi
python3 -I "$HERE/boot-logo.py" check "$LOGO" || fail "the logo is not a PBLG file"
if [ "$LEDGER_LOGO_ESP" = 1 ]; then
  # The 2026-12-17 shape: the installed ESP plus that one file, with a build record whose boot_logo.base names the plain ESP.
  PLAIN=$(find "$PREDKIT/inst-s36p$PRED/persist/$PAD" -maxdepth 1 -name "esp-s36p$PRED-$PAD-*.img" | head -1)
  NAME=$(basename "$PLAIN" .img)-logo
  # a sealed ESP is immutable (compose sets uchg): the copy is a plain writable file
  cp -c "$PLAIN" "$LED/$NAME.img" && chflags nouchg "$LED/$NAME.img" && chmod u+w "$LED/$NAME.img" \
    && MTOOLS_SKIP_CHECK=1 mcopy -o -i "$LED/$NAME.img" "$LOGO" ::/EFI/UniXNU/boot-logo.bin || fail "logo ESP"
  python3 -I - "$PLAIN" "${PLAIN%.img}.json" "$LED/$NAME.img" "$LED/$NAME.json" "$LED/installed.json" "$LOGO" <<'PY' || fail "logo ESP record"
import hashlib, json, sys
plain, plain_json, image, record, ledger, logo = sys.argv[1:]
sha = lambda p: hashlib.sha256(open(p, 'rb').read()).hexdigest()
base = json.load(open(plain_json)); data = open(logo, 'rb').read()
base.update(image=image.rsplit('/', 1)[-1], sha256=sha(image),
            boot_logo={'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data),
                       'base': {'image': plain.rsplit('/', 1)[-1], 'sha256': sha(plain)}})
json.dump(base, open(record, 'w'), indent=2, sort_keys=True)
led = json.load(open(ledger)); led.update(image=base['image'], sha256=base['sha256']); json.dump(led, open(ledger, 'w'), indent=2, sort_keys=True)
PY
  LOGOARG=
else
  LOGOARG="--boot-logo $PAD=$LOGO"
fi
say "4 compose (loader $(basename "$LOADER_IMG") $(shasum -a 256 "$LOADER_IMG" | cut -c1-8), FD $(shasum -a 256 "$FD_DIR/piano-uefi-A-bundled.fd" | cut -c1-8))"
cd "$TMP/tree" || fail cd
# shellcheck disable=SC2086
python3 tooling/release/compose-step36p16.py --step "$REL" --predecessor-step "$PRED" --step$PRED "$PREDKIT" \
  --audited-kc-dir "$KCDIR" --firmware-dir "$KCDIR/firmware" --mthp-mode 1 --cpuidle 1 --pads "$PAD" --unit-identity "$PAD=$IDENT" \
  --selector-v2 "$PAD=$LOADER_IMG" --selector-key "$PAD=$LOADER_PUB" $LOGOARG --firmware-volume "$FD_DIR" \
  "$BASE" "out/step36p$REL-$PAD" "$TMP/ledger" "$AVB" "$ANDROID" > "$TMP/logs/compose.log" 2>&1
rc=$?; echo "compose rc=$rc"; grep -E '^PASS|^FAIL|loader|boot logo' "$TMP/logs/compose.log" | cut -c1-220 | tail -14; [ $rc = 0 ] || { tail -8 "$TMP/logs/compose.log"; fail "compose rc=$rc"; }
# the wrapper the package step's make script hands derive (a copy of the Step 3.6.15 pad1 wrapper)
NOLAUNCHER=
WRAPSRC=${WRAPSRC:-$HOME/scratch/s46ul-wrap/run-$PAD-s36p15-install.sh}
if [ -f "$WRAPSRC" ]; then
  mkdir -p "$TMP/wrap" && cp -p "$WRAPSRC" "$TMP/wrap/" || fail "wrapper source"
  python3 tooling/release/derive-step36p16-installers.py --step "$REL" "$BASE" "out/step36p$REL-$PAD" "$TMP/wrap" > "$TMP/logs/derive.log" 2>&1 \
    || { tail -8 "$TMP/logs/derive.log"; fail derive; }
  tail -2 "$TMP/logs/derive.log" | cut -c1-200
else echo "NO derive: no wrapper source $WRAPSRC for $PAD (the package step's make script supplies it); the launcher checks are skipped"; NOLAUNCHER=--no-launcher; fi
say "5 offline verifier"
python3 -I "$HERE/verify-loader-kit.py" "out/step36p$REL-$PAD" --avbtool "$AVB" --key "$PAD=$LOADER_PUB" $NOLAUNCHER --repo "$TMP/tree" | tee "$TMP/logs/verify.log" | cut -c1-220
grep -q '^PASS: loader kit checks, 0 failures' "$TMP/logs/verify.log" || fail verify
echo "REHEARSAL PASS: kit $TMP/tree/out/step36p$REL-$PAD (no tablet touched)"
