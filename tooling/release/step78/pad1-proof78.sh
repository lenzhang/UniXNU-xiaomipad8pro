#!/bin/bash
# Step 78 pad1 RAM proof, install and rollback. Default: print the dry checklist.
# The lead runs this only after producer78 and the optical reviews. Never run from preparation.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: pad1-proof78.sh [--dry-run|--ram|--install|--rollback] TIP}
case "$MODE" in --dry-run|--ram|--install|--rollback) ;; *) echo "usage: pad1-proof78.sh [--dry-run|--ram|--install|--rollback] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
R=${RELEASE78_WT:-$SCRATCH/wt-s36p55}
KIT=$R/out/step36p78-pad1
OLD=$R/out/step36p77-pad1
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
RUN_DIR=${RUN78_DIR:-$REPO/private/host-checks/20261217-display/pad1-s36p78-proof}
if [ "$MODE" = --dry-run ]; then
  echo "DRY PAD78 TIP=$TIP run-dir=$RUN_DIR"
  echo "--ram: requires RAM78_MODE=installed-store; fastboot RAM boot, CPU/YUV/GUI checks, userland apply, attended activation"
  echo "--install: requires $RUN_DIR/RAM-OPTICAL-PASS and RAM78_OPTICAL_CONFIRM=1; generated --check then --run"
  echo "--rollback: requires ROLLBACK78_CONFIRM=1; deactivate new, restore Step 77 userland, maint rollback, reactivate old"
  exit 0
