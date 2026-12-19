#!/bin/bash
# Step 3.6.78 pad1 RAM proof (fastboot boot only; nothing is flashed, no userland or camera file is changed on the pad).
#   ram-proof78.sh RAM_RECORD_JSON EVIDENCE_DIR
# RAM_RECORD_JSON is build-ram78.sh's ram-record.json. Modeled on the pad1 RAM precedent display/glass-ram.sh (2026-12-17):
# take /tmp/pad1.lock (waits; never breaks it), settle the installed boot, console `reset fastboot`, `fastboot -s SERIAL boot`,
# wait for ssh on the RAM boot (kern.bootargs carries piano-reset-after=), check, HID login, check, run the tour's QuickTime
# step with the lock still held (apptour_run.py directly: apptour.sh would take the lock itself, and releasing it in the middle
# of a RAM boot would let an install chain start on a RAM-booted pad), then return to the installed system (console reset,
# fastboot reboot, HID login, Qianwen helper check, display-awake assertion, screenshot) and only then release the lock.
# Every check appends "PASS|FAIL|INFO <id> <evidence>" to EVIDENCE_DIR/results.tsv. The image's own guard: piano-reset-after
# 3600 returns a hung boot to the bootloader.
# Environment: PROOF78_REGRESS=0 skips the non-gating installed regress read-backs; PROOF78_MAGNIFIER=0 skips the Magnifier
# launch; PROOF78_CAMERA_CDHASH names the extension CDHash the running extension must have (default: the base layer's).
set -u
export PATH=/opt/homebrew/bin:$HOME/bin:$PATH
unset GITEA_TOKEN CLAUDE_CODE_MESSAGING_TOKEN
RECORD=${1:?ram-record.json}; A=${2:?evidence directory}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
SECRET=$REPO/private/login.secret
BV=$SCRATCH/bootvid; DISP=$SCRATCH/display
# The unit's fastboot serial and the bench camera's name are local facts: ~/.config/piano/env and the tour's own default.
SER=$(sed -n 's/^\(export \)\{0,1\}PIANO_PAD1_SERIAL=//p' "$HOME/.config/piano/env" | tail -1 | tr -d '"')
[ -n "$SER" ] || { echo "PIANO_PAD1_SERIAL is not in ~/.config/piano/env" >&2; exit 2; }
USER_SER=$(echo "$SER" | tr a-f A-F); HID=/dev/cu.usbmodemPIANO${USER_SER}5
CAM=${VT_CAMERA:-$(sed -n 's/^CAM=${VT_CAMERA:-\(.*\)}$/\1/p' "$DISP/apptour/apptour.sh")}
[ -n "$CAM" ] || { echo "set VT_CAMERA to the bench camera's avfoundation name" >&2; exit 2; }
RELEASE_WT=${RELEASE78_WT:-$SCRATCH/wt-s36p55}
BASE_KIT=${RAM78_BASE_KIT:-$RELEASE_WT/out/step36p78-pad1}; BASE_STEP=${RAM78_BASE_STEP:-78}
INSTALLED_KIT=${RAM78_INSTALLED_KIT:-$RELEASE_WT/out/step36p77-pad1}; INSTALLED_STEP=${RAM78_INSTALLED_STEP:-77}
mkdir -p "$A"; L=$A/run.log; R=$A/results.tsv
jget() { python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d[sys.argv[2]])' "$RECORD" "$1"; }
IMG=$(jget image); IMG_SHA=$(jget image_sha256); KC_UUID=$(jget kc_uuid)
LOCKED=0
rel() { [ $LOCKED = 1 ] && { rm -f /tmp/pad1.lock/owner; rmdir /tmp/pad1.lock 2>/dev/null; LOCKED=0; }; return 0; }
trap 'rel' EXIT
log() { echo "$(date '+%F %T') $*" | tee -a "$L"; }
res() { printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> "$R"; log "$1 $2: $3"; }
END() { log "END $*"; echo "RAM78-PROOF-END $(date '+%F %T') $* A=$A" > "$A/END"; exit 0; }
PS() { timeout "${T:-60}" /tmp/pssh.sh pad1 "$@"; }
RS() { PS "sudo -S -p '' $1" < "$SECRET"; }
upt() { PS 'b=$(sysctl -n kern.boottime | sed -E "s/^\{ sec = ([0-9]+),.*/\1/"); echo $(( $(date +%s) - b ))' 2>/dev/null; }
in_abl() { timeout 10 fastboot -s $SER getvar product 2>&1 | grep -q 'product:'; }
photo() { timeout 40 ffmpeg -hide_banner -loglevel error -f avfoundation -framerate 30 -video_size 1920x1080 -pixel_format nv12 -i "$CAM:none" -frames:v 1 -y "$A/$1.jpg" </dev/null; log "iPhone $1: $(ls -la "$A/$1.jpg" 2>/dev/null | awk '{print $5}') bytes"; }
snap() { bash "$REPO/private/harness/snap/snap.sh" pad1 "$1" --out "$A" ${2:-} > "$A/snap-$1.log" 2>&1; local rc=$?; log "PianoSnap $1 rc=$rc $(tail -1 "$A/snap-$1.log" | cut -c1-200)"; return $rc; }
awake() { PS "sudo -S -p '' launchctl asuser 501 sudo -u '#501' /bin/sh -c 'pgrep -u 501 -f \"^/usr/bin/caffeinate -d -u\$\" >/dev/null || nohup /usr/bin/caffeinate -d -u </dev/null >/dev/null 2>&1 &'" < "$SECRET" >/dev/null 2>&1
  sleep 3; PS "pmset -g assertions | grep -E 'PreventUserIdleDisplaySleep' | grep -i caffeinate | head -2" > "$A/awake-$1.txt" 2>&1; log "awake ($1): $(tr '\n' ' ' < "$A/awake-$1.txt" | cut -c1-200)"; }
