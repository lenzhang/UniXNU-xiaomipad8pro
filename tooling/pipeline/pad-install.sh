#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# pad-install.sh PAD KIT RUN_DIR: the disk install of one sealed kit, with the tablet's lock already held by the caller (install).
# Exit 0: installed, cold booted and verified. 2: refused before the EFI volume was written, and the pad is proven on what it ran
# before. Anything else: the caller must look at the pad before it gives the lock back.
#
# The kernel collection and the GPU userland speak one submit ABI; a pad that boots one half of a pair has no login window. The
# installed plugin is read from the pad and checked against the new collection:
#   match     write the EFI volume, boot, put the userland in place, boot again
#   mismatch  put the userland in place first, on the running desktop (it restarts only our own jobs, never WindowServer), prove that
#             WindowServer and the plugin it sees did not change, then write the EFI volume: one boot, onto the matched pair
# Each disk boot has the stall capture armed: a kernel that answers the console but not ssh leaves its state and a panic record.
#
# Environment (from install): PIPE_SERIAL, PIPE_PSSH, PIPE_FASTBOOT, PIPE_CONSOLE, PIPE_HIDLOGIN, PIPE_UPGATE, PIPE_SECRET; and
# PIPE_CHAIN, PIPE_SIM=1 for the host simulator only.
set -euo pipefail
export PATH=/opt/homebrew/bin:$HOME/bin:$PATH     # a login session over ssh starts with the system's own
PAD=${1:?usage: pad-install.sh PAD KIT RUN_DIR}; O3=${2:?kit}; RUN_DIR=${3:?run folder}
SER=${PIPE_SERIAL:?}; USER_SER=$(printf '%s' "$SER" | tr a-f A-F)
PSSH=${PIPE_PSSH:?}; FB=${PIPE_FASTBOOT:?}; HIDL=${PIPE_HIDLOGIN:?}; UPG=${PIPE_UPGATE:?}; SECRET=${PIPE_SECRET:?}
SIM=${PIPE_SIM:-0}
if [[ $SIM != 1 && ${PIANO_TEST_NO_REAL_DEVICE:-0} == 1 ]]; then echo 'Host-only mode is active.' >&2; exit 2; fi
con() { case ${PIPE_CONSOLE:?} in *.py) python3 "$PIPE_CONSOLE" "$@" ;; *) "$PIPE_CONSOLE" "$@" ;; esac; }
nap() { [[ $SIM == 1 ]] || sleep "$1"; }
one() { local g=("$@"); [[ ${#g[@]} == 1 && -e ${g[0]} ]] || { echo "STOP: expected exactly one match, got: ${g[*]}" >&2; exit 2; }; echo "${g[0]}"; }
KIT=$(one "$O3"/inst-*); UL=$(one "$O3"/ul-*); CHAIN=${PIPE_CHAIN:-$(one "$KIT"/chain-*-"$PAD".sh)}; KCB=$(one "$O3"/KC-*.bin)
# The stage the pad must run now, which is also the one a refusal returns to: the kit's installed predecessor.
SUM_OLD=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['installed_predecessor']['stage_sums_sha256'])" "$O3/manifest.json")
PRED=${SUM_OLD:0:9}
TAR=$UL/live/userland-update.tar
EXPECTED_STAGE_SUM=$(tar -xOf "$TAR" userland/SHA256SUMS | shasum -a 256 | cut -c1-64)
KUUID=$(dwarfdump --uuid "$(one "$O3"/K-*.macho)" | awk '{print $2; exit}')
[[ $SUM_OLD =~ ^[0-9a-f]{64}$ && $EXPECTED_STAGE_SUM =~ ^[0-9a-f]{64}$ && $KUUID =~ ^[0-9A-F-]{36}$ ]] || { echo "STOP: cannot read the kit's stage sums / kernel UUID" >&2; exit 2; }
mkdir -p "$RUN_DIR"
/usr/bin/caffeinate -u -t 7200 >/dev/null 2>&1 &
CAFF_PID=$!
VCAP=
trap 'kill "$CAFF_PID" $VCAP 2>/dev/null || true' EXIT
exec > >(tee -a "$RUN_DIR/driver.log") 2>&1
echo "== $(date '+%F %T %Z') $PAD disk install: kit $O3 stage ${EXPECTED_STAGE_SUM:0:16} kernel $KUUID"

PS() { timeout "${T:-60}" "$PSSH" "$PAD" "$@"; }
RX() { local b; b=$(printf '%s' "$1" | /usr/bin/base64 | tr -d '\n'); timeout "${T:-900}" "$PSSH" "$PAD" "sudo -S -p '' /bin/bash -c \"\$(echo $b | /usr/bin/base64 -D)\"" < "$SECRET"; }
in_abl() { timeout 10 "$FB" -s "$SER" devices 2>/dev/null | awk -v s="$SER" 'tolower($1)==s && $2=="fastboot" {found=1} END {exit !found}'; }
fb_reboot() { timeout 30 "$FB" -s "$SER" reboot >/dev/null 2>&1 || true; }
stage_sum() { PS 'shasum -a 256 /private/var/piano/userland/SHA256SUMS' 2>/dev/null | awk '{print $1}'; }
NAMP=/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents
VIEWP=/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal
view_sum() { PS "shasum -a 256 $VIEWP" 2>/dev/null | awk '{print $1}'; }
ws_pid() { PS 'pgrep -x WindowServer' 2>/dev/null | tr '\n' ' ' | sed 's/ *$//'; }
# W-165 capture: a disk boot with the kernel alive (the console gadget answers) and no ssh 130 s (boot 1) / 150 s (boot 2) in: console
# ioreg 32 (busy services), usb, spmi, uptime, 10 s, uptime, then panic (0175 keeps the panic log; read with cap_read on the next boot).
cap_stall() {
    local d="$RUN_DIR/capture-$1" n=0; mkdir -p "$d"
    con --serial "$USER_SER" --wait-seconds 20 --capture 10 --log-dir "$d/alive" </dev/null >/dev/null 2>&1 || true
    n=$(cat "$d"/alive/*port0.txt 2>/dev/null | wc -c | tr -d ' ') || n=0; echo "== $(date '+%T') capture $1: console answered with ${n:-0} bytes (retained log)"
    (( ${n:-0} > 0 )) || return 1
    # uptime twice, 10 s apart, before the panic: the record then shows whether the boot's clock advances while it waits
    local c n=0; for c in 'ioreg 32:45' 'usb:10' 'spmi:10' 'uptime:6' 'NAP:10' 'uptime:6' 'panic:8'; do
        if [[ $c == NAP:* ]]; then nap "${c#NAP:}"; continue; fi; n=$((n + 1))
        con --serial "$USER_SER" --wait-seconds 30 --capture "${c##*:}" --send "${c%:*}" --log-dir "$d/send-$n-${c%% *}" </dev/null >/dev/null 2>&1 || true
    done; echo "== $(date '+%T') capture $1: ioreg/usb/spmi/uptime/(10 s)/uptime sent, panic sent ($d)"; return 0; }
cap_read() {
    PS "sudo -S -p '' /usr/sbin/sysctl -n machdep.piano_last_console_tail" < "$SECRET" > "$RUN_DIR/capture-$1/last-console-tail.txt" 2>&1 || true
    echo "== $(date '+%T') capture $1: panic record read, $(wc -c < "$RUN_DIR/capture-$1/last-console-tail.txt") bytes"; }
login() {   # an outer kill-after deadline (the helper's worst case: its wait + 24 SecurityAgent rounds + reads); a timeout is never a login
    local lr=0 dl=${PIPE_HID_DEADLINE:-$(( ${2:-300} + 420 ))}; timeout -k 20 $dl "$HIDL" "$PAD" "$RUN_DIR" "$1" "${2:-300}" > "$RUN_DIR/hid-$1.out" 2>&1 || lr=$?
    (( lr != 124 && lr != 137 )) || echo "== $(date '+%T') HID login $1 TIMED OUT after $dl s (not a login; the callers prove the console user)"
    PS 'nohup /usr/bin/caffeinate -d -u -t 7200 >/dev/null 2>&1 &' >/dev/null 2>&1 || true; }
cuid() { PS 'stat -f %u /dev/console' 2>/dev/null | tr -d ' \r'; }

B6N=$(python3 -I "$O3/scripts/plugin-name.py" --kc "$KCB" --bundle) && [[ $B6N == NativeAdrenoMetal*.bundle && $B6N != NativeAdrenoMetal.bundle ]] || { echo "STOP: the kit's collection does not name its own bundle ('${B6N:-}')" >&2; exit 2; }
pre_esp() {   # the new bundle as it lies on the pad's disk, against the staged rows, the new collection and the new trust cache (host side: the pad has no python)
    local r=$RUN_DIR/pre-esp-root d="private/var/ngpu/app-library/Frameworks/$B6N private/var/ngpu/addons/$B6N"; mkdir -p "$r"
    T=120 PS "cd / && /usr/bin/tar -cf - $d" > "$RUN_DIR/pre-esp.tar" && [[ -s $RUN_DIR/pre-esp.tar ]] || { echo "pre-ESP: the new bundle cannot be read from the pad"; return 1; }
    /usr/bin/tar -xpf "$RUN_DIR/pre-esp.tar" -C "$r" || return 1
    PIANO_USERLAND_NOCHOWN=1 python3 -I "$O3/scripts/verify-abi-plugin-pre-esp.py" --staging "$UL/live/staging" --kc "$KCB" --trust-cache "$(one "$O3"/K-s36p92*.macho.trustcache)" --root "$r" --revert -c 'exit 0' > "$RUN_DIR/pre-esp.txt" 2>&1 || { tail -2 "$RUN_DIR/pre-esp.txt"; return 1; }
    PS "cd / && /usr/bin/find $d -exec /usr/bin/stat -f '%Su:%Sg %N' {} +" > "$RUN_DIR/pre-esp-owners.txt" 2>&1 || return 1
    [[ $(grep -c '^root:wheel private/' "$RUN_DIR/pre-esp-owners.txt") -ge 9 ]] && ! grep -qv '^root:wheel private/' "$RUN_DIR/pre-esp-owners.txt" || { echo "pre-ESP: owners: $(grep -v '^root:wheel ' "$RUN_DIR/pre-esp-owners.txt" | head -2 | tr '\n' ' ')"; return 1; }
    echo "== $(date '+%T') $(tail -1 "$RUN_DIR/pre-esp.txt"); owners root:wheel"; }
ws_bundle() {   # after boot 1: the running WindowServer maps the new bundle (known positive: lsof lists the process's own text)
    local w o; w=$(ws_pid); [[ $w =~ ^[0-9]+$ ]] || { echo "WindowServer pid '$w'"; return 1; }
    T=60 RX "/usr/sbin/lsof -p $w 2>/dev/null | /usr/bin/grep -E 'NativeAdrenoMetal|WindowServer\$|SkyLight' | /usr/bin/awk '{print \$NF}' | /usr/bin/sort -u" > "$RUN_DIR/ws-bundle.txt" 2>&1 || true
    o=$(grep -c "/$B6N/Contents/MacOS/" "$RUN_DIR/ws-bundle.txt" || true); echo "== $(date '+%T') WindowServer $w maps ${o:-0} files of $B6N; of other plugin bundles $(grep 'NativeAdrenoMetal' "$RUN_DIR/ws-bundle.txt" | grep -vc "/$B6N/" || true)"
    [[ ${o:-0} -ge 1 ]]; }
# ---------------------------------------------------------------- the installed system and the ABI pair (nothing is changed)
in_abl && { echo "STOP: $PAD is already in ABL: boot the installed system first so its live stage can be verified." >&2; exit 2; }
LIVE_SUM=$(stage_sum) || true
K0=$(PS 'sysctl -n kern.uuid' 2>/dev/null | tr -d ' \r' || true); echo "pre-install $PAD: stage_sums=$LIVE_SUM kernel=$K0"
[[ $LIVE_SUM == "$SUM_OLD" ]] || { echo "STOP: pre-install stage '$LIVE_SUM' is not the kit's installed predecessor ($SUM_OLD): nothing changed" >&2; exit 2; }
BI=NativeAdrenoMetal.bundle; w0=$(ws_pid); if T=60 RX "/usr/sbin/lsof -p $w0 2>/dev/null | /usr/bin/grep -c '/$B6N/Contents/MacOS/'" 2>/dev/null | grep -qE '^[1-9]'; then BI=$B6N; fi; echo "installed plugin in use: $BI"
NAMP=/private/var/ngpu/app-library/Frameworks/$BI/Contents; VIEWP=/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/$BI/Contents/MacOS/NativeAdrenoMetal
IN=$RUN_DIR/installed-nam/$BI/Contents; mkdir -p "$IN/MacOS"
for f in MacOS/NativeAdrenoMetal MacOS/libpiano_a830_direct.dylib Info.plist; do
    PS "cat $NAMP/$f" > "$IN/$f" && [[ -s $IN/$f ]] || { echo "STOP: cannot read the installed $NAMP/$f: nothing changed" >&2; exit 2; }; done
arc=0; python3 "$O3/scripts/check-gpu-abi-match.py" --kc "$KCB" --nam "$RUN_DIR/installed-nam/$BI" > "$RUN_DIR/abi-installed.txt" 2>&1 || arc=$?
case $arc in 0) PAIR=match;; 1) PAIR=mismatch;; *) echo "STOP: the installed-userland ABI read failed (rc=$arc): $(tail -1 "$RUN_DIR/abi-installed.txt")" >&2; exit 2;; esac
echo "ABI-PAIR new KC vs INSTALLED userland: $PAIR ($(tail -1 "$RUN_DIR/abi-installed.txt" | cut -c1-200)) -> path $([[ $PAIR == mismatch ]] && echo STAGE-FIRST || echo MATCH)"

# ---------------------------------------------------------------- the userland push (both paths), its verdict, the rollback push
SPOOL=""
spool_up() {
    SPOOL=$(PS 'umask 077; mktemp -d /private/tmp/piano-ul-s36p92.XXXXXXXX')
    [[ $SPOOL =~ ^/private/tmp/piano-ul-s36p92\.[[:alnum:]]{8}$ ]] || { echo "STOP: bad spool $SPOOL" >&2; exit 1; }
    local st; st=$(mktemp -d "$RUN_DIR/ul-xfer.XXXXXX"); mkdir -p "$st/live" "$st/rollback"
    cp -c "$UL/live/apply-update.sh" "$TAR" "$st/live/"
    cp -c "$KIT/pad-side/revert-userland-kit.sh" "$st/"
    cp -c "$KIT/rollback-userland/$PAD/"{apply-update.sh,userland-update.tar,install-rollback.sh} "$st/rollback/"
    (cd "$st" && shasum -a 256 live/apply-update.sh live/userland-update.tar revert-userland-kit.sh rollback/apply-update.sh rollback/userland-update.tar rollback/install-rollback.sh > SHA256SUMS)
    tar -cf - -C "$st" . | T=300 PS "tar -xpf - -C '$SPOOL' && cd '$SPOOL' && shasum -a 256 -c SHA256SUMS"
    rm -f "$st"/live/{apply-update.sh,userland-update.tar} "$st"/rollback/{apply-update.sh,userland-update.tar,install-rollback.sh} "$st"/{revert-userland-kit.sh,SHA256SUMS}; rmdir "$st/live" "$st/rollback" "$st" || true; }
# pad side, as root: apply, then wait until the stage is TARGET, the install lock is free (the detached worker ended) and live.log has its
# end line; print the whole live.log (this apply's own: apply-update truncates it). 
apply_script() {   # $1 the apply command, $2 target stage sum
    cat <<EOF
set -euo pipefail
STATE=/private/var/db/piano-userland; STAGE=/private/var/piano/userland
idle() { [[ ! -e \$STATE/install.lock ]] || (exec 9>>"\$STATE/install.lock"; /usr/bin/lockf -s -t 0 9 /usr/bin/true); }
wait_idle() { local dl=\$((SECONDS + 300)); until idle; do (( SECONDS < dl )) || return 1; sleep 2; done; }
wait_idle || { echo "pad: the install lock stayed held 300 s before the apply"; exit 1; }
$1
dl=\$((SECONDS + 900))
while (( SECONDS < dl )); do
    if [[ \$(/usr/bin/shasum -a 256 "\$STAGE/SHA256SUMS" | /usr/bin/cut -d " " -f 1) == "$2" ]] && idle &&
       /usr/bin/grep -qE "startup handoff complete|^piano-userland: --live done:" "\$STATE/live.log" 2>/dev/null; then
        /bin/cat "\$STATE/live.log"; /bin/sync; exit 0
    fi
    sleep 2
done
echo "pad: stage \$(/usr/bin/shasum -a 256 "\$STAGE/SHA256SUMS" | /usr/bin/cut -c1-16) after 900 s (want ${2:0:16})"; /usr/bin/tail -n 40 "\$STATE/live.log" >&2 || true
exit 1
EOF
}
# host side: OK | GUI-DEFERRED (the only failures are gui-domain bootstraps: accepted, recorded) | FAIL
live_verdict() {   # $1 live.log copy, $2 tag. the LAST "startup handoff complete" line is the verdict
    local last bad gui; last=$(grep -E 'startup handoff complete' "$1" | tail -1)
    gui=$(grep -E 'launchctl bootstrap gui/[0-9]+ failed' "$1" || true)
    if [[ -n $last ]]; then
        if [[ $last =~ \(live:\ ok(\ on\ the\ second\ run)?\;\ files\ and\ stage\ both\  ]]; then
            [[ $last == *"on the second run"* ]] && grep -iE 'failed|could not' "$1" | grep -v 'startup handoff complete' > "$RUN_DIR/live-$2-first-run-failures.txt" || true
            [[ -n $gui ]] && { printf '%s\n' "$gui" > "$RUN_DIR/live-$2-gui-deferred.txt"; echo GUI-DEFERRED; return; }
            echo OK; return; fi
        if [[ $last =~ \(live:\ failed[^\;]*\;\ files\ and\ stage\ both\  ]]; then   # files and stage agree, the live start failed
            bad=$(grep -iE 'failed|could not' "$1" | grep -vE -e '--live done: failed' -e 'startup handoff complete' -e 'launchctl bootstrap gui/[0-9]+ failed' || true)
            if [[ -z $bad && -n $gui ]]; then printf '%s\n' "$gui" > "$RUN_DIR/live-$2-gui-deferred.txt"; echo GUI-DEFERRED; return; fi
        fi
        printf '%s\n' "$last" > "$RUN_DIR/live-$2-failures.txt"; echo FAIL; return   # failed, publish failed, N files differ
    fi
    # legacy logs (no handoff line): the --live line
    grep -qE -- '--live done:' "$1" || { echo FAIL; return; }
    bad=$(grep -iE 'failed|could not' "$1" | grep -vE -e '--live done: failed' -e 'launchctl bootstrap gui/[0-9]+ failed' || true)
    if [[ -n $bad ]]; then echo FAIL; printf '%s\n' "$bad" > "$RUN_DIR/live-$2-failures.txt"; return; fi
    if [[ -n $gui ]]; then printf '%s\n' "$gui" > "$RUN_DIR/live-$2-gui-deferred.txt"; echo GUI-DEFERRED; return; fi
    grep -qE -- '--live done: ok' "$1" && { echo OK; return; }; echo FAIL; }
push_userland() {   # $1 tag: the forward push; ends with files and stage = the kit's, or exit 1 (lock held)
    local v
    [[ -n $SPOOL ]] || spool_up
    T=1200 RX "$(apply_script "sh \"$SPOOL/live/apply-update.sh\" \"$SPOOL/live/userland-update.tar\"" "$EXPECTED_STAGE_SUM")" > "$RUN_DIR/userland-apply-$1.log" 2>&1 \
        || { echo "STOP: the userland push did not reach stage ${EXPECTED_STAGE_SUM:0:16} ($RUN_DIR/userland-apply-$1.log)" >&2; return 1; }
    v=$(live_verdict "$RUN_DIR/userland-apply-$1.log" "$1"); echo "== $(date '+%T') userland push $1: stage ${EXPECTED_STAGE_SUM:0:16}, live verdict $v"
    [[ $v != FAIL ]] || { echo "STOP: the live install reported failures other than gui-domain bootstraps ($RUN_DIR/live-$1-failures.txt)" >&2; return 1; }
    [[ $v != GUI-DEFERRED ]] || echo "RECORDED: gui-domain bootstraps failed and are deferred to the next login ($RUN_DIR/live-$1-gui-deferred.txt)"
    PS 'test "$(stat -f %u /dev/console)" -ge 501' 2>/dev/null || echo "RECORDED: console uid $(cuid) at the push (agents load at the next login)"; }
revert_userland() {   # the kit's rollback set; ends with stage = SUM_OLD or exit 1 (lock held)
    local v
    [[ -n $SPOOL ]] || spool_up
    T=1200 RX "$(apply_script "/bin/sh \"$SPOOL/revert-userland-kit.sh\" \"$SPOOL/rollback\"" "$SUM_OLD")" > "$RUN_DIR/userland-revert.log" 2>&1 \
        || { echo "FATAL: the userland revert did not reach stage ${SUM_OLD:0:16} ($RUN_DIR/userland-revert.log): $PAD state unknown, lock held" >&2; exit 1; }
    v=$(live_verdict "$RUN_DIR/userland-revert.log" revert); echo "== $(date '+%T') userland revert: stage ${SUM_OLD:0:16}, live verdict $v"; }
micns_remove() {
    RX 'set -euo pipefail
D=/Library/Audio/Plug-Ins/HAL/PianoMicNS.driver
if [[ -e $D || -L $D ]]; then R=/private/var/tmp/PianoMicNS.driver.removed-$(date +%s); /bin/mv "$D" "$R"; echo "renamed $D to $R"; else echo "$D was absent"; fi
test ! -e "$D"
F=/Library/Preferences/com.unixnu.piano.startup-migrated
if [[ -f $F ]]; then /bin/cp -p "$F" "/private/var/tmp/startup-migrated.before-$(date +%s)"; echo "startup-migrated before: $(/usr/bin/grep -cE "piano-osk-watch|piano-passd-policy" "$F" || true) lines of the two tasks"; /usr/bin/sed -E "/gui\/501.*com\.unixnu\.piano-(osk-watch|passd-policy)/d" "$F" > "$F.new"; /bin/cat "$F.new" > "$F"; /bin/mv "$F.new" /private/var/tmp/startup-migrated.new-$(date +%s); fi' > "$RUN_DIR/pianomicns-remove.log" 2>&1 || { echo "STOP: PianoMicNS removal failed" >&2; return 1; }; }
refuse_reverted() {   # $1 reason: before the ESP write; revert, prove clean predecessor (files/stage AND the bindfs view = V0, ), release the lock (rc 2)
    echo "REFUSED before the ESP write: $1"; revert_userland
    local s v b0 b w i; s=$(stage_sum); [[ $s == "$SUM_OLD" ]] || { echo "FATAL: after the revert the stage is '$s', not the predecessor $PRED: lock held" >&2; exit 1; }
    v=$(view_sum)
    if [[ -z ${V0:-} || $v != "$V0" ]]; then
        echo "== $(date '+%T') after the revert the bindfs view is ${v:0:16}, not the installed plugin ${V0:0:16}: one orderly reboot on the unchanged ESP"
        b0=$(T=10 PS 'sysctl -n kern.bootsessionuuid' 2>/dev/null | tr -d ' \r'); RX '/sbin/shutdown -r now' >/dev/null 2>&1 || true
        b=""; for i in $(seq 1 60); do nap 5; b=$(T=10 PS "test \"\$(sysctl -n kern.uuid)\" = ${K0:-none} && sysctl -n kern.bootsessionuuid" 2>/dev/null | tr -d ' \r' || true); [[ -n $b && $b != "$b0" ]] && break; b=""; done
        [[ -n $b ]] || { echo "FATAL: no ssh on the installed kernel ${K0:-?} within 300 s of the orderly reboot after the revert: lock held" >&2; exit 1; }
        login revert 300; s=$(stage_sum); v=$(view_sum); w=$(ws_pid)
        [[ $s == "$SUM_OLD" && $v == "${V0:-x}" && $w =~ ^[0-9]+$ ]] || { echo "FATAL: after the reboot stage ${s:0:16} view ${v:0:16} (want ${V0:0:16}) WindowServer '$w': not provably clean $PRED: lock held" >&2; exit 1; }
        echo "== $(date '+%T') after the reboot: stage ${s:0:16}, view ${v:0:16} = the installed plugin, WindowServer $w"
    fi
    echo "== $(date '+%F %T') $PAD REFUSED (clean installed $PRED: stage ${SUM_OLD:0:16}, no ESP / boot_a write): $1"; exit 2; }

# ---------------------------------------------------------------- disk boots
park() {
    "$UPG" "$PSSH" "$PAD" || true
    PS '/bin/sync' || true
    if ! in_abl; then
        con --serial "$USER_SER" --capture 10 --send 'reset fastboot' --log-dir "$RUN_DIR/park" </dev/null >/dev/null 2>&1 || true
        local dl=$((SECONDS + 120)); until in_abl; do (( SECONDS < dl )) || { echo "STOP: $PAD did not reach ABL fastboot within 120 s" >&2
            # on STAGE-FIRST the pad holds the installed kernel with the new userland published: revert while ssh still answers
            if [[ ${PAIR:-} == mismatch ]] && T=10 PS 'echo ok' >/dev/null 2>&1; then refuse_reverted "the park did not reach ABL fastboot"; fi
            echo "STOP: no ssh either: lock held. The old collection still loads its own installed bundle, so a disk boot of the old ESP is safe" >&2; exit 1; }; nap 2; done
    fi; echo "== $(date '+%T') $PAD confirmed in ABL fastboot"; }
BOOT_SESSION=""
disk_boot() {   # $1 tag, $2 capture threshold s, $3 previous session ("" = boot 1 after the chain): ssh on the kit's kernel, capture armed
    local tag=$1 thr=$2 prev=$3 dl=$((SECONDS + 300)) t0=$SECONDS capd=0 cpid b
    [[ $SIM != 1 ]] || thr=${PIPE_SIM_CAP_AFTER:-$thr}   # host test only: the capture threshold in seconds of the simulated boot
    con --serial "$USER_SER" --wait-seconds 240 --capture 120 --log-dir "$RUN_DIR/$tag-console" </dev/null >/dev/null 2>&1 & cpid=$!
    BOOT_SESSION=""
    while :; do
        b=$(T=10 PS "test \"\$(sysctl -n kern.uuid)\" = $KUUID && sysctl -n kern.bootsessionuuid" 2>/dev/null || true)
        if [[ -n $b && $b != "$prev" ]]; then BOOT_SESSION=$b; break; fi
        (( SECONDS < dl )) || break
        if (( capd == 0 && SECONDS - t0 >= thr )); then wait "$cpid" 2>/dev/null || true; if cap_stall "$tag"; then capd=1; dl=$((SECONDS + 330)); fi; fi
        if in_abl; then fb_reboot; nap 8; fi
        nap 5; [[ $SIM != 1 ]] || sleep 0.2
    done
    wait "$cpid" 2>/dev/null || true
    [[ -n $BOOT_SESSION ]] || { echo "STOP: $PAD did not answer ssh on kernel $KUUID ($tag; capture taken: $capd)" >&2; exit 1; }
    (( capd == 0 )) || cap_read "$tag"
    local up i; for i in $(seq 1 24); do
        up=$(PS 'echo $(( $(date +%s) - $(sysctl -n kern.boottime | sed -E "s/^\{ sec = ([0-9]+),.*/\1/") ))' 2>/dev/null || echo 0); (( up >= 120 )) && break; nap 6; done
    echo "== $(date '+%T') $PAD up on kernel $KUUID from disk ($tag, session $BOOT_SESSION)"; }

if [[ $PAIR == mismatch ]]; then
    # ============================================================ STAGE-FIRST (design A): no mismatch boot
    u=$(cuid); if ! [[ $u =~ ^[0-9]+$ ]] || (( u < 501 )); then login pre 300; u=$(cuid); fi
    [[ $u =~ ^[0-9]+$ ]] && (( u >= 501 )) || { echo "STOP: console uid '$u' after one HID login: stage-first needs the logged-in desktop: nothing changed" >&2; exit 2; }
    W0=$(ws_pid); V0=$(view_sum); F0=$(PS "shasum -a 256 $NAMP/MacOS/NativeAdrenoMetal" 2>/dev/null | awk '{print $1}')
    [[ $W0 =~ ^[0-9]+$ ]] || { echo "STOP: WindowServer pid '$W0' (need exactly one): nothing changed" >&2; exit 2; }
    [[ -n $V0 && $V0 == "$F0" ]] || { echo "STOP: the bindfs view ($V0) is not the installed plugin ($F0) before the push: nothing changed" >&2; exit 2; }
    echo "== $(date '+%T') STAGE-FIRST on installed $PRED: console uid $u, WindowServer $W0, plugin view ${V0:0:16} = installed file"
    push_userland stage || refuse_reverted "the userland push failed"
    micns_remove || refuse_reverted "PianoMicNS removal failed"
    W1=$(ws_pid); V1=$(view_sum); S1=$(stage_sum)
    pre_esp > "$RUN_DIR/pre-esp-verdict.txt" 2>&1 || { cat "$RUN_DIR/pre-esp-verdict.txt"; refuse_reverted "the new bundle on the pad's disk is not the kit's"; }; cat "$RUN_DIR/pre-esp-verdict.txt"
    echo "WINDOW-CHECK WindowServer $W0 -> $W1; plugin view ${V0:0:16} -> ${V1:0:16}; stage ${S1:0:16}" | tee "$RUN_DIR/window-check.txt"
    [[ $S1 == "$EXPECTED_STAGE_SUM" ]] || refuse_reverted "stage after the push is '$S1', not the kit's"
    [[ $W1 == "$W0" ]] || refuse_reverted "WindowServer pid changed $W0 -> $W1 between the push and the reboot"
    [[ $V1 == "$V0" ]] || refuse_reverted "the bindfs plugin view changed ${V0:0:16} -> ${V1:0:16} (new GPU clients would get the new plugin under the installed kernel)"
    park
    /bin/bash "$CHAIN" install | tee "$RUN_DIR/install.log" || { echo "STOP: chain install failed: lock held. Unless install.log shows the ESP written and read back the pad holds the old kernel; both bundles are on disk, so either kernel loads its own" >&2; exit 1; }
    disk_boot boot1 130 ""
    s=$(stage_sum); [[ $s == "$EXPECTED_STAGE_SUM" ]] || { echo "STOP: boot 1 stage '$s' is not the kit's: lock held" >&2; exit 1; }
    login boot1 300
    ws_bundle || { nap 20; ws_bundle || { echo "STOP: after boot 1 WindowServer does not map $B6N ($RUN_DIR/ws-bundle.txt): lock held" >&2; exit 1; }; }
else
    # ============================================================ MATCH: the EFI volume first
    park
    /bin/bash "$CHAIN" install | tee "$RUN_DIR/install.log" || { echo "STOP: chain install failed: lock held" >&2; exit 1; }
    disk_boot boot1 130 ""; B1=$BOOT_SESSION
    login boot1 300
    push_userland boot1 || exit 1
    micns_remove || exit 1
    echo "== $(date '+%T') rebooting $PAD to activate the userland"
    RX '/sbin/shutdown -r now' >/dev/null 2>&1 || true
    disk_boot boot2 150 "$B1"
    login boot2 300
    ws_bundle || { nap 20; ws_bundle || { echo "STOP: after boot 2 WindowServer does not map $B6N: lock held" >&2; exit 1; }; }
    ns=$(PS "shasum -a 256 $NAMP/MacOS/NativeAdrenoMetal" | awk '{print $1}'); [[ $ns == "$(shasum -a 256 "$O3/metal/$B6N/Contents/MacOS/NativeAdrenoMetal" | cut -c1-64)" ]] || { echo "STOP: the installed plugin is ${ns:0:16}, not the kit's: lock held" >&2; exit 1; }
fi
verify_cap() {   # the kit's verify reboots once with no capture: arm disk_boot's capture (W-165 sequence, panic read) on that boot
    local b1 i; for i in $(seq 1 1500); do grep -q -- '-- cold reboot' "$RUN_DIR/verify.log" 2>/dev/null && break; sleep 2; done
    grep -q -- '-- cold reboot' "$RUN_DIR/verify.log" 2>/dev/null || return 0
    b1=$(grep -oE "== verify $PAD TAG [^ ]+ boot [0-9A-Fa-f-]+" "$RUN_DIR/verify.log" | awk '{print $NF}' | tail -1)
    ( disk_boot verify 130 "$b1" ) > "$RUN_DIR/verify-capture.log" 2>&1 || true; }
: > "$RUN_DIR/verify.log"; verify_cap & VCAP=$!
vrc=0; /bin/bash "$CHAIN" verify | tee "$RUN_DIR/verify.log" || vrc=$?
grep -q -- '-- cold reboot' "$RUN_DIR/verify.log" || kill $VCAP 2>/dev/null || true     # it ended before its reboot: nothing to capture
for i in $(seq 1 120); do kill -0 $VCAP 2>/dev/null || break; sleep 2; done; kill $VCAP 2>/dev/null || true; wait $VCAP 2>/dev/null || true; VCAP=
echo "== $(date '+%T') verify reboot capture: $(grep -E 'capture verify|up on kernel' "$RUN_DIR/verify-capture.log" 2>/dev/null | tr '\n' ' ' | cut -c1-200)"
[[ $vrc == 0 ]] || { echo "STOP: chain verify failed: lock held" >&2; exit 1; }
login final 60
PS 'test ! -e /Library/Audio/Plug-Ins/HAL/PianoMicNS.driver' && echo "PianoMicNS.driver absent on the installed system" \
    || echo "WARN: /Library/Audio/Plug-Ins/HAL/PianoMicNS.driver is present after the install"
echo "== $(date '+%F %T %Z') $PAD DISK INSTALL + VERIFY PASS (path $([[ $PAIR == mismatch ]] && echo STAGE-FIRST || echo MATCH)): $RUN_DIR =="