fi
[ -f "$KIT/manifest.json" ] && [ -f "$OLD/manifest.json" ] || { echo "PAD78 sealed kits missing" >&2; exit 1; }
: "${PIANO_PAD1_SERIAL:?set pad1 serial from the unit profile}"
SERIAL=$PIANO_PAD1_SERIAL
SECRET=${PIANO_LOGIN_SECRET:-$REPO/private/login.secret}
PS=/tmp/pssh.sh
[ -x "$PS" ] && [ -f "$SECRET" ] || { echo "PAD78 ssh helper or login secret missing" >&2; exit 1; }
mkdir -p "$RUN_DIR"
LOCK=/tmp/pad1.lock
mkdir "$LOCK" 2>/dev/null || { echo "STOP: pad1 lock is held" >&2; exit 1; }
printf 'Step 78 %s, PID %s, %s\n' "$MODE" "$$" "$RUN_DIR" > "$LOCK/owner"
cleanup() { rc=$?; if [ "$rc" = 0 ]; then rm -f "$LOCK/owner"; rmdir "$LOCK" 2>/dev/null || true; else echo "HOLDING pad1 lock for inspection rc=$rc" >&2; fi; }
trap cleanup EXIT
RS() { "$PS" pad1 "sudo -S -p '' /bin/bash -c '$1'" < "$SECRET"; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
json_get() { python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); [d:=d[k] for k in sys.argv[2:]]; print(d)' "$@"; }
system_checks() {
  local tag=$1 uuid
  uuid=$(json_get /Volumes/extssd2tb/scratch/s36p78-staging/audited-kcs-s36p78/kc-provenance.json lanes beta1 standalone_kernel uuid)
  "$PS" pad1 "sysctl -n kern.uuid kern.bootsessionuuid hw.ncpu hw.activecpu machdep.piano_dpu_yuv kern.bootargs" > "$RUN_DIR/system-$tag.txt"
  python3 -I - "$RUN_DIR/system-$tag.txt" "$uuid" <<'PY'
import sys
lines = [line.strip() for line in open(sys.argv[1]) if line.strip()]
assert lines[0] == sys.argv[2], lines[:1]
assert lines[2:4] == ['8', '8'], lines[2:4]
assert lines[4] == '0', lines[4]
assert 'piano-dpu-yuv=1' not in lines[5], lines[5]
print('PAD78 CPU/YUV/sysctl PASS')
PY
  "$PS" pad1 'ioreg -l -w0' > "$RUN_DIR/ioreg-$tag.txt"
  python3 -I - "$RUN_DIR/ioreg-$tag.txt" <<'PY'
import sys
text = open(sys.argv[1], errors='replace').read()
for needle in ('"IOMFBYUVSupportKey" = No', '"IOMFBYUV420UnSupported" = Yes', '"IOMFBSupportsGPLite" = Yes'):
    assert needle in text, needle
print('PAD78 boot-time YUV=false and GPLite=true PASS')
PY
}
camera_hash() { python3 -I - "$1" <<'PY'
import json,sys
p=json.load(open(sys.argv[1]))
if 'executables' in p:
    print(next(e['cdhash'] for e in p['executables'] if e['identifier']=='com.unixnu.PianoCamera.Extension'))
else:
    print(next(f['cdhash'] for f in p['files'] if f['dest'].endswith('/com.unixnu.PianoCamera.Extension')))
PY
}
camera_check() {
  local package=$1 tag=$2 expected pid
  expected=$(camera_hash "$package")
  "$PS" pad1 'systemextensionsctl list' > "$RUN_DIR/sysext-$tag.txt" 2>&1
  grep -q 'activated_enabled' "$RUN_DIR/sysext-$tag.txt"
  pid=$("$PS" pad1 "pgrep -f 'com.unixnu.PianoCamera.Extension' | head -1")
  [ -n "$pid" ] || { echo "PAD78 camera extension process missing" >&2; return 1; }
  "$PS" pad1 "/usr/local/bin/piano-camera-runtime '$pid' '$expected'" > "$RUN_DIR/camera-runtime-$tag.txt"
  "$PS" pad1 'codesign --verify --deep --strict /Applications/PianoCamera.app'
  echo "PAD78 camera runtime CDHash PASS $tag"
}
apply_userland() {
  local spool tmp expected
  expected=$(sha "$KIT/ul-s36p78/live/staging/SHA256SUMS")
  spool=$("$PS" pad1 'umask 078; mktemp -d /private/tmp/piano-ul-s36p78.XXXXXXXX')
  [[ $spool =~ ^/private/tmp/piano-ul-s36p78\.[[:alnum:]]{8}$ ]]
  tmp=$(mktemp -d "$RUN_DIR/ul-xfer.XXXXXX")
  mkdir -p "$tmp/live" "$tmp/rollback"
  cp -c "$KIT/ul-s36p78/live/apply-update.sh" "$KIT/ul-s36p78/live/userland-update.tar" "$tmp/live/"
  cp -c "$KIT/inst-s36p78/pad-side/revert-userland-kit.sh" "$tmp/"
  cp -c "$KIT/inst-s36p78/rollback-userland/pad1/"{apply-update.sh,userland-update.tar,install-rollback.sh} "$tmp/rollback/"
  (cd "$tmp" && shasum -a 256 live/apply-update.sh live/userland-update.tar revert-userland-kit.sh rollback/apply-update.sh rollback/userland-update.tar rollback/install-rollback.sh > SHA256SUMS)
  tar -cf - -C "$tmp" . | "$PS" pad1 "tar -xpf - -C '$spool' && cd '$spool' && shasum -a 256 -c SHA256SUMS"
  python3 -I -c 'import shutil,sys; shutil.rmtree(sys.argv[1])' "$tmp"
  RS "sh '$spool/live/apply-update.sh' && sh /private/var/piano/userland/install.sh --check && test \"\$(shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -d' ' -f1)\" = '$expected'"
}
rollback_userland() {
  local spool tmp expected
  expected=$(sha "$OLD/ul-s36p77/live/staging/SHA256SUMS")
  spool=$("$PS" pad1 'umask 078; mktemp -d /private/tmp/piano-rb-s36p78.XXXXXXXX')
  [[ $spool =~ ^/private/tmp/piano-rb-s36p78\.[[:alnum:]]{8}$ ]]
  tmp=$(mktemp -d "$RUN_DIR/rb-xfer.XXXXXX")
  mkdir -p "$tmp/rollback"
  cp -c "$KIT/inst-s36p78/pad-side/revert-userland-kit.sh" "$tmp/"
  cp -c "$KIT/inst-s36p78/rollback-userland/pad1/"{apply-update.sh,userland-update.tar,install-rollback.sh} "$tmp/rollback/"
  (cd "$tmp" && shasum -a 256 revert-userland-kit.sh rollback/apply-update.sh rollback/userland-update.tar rollback/install-rollback.sh > SHA256SUMS)
  tar -cf - -C "$tmp" . | "$PS" pad1 "tar -xpf - -C '$spool' && cd '$spool' && shasum -a 256 -c SHA256SUMS"
  python3 -I -c 'import shutil,sys; shutil.rmtree(sys.argv[1])' "$tmp"
  RS "sh '$spool/revert-userland-kit.sh' '$spool/rollback' && sh /private/var/piano/userland/install.sh --check && test \"\$(shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -d' ' -f1)\" = '$expected'"
}
case "$MODE" in
  --ram)
    [ "${RAM78_MODE:-}" = installed-store ] || { echo "STOP: select RAM78_MODE=installed-store explicitly" >&2; exit 1; }
    RECORD=${RAM78_RECORD:-/Volumes/extssd2tb/scratch/s36p78-staging/ram-pad1/ram-record.json}
    IMG=$(json_get "$RECORD" image)
    [ "$(json_get "$RECORD" source_commit)" = "$TIP" ] && [ "$(json_get "$RECORD" image_sha256)" = "$(sha "$IMG")" ]
    fastboot -s "$SERIAL" devices | grep -q "$SERIAL"
    fastboot -s "$SERIAL" boot "$IMG"
    for _ in $(seq 1 60); do "$PS" pad1 true 2>/dev/null && break; sleep 5; done
    system_checks ram
    "$SCRATCH/gb-quiet/hid-login.sh" pad1 "$RUN_DIR" ram 300
    apply_userland
    set +e
    "$PS" pad1 '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera activate 120' > "$RUN_DIR/camera-activate.txt" 2>&1
    ARC=$?
    set -e
    [ "$ARC" = 0 ] || { echo "STOP: activation rc=$ARC; approve in Settings and rerun the optical/activation checks before install" >&2; exit "$ARC"; }
    camera_check "$KIT/camera-s36p78/cdhashes.json" ram
    echo "RAM SYSTEM PASS. Manually verify coloured 1:1 QuickTime video and Magnifier front/rear; then write $RUN_DIR/RAM-OPTICAL-PASS"
    ;;
  --install)
    [ "${RAM78_OPTICAL_CONFIRM:-0}" = 1 ] && [ -f "$RUN_DIR/RAM-OPTICAL-PASS" ] || { echo "STOP: RAM optical proof is not recorded" >&2; exit 1; }
    "$SCRATCH/run-pad1-s36p78-install.sh" --check
    "$SCRATCH/run-pad1-s36p78-install.sh" --run
    system_checks disk
    camera_check "$KIT/camera-s36p78/cdhashes.json" disk
    echo "DISK SYSTEM PASS. Repeat QuickTime/Magnifier optical checks and write $RUN_DIR/DISK-OPTICAL-PASS"
    ;;
  --rollback)
    [ "${ROLLBACK78_CONFIRM:-0}" = 1 ] || { echo "STOP: set ROLLBACK78_CONFIRM=1 after inspecting pad1" >&2; exit 1; }
    "$SCRATCH/run-pad1-s36p78-install.sh" --check
    "$PS" pad1 '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera deactivate 120' > "$RUN_DIR/camera-deactivate.txt" 2>&1 || true
    rollback_userland
    "$KIT/inst-s36p78/chain-s36p78-pad1.sh" rollback
    fastboot -s "$SERIAL" reboot
    for _ in $(seq 1 60); do "$PS" pad1 true 2>/dev/null && break; sleep 5; done
    "$PS" pad1 '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera activate 120' > "$RUN_DIR/camera-reactivate77.txt" 2>&1
    camera_check "$OLD/ul-s36p77/live/live.json" rollback77
    echo "ROLLBACK SYSTEM PASS: Step 77 userland/ESP/boot_a and old camera CDHash restored"
    ;;
esac