console() { python3 "$REPO/tooling/native/usb-console.py" --serial $USER_SER "$@"; }
yuv_keys() { PS 'ioreg -l -w0 | grep -E "IOMFBYUVSupportKey|IOMFBYUV420UnSupported|IOMFBSupportsGPLite" | sed -E "s/^[| ]+//" | sort | uniq -c' > "$A/yuv-keys-$1.txt" 2>&1; }
back_to_installed() {   # $1 tag: console reset (its capture is the booted system's console log), fastboot reboot, HID login, hygiene
  local u ok a h
  u=$(upt); [[ "$u" =~ ^[0-9]+$ ]] || u=0; [ "$u" -ge 125 ] || sleep $((125 - u)); PS /bin/sync >/dev/null 2>&1
  console --capture 12 --send 'reset fastboot' --log-dir "$A/console-$1" > "$A/console-$1.out" 2>&1
  ok=0; for _ in $(seq 1 60); do in_abl && { ok=1; break; }; sleep 3; done
  [ $ok = 1 ] || { res FAIL return-abl "no ABL after the console reset (piano-reset-after 3600 returns the pad to the bootloader)"; return 1; }
  timeout 60 fastboot -s $SER reboot > "$A/fastboot-reboot-$1.txt" 2>&1
  ok=0; for _ in $(seq 1 120); do a=$(T=10 PS 'sysctl -n kern.bootargs' 2>/dev/null); [ -n "$a" ] && ! echo "$a" | grep -q 'piano-reset-after=' && { ok=1; break; }; sleep 3; done
  [ $ok = 1 ] || { res FAIL return-ssh "the installed system is not back on ssh"; return 1; }
  sleep 20; "$BV/hid-login-noshot.sh" pad1 "$A" "$1" 300 >> "$L" 2>&1; h=$?
  PS 'sysctl -n kern.bootsessionuuid machdep.piano_dpu_yuv; shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -c1-16; systemextensionsctl list 2>&1 | grep -c activated_enabled' > "$A/ident-$1.txt" 2>&1
  T=120 PS 'bash -s' < "$DISP/check-qianwen-padside.sh" > "$A/qianwen-$1.out" 2>&1; log "qianwen: $(head -1 "$A/qianwen-$1.out" | cut -c1-120) | $(tail -1 "$A/qianwen-$1.out" | cut -c1-80)"
  awake "$1"; snap "$1-desktop"; local s=$?
  [ $h = 0 ] && [ $s = 0 ] && grep -qi caffeinate "$A/awake-$1.txt" &&
    { res PASS return-installed "installed system back: login rc=0, desktop screenshot ok, awake assertion on; $(tr '\n' ' ' < "$A/ident-$1.txt")"; return 0; }
  res FAIL return-installed "login rc=$h snap rc=$s awake=$(tr '\n' ' ' < "$A/awake-$1.txt" | cut -c1-80)"; return 1
}

# ---------- host preflight (no lock, no tablet)
[ -f "$IMG" ] && [ "$(shasum -a 256 "$IMG" | cut -d' ' -f1)" = "$IMG_SHA" ] || { echo "image differs from $RECORD" >&2; exit 2; }
[ -x /tmp/pssh.sh ] && [ -s "$SECRET" ] && [ -x "$BV/hid-login-noshot.sh" ] || { echo "ssh helper, secret or HID login tool missing" >&2; exit 2; }
ffmpeg -hide_banner -f avfoundation -list_devices true -i "" </dev/null 2>&1 | grep -qF "$CAM" && CAMOK=1 || CAMOK=0
: > "$R"; log "RAM proof start: image $IMG_SHA KC uuid $KC_UUID camera listed=$CAMOK evidence $A"
res INFO image "sha256 $IMG_SHA ($(basename "$IMG")), record $(shasum -a 256 "$RECORD" | cut -c1-16)"
[ $CAMOK = 1 ] && res PASS iphone-listed "avfoundation lists the bench iPhone camera" || res FAIL iphone-listed "the bench iPhone camera is not listed: no optical evidence"

# ---------- lock, installed state before
until mkdir /tmp/pad1.lock 2>/dev/null; do sleep 60; done; LOCKED=1
echo "fable step78 RAM proof PID $$, $A" > /tmp/pad1.lock/owner
log "lock taken"
a=$(T=20 PS 'sysctl -n kern.bootargs' 2>/dev/null)
[ -n "$a" ] || END "rc=3 pad1 not on ssh before the test (nothing done)"
echo "$a" | grep -q 'piano-reset-after=' && END "rc=3 pad1 is already in a RAM boot (nothing done)"
PS 'sysctl -n kern.uuid kern.bootsessionuuid machdep.piano_dpu_yuv; shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -c1-16; pmset -g | grep -E " powermode| displaysleep"; systemextensionsctl list 2>&1 | grep -i piano' > "$A/ident-installed-before.txt" 2>&1
log "installed before: $(tr '\n' ' ' < "$A/ident-installed-before.txt" | cut -c1-300)"
SUMS_BEFORE=$(sed -n 4p "$A/ident-installed-before.txt")
u=$(upt); [[ "$u" =~ ^[0-9]+$ ]] || u=0; [ "$u" -ge 125 ] || { log "uptime $u s: settling"; sleep $((125 - u)); }
PS /bin/sync >/dev/null 2>&1
console --capture 8 --send 'reset fastboot' --log-dir "$A/console-installed-before" > "$A/console-installed-before.out" 2>&1
ok=0; for _ in $(seq 1 60); do in_abl && { ok=1; break; }; sleep 3; done
[ $ok = 1 ] || END "rc=4 no ABL after the console reset (pad state unknown: check it)"

# ---------- RAM boot
timeout 180 fastboot -s $SER boot "$IMG" > "$A/fastboot-boot.txt" 2>&1; frc=$?
log "fastboot boot rc=$frc: $(tail -1 "$A/fastboot-boot.txt")"
[ $frc = 0 ] && res PASS fastboot-boot "$(grep -iE 'okay|finished' "$A/fastboot-boot.txt" | tr '\n' ' ' | cut -c1-160)" || res FAIL fastboot-boot "rc=$frc $(tail -1 "$A/fastboot-boot.txt")"
ok=0; for _ in $(seq 1 120); do a=$(T=10 PS 'sysctl -n kern.bootargs' 2>/dev/null); [ -n "$a" ] && echo "$a" | grep -q 'piano-reset-after=' && { ok=1; break; }; sleep 3; done
if [ $ok != 1 ]; then
  res FAIL ram-ssh "the RAM boot did not answer ssh within 6 min"
  console --capture 25 --log-dir "$A/console-ram-hang" > "$A/console-ram-hang.out" 2>&1   # the console replays its retained log: evidence before any reset
  log "console captured before the reset: $(ls "$A/console-ram-hang" 2>/dev/null | tr '\n' ' ')"
  back_to_installed back-after-hang || END "rc=5 RAM boot not on ssh AND the return failed: pad state needs a look (lock released; piano-reset-after 3600)"
  END "rc=5 RAM boot not on ssh within 6 min; console in console-ram-hang/; installed system restored"
fi
res PASS ram-ssh "ssh answers on the RAM boot (bootargs carry piano-reset-after=)"
echo "$a" > "$A/bootargs-ram.txt"
PS 'sysctl -n kern.uuid kern.bootsessionuuid hw.ncpu hw.activecpu machdep.piano_dpu_yuv; sysctl kern.kernelcacheuuid kern.filesetuuid 2>&1; sysctl -n kern.version; b=$(sysctl -n kern.boottime | sed -E "s/^\{ sec = ([0-9]+),.*/\1/"); date -r $b "+%Y-%m-%d %H:%M:%S"' > "$A/ident-ram.txt" 2>&1
BT=$(tail -1 "$A/ident-ram.txt"); log "RAM boot: $(tr '\n' ' ' < "$A/ident-ram.txt" | cut -c1-400)"
# The KC UUID does not tell the Step 78 KC from its predecessor (same UUID by construction: only two kext text sections differ),
# so it is an INFO line; what identifies the new KC on the pad is check yuv-sysctl (compiled default 0 with no boot argument).
grep -qi "$KC_UUID" "$A/ident-ram.txt" && res INFO kc-uuid "running collection UUID $KC_UUID (also the predecessor's UUID: not a discriminator)" || res INFO kc-uuid "collection UUID not readable: $(grep -iE 'kernelcacheuuid|filesetuuid' "$A/ident-ram.txt" | tr '\n' ' ')"
[ "$(sed -n 3p "$A/ident-ram.txt")" = 8 ] && [ "$(sed -n 4p "$A/ident-ram.txt")" = 8 ] && res PASS cpus-8 "hw.ncpu=8 hw.activecpu=8" || res FAIL cpus-8 "ncpu=$(sed -n 3p "$A/ident-ram.txt") activecpu=$(sed -n 4p "$A/ident-ram.txt")"
grep -qw 'data-persist=2' "$A/bootargs-ram.txt" && grep -qw 'native-ufs-pool-only=1' "$A/bootargs-ram.txt" && res PASS data-mode "data-persist=2 native-ufs-pool-only=1 (installed store resumed, as the 12-17 precedent)" || res FAIL data-mode "boot args lack data-persist=2 / pool-only"
y=$(sed -n 5p "$A/ident-ram.txt")
if [ "$y" = 0 ] && ! grep -q 'piano-dpu-yuv' "$A/bootargs-ram.txt"; then res PASS yuv-sysctl "machdep.piano_dpu_yuv=0 with no piano-dpu-yuv boot argument (compiled default)"; else res FAIL yuv-sysctl "machdep.piano_dpu_yuv=$y; args: $(grep -o 'piano-dpu-yuv[^ ]*' "$A/bootargs-ram.txt" | tr '\n' ' ')"; fi
for _ in $(seq 1 20); do u=$(upt); [ "${u:-0}" -ge 60 ] && break; sleep 5; done
yuv_keys loginwindow; PS 'pgrep -x WindowServer; stat -f %Su /dev/console' > "$A/ws-loginwindow.txt" 2>&1
if grep -q '"IOMFBYUVSupportKey" = No' "$A/yuv-keys-loginwindow.txt" && ! grep -q '"IOMFBYUVSupportKey" = Yes' "$A/yuv-keys-loginwindow.txt"; then
  res PASS yuv-ioreg-boot "at the login window, before any login or WindowServer restart: $(tr '\n' ';' < "$A/yuv-keys-loginwindow.txt" | tr -s ' ' | cut -c1-200)"
else res FAIL yuv-ioreg-boot "$(tr '\n' ';' < "$A/yuv-keys-loginwindow.txt" | tr -s ' ' | cut -c1-240)"; fi
[ $CAMOK = 1 ] && photo ram-loginwindow
"$BV/hid-login-noshot.sh" pad1 "$A" ram 300 >> "$L" 2>&1; h=$?
[ $h = 0 ] && res PASS login-desktop "HID login reached the desktop (console user + Finder; hid-login-ram.log)" || res FAIL login-desktop "HID login rc=$h"
awake ram
if [ $h = 0 ]; then
  sleep 20
  PS 'stat -f %Su /dev/console; pgrep -x Finder | head -1; pgrep -x Dock | head -1; pgrep -x WindowServer' > "$A/gui-ram.txt" 2>&1
  snap ram-desktop; s=$?; [ $CAMOK = 1 ] && photo ram-desktop-iphone
  [ $s = 0 ] && [ "$(sed -n 1p "$A/gui-ram.txt")" = leo ] && [ -n "$(sed -n 2p "$A/gui-ram.txt")" ] && res PASS gui-alive "console user leo, Finder pid $(sed -n 2p "$A/gui-ram.txt"), PianoSnap ram-desktop.png ok (menu bar row present)" || res FAIL gui-alive "snap rc=$s gui: $(tr '\n' ' ' < "$A/gui-ram.txt")"
  yuv_keys desktop; grep -q '"IOMFBYUVSupportKey" = No' "$A/yuv-keys-desktop.txt" && ! grep -q '"IOMFBYUVSupportKey" = Yes' "$A/yuv-keys-desktop.txt" && res PASS yuv-ioreg-desktop "after login: $(tr '\n' ';' < "$A/yuv-keys-desktop.txt" | tr -s ' ' | cut -c1-200)" || res FAIL yuv-ioreg-desktop "$(tr '\n' ';' < "$A/yuv-keys-desktop.txt" | tr -s ' ' | cut -c1-200)"
  # ---- camera extension: unchanged on this boot (no signed Step 78 package in this image): a regression read of the old one
  CD=${PROOF78_CAMERA_CDHASH:-$(python3 -I -c 'import json,sys; print(next(f["cdhash"] for f in json.load(open(sys.argv[1]))["files"] if f["dest"].endswith("/com.unixnu.PianoCamera.Extension")))' "$INSTALLED_KIT/ul-s36p$INSTALLED_STEP/live/live.json")}
  PS 'systemextensionsctl list 2>&1' > "$A/sysext-ram.txt" 2>&1
  PS "p=\$(pgrep -f 'com.unixnu.PianoCamera.Extension' | head -1); echo pid=\$p; [ -n \"\$p\" ] && /usr/local/bin/piano-camera-runtime \$p $CD; echo rc=\$?" > "$A/camera-runtime-ram.txt" 2>&1
  if grep -q 'activated enabled' "$A/sysext-ram.txt" || grep -q 'activated_enabled' "$A/sysext-ram.txt"; then res INFO camera-sysext "extension enabled; runtime check vs $CD: $(tr '\n' ' ' < "$A/camera-runtime-ram.txt" | cut -c1-160)"; else res INFO camera-sysext "not listed enabled: $(grep -i piano "$A/sysext-ram.txt" | cut -c1-160)"; fi
  # ---- QuickTime: the tour's own step, lock still held
  if [ $CAMOK = 1 ]; then
    QT=$A/apptour-ram78
    timeout 900 python3 "$DISP/apptour/apptour_run.py" --tag ram78 --out "$QT" --camera "$CAM" --bitrate 16M --hid $HID --key "$REPO/out/desk-dev/id_ed25519" --secret "$SECRET" --only quicktime-player > "$A/apptour-ram78.out" 2>&1
    qrc=$?; log "apptour quicktime rc=$qrc: $(grep -E 'status=' "$A/apptour-ram78.out" | tail -1 | cut -c1-200)"
    mp4=$(ls "$QT"/*/step.mp4 "$QT"/*quicktime*/*.mp4 2>/dev/null | head -1)
    if [ -n "$mp4" ]; then
      d=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$mp4" 2>/dev/null | cut -d. -f1); d=${d:-10}
      ffmpeg -hide_banner -loglevel error -ss $(( d * 40 / 100 )) -i "$mp4" -frames:v 1 -y "$A/quicktime-frame-1.jpg" </dev/null
      ffmpeg -hide_banner -loglevel error -ss $(( d * 65 / 100 )) -i "$mp4" -frames:v 1 -y "$A/quicktime-frame-2.jpg" </dev/null
      for n in 1 2; do
        ffmpeg -hide_banner -loglevel info -i "$A/quicktime-frame-$n.jpg" -vf signalstats,metadata=print -frames:v 1 -f null - > "$A/quicktime-frame-$n.signalstats" 2>&1
      done
      python3 -I - "$A/quicktime-frame-1.signalstats" "$A/quicktime-frame-2.signalstats" > "$A/quicktime-picture.txt" <<'PY'
import re
import sys
values = []
for path in sys.argv[1:]:
    text = open(path).read()
    y = re.search(r'lavfi\.signalstats\.YAVG=([0-9.]+)', text)
    sat = re.search(r'lavfi\.signalstats\.SATAVG=([0-9.]+)', text)
    assert y and sat, path
    values.append((float(y.group(1)), float(sat.group(1))))
print('QuickTime frames (YAVG,SATAVG):', values)
# The Step 77 proof measured colored=95.3/41.7 and black-control=85.0/16.8.
assert all(y >= 35 and sat >= 30 for y, sat in values), 'black or colourless QuickTime picture'
PY
      qvis=$?
      if [ "$qrc" = 0 ] && [ "$qvis" = 0 ]; then
        res PASS quicktime-picture "apptour rc=0; two recorded frames are non-black and coloured: $(tr '\n' ' ' < "$A/quicktime-picture.txt"); quicktime-frame-1/2.jpg retained"
      else
        res FAIL quicktime-picture "apptour rc=$qrc picture-check rc=$qvis: $(tr '\n' ' ' < "$A/quicktime-picture.txt")"
      fi
    else res FAIL quicktime-picture "apptour rc=$qrc and no step.mp4 under $QT"; fi
    snap ram-after-quicktime --no-wake
  else res FAIL quicktime-step "no iPhone camera: step not run"; fi
  # ---- Magnifier: a baseline only on this image (the camera fix needs the signed extension)
  if [ "${PROOF78_MAGNIFIER:-1}" = 1 ]; then
    RS "launchctl asuser 501 sudo -u '#501' /usr/bin/open -b com.apple.Magnifier" > "$A/magnifier-open.txt" 2>&1; sleep 12
    mp=$(PS 'pgrep -x Magnifier | head -1'); snap ram-magnifier --no-wake; [ $CAMOK = 1 ] && photo ram-magnifier-iphone
    PS "/usr/bin/log show --last 40s --style compact --predicate 'process == \"Magnifier\"' 2>&1 | grep -iE 'camera|capture|device' | head -20" > "$A/magnifier-log.txt" 2>&1
    [ -n "$mp" ] && PS "/bin/kill $mp" 2>/dev/null
    res INFO magnifier-baseline "Magnifier pid ${mp:-none} with the UNCHANGED extension (ram-magnifier.png): baseline, not the fix"
  fi
  # ---- GPU faults, panic, regress read-backs
  RS "/usr/sbin/sysctl -n machdep.piano_gpu_state" 2>&1 | grep -oE '(smmu_faults|recover_events|pf_recovers|pf_charged_single|faults_terminated|recoveries|lost_events|hangs|resets)[ =:]+[0-9]+' | tr '\n' ' ' > "$A/gpu-state-ram.txt"
  T=200 RS "/usr/bin/log show --start '$BT' --style compact --predicate 'subsystem == \"com.unixnu.piano.direct\" AND category == \"failure\"'" 2>&1 | grep -v '^Filtering\|^Timestamp' | head -40 > "$A/direct-failures-ram.txt"
  bad=$(grep -oE '(smmu_faults|faults_terminated|pf_recovers|recover_events|recoveries|hangs|resets)[ =:]+[1-9][0-9]*' "$A/gpu-state-ram.txt" | tr '\n' ' ')
  [ -z "$bad" ] && res PASS gpu-faults "piano_gpu_state: $(cut -c1-200 "$A/gpu-state-ram.txt"); Direct failure lines: $(grep -c . "$A/direct-failures-ram.txt")" || res FAIL gpu-faults "non-zero: $bad"
  PS "ls -t /Library/Logs/DiagnosticReports 2>/dev/null | grep -iE 'panic' | head -3; find /Library/Logs/DiagnosticReports -maxdepth 1 -newermt '$BT' -name '*panic*' 2>/dev/null | wc -l; sysctl -n kern.bootsessionuuid" > "$A/panic-ram.txt" 2>&1
  [ "$(tail -1 "$A/panic-ram.txt")" = "$(sed -n 2p "$A/ident-ram.txt")" ] && [ "$(tail -2 "$A/panic-ram.txt" | head -1 | tr -d ' ')" = 0 ] && res PASS no-panic "same boot session at the end of the checks, no panic report since $BT" || res FAIL no-panic "$(tr '\n' ' ' < "$A/panic-ram.txt" | cut -c1-200)"
  if [ "${PROOF78_REGRESS:-1}" = 1 ]; then
    (cd "$RELEASE_WT" && PAD_INSTALL_SUDO_SECRET=$SECRET timeout 900 python3 tooling/regress/run-regress.py pad1 --checks "$INSTALLED_KIT/inst-s36p$INSTALLED_STEP/checks.tsv" --quick --out "$A/regress-ram" > "$A/regress-ram.out" 2>&1); rrc=$?
    res INFO regress-quick "run-regress rc=$rrc: $(tail -3 "$A/regress-ram.out" | tr '\n' ' ' | cut -c1-240) (rows FAIL on a RAM boot by design are classified in CHECKLIST.md)"
  fi
  awake ram-end
fi
PS 'sysctl -n kern.bootsessionuuid; uptime' > "$A/ident-ram-end.txt" 2>&1
# ---------- back to the installed system
back_to_installed back
SUMS_AFTER=$(sed -n 3p "$A/ident-back.txt" 2>/dev/null)
[ -n "$SUMS_BEFORE" ] && [ "$SUMS_BEFORE" = "$SUMS_AFTER" ] && res PASS userland-untouched "installed userland SHA256SUMS $SUMS_AFTER before and after" || res FAIL userland-untouched "before $SUMS_BEFORE after $SUMS_AFTER"
rel; log "lock released"
END "rc=0 PASS $(grep -c '^PASS' "$R") FAIL $(grep -c '^FAIL' "$R") INFO $(grep -c '^INFO' "$R")"
