#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# pad-gate.sh PAD KERNEL STAGE BUNDLE OUT: the short installed gate, once, on the running installed system.
# KERNEL: UUID; STAGE: sha256 of the installed userland's SHA256SUMS; BUNDLE: the GPU plugin folder WindowServer must map.
# Exit 0: every critical row passed and none failed. The measured rows are the private row scripts (PIPE_ROWS) against the
# numbers kept for this pad (PIPE_ROW_BASE).
set -uo pipefail
PAD=${1:?usage: pad-gate.sh PAD KERNEL STAGE BUNDLE OUT}; NEW=${2:?}; WANT=${3:?}; BUNDLE=${4:?}; OUT=${5:?}
mkdir -p "$OUT"; : > "$OUT/rows.txt"
source "$(dirname "$0")/pad.sh"      # U/R ssh with SSH_OPTS: -o ConnectTimeout=8 -o ServerAliveInterval=4 -o ServerAliveCountMax=3
trap uncapture EXIT
CRITICAL="cpus kernel stage bundle windowserver panic open-refused smmu gpu-recoveries usb-D1 th-i-limits storage
          wifi-P0-state wifi-P1-known-positive wifi-P6-download sleep-R5-all-back usb-net-wake"

rows() {
    SESSION_PID=$PIPE_LOCK_PID CON94="$OUT/console-gate" BASE94="$PIPE_ROW_BASE" R94_WIFI=new SLEEPS94=1 TRIP_RULE=95 \
        bash "$PIPE_ROWS/r94.sh" "$PAD" "$OUT/r94" new "$@" 2>>"$OUT/r94.err" | grep '^ROW' >> "$OUT/rows.txt"; }
shell() {   # the console port answers; its base is the pad's kept number
    local base; base=$(sed -nE 's/^ROW INFO usb-shell-base:.* ms median ([0-9.]+).*/\1/p' "$PIPE_ROW_BASE/rows.out" | tail -1)
    SHELL_N=$1 python3 -B "$PIPE_ROWS/shell94.py" "$PAD" "$OUT/shell-$2" product "$base" 2>>"$OUT/shell.err" | grep '^ROW' | tail -1 >> "$OUT/rows.txt"; }

login gate || row FAIL desktop "uid, WindowServer, Finder: $(desktop)"
T=120 R '
boot=$(sysctl -n kern.boottime | sed -E "s/^\{ sec = ([0-9]+),.*/\1/"); reports=/Library/Logs/DiagnosticReports
echo "kernel $(sysctl -n kern.uuid) $(sysctl -n kern.bootargs | grep -c piano-reset-after=)"
echo "cpus $(sysctl -n hw.activecpu) of $(sysctl -n hw.ncpu)"
echo "stage $(shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -c1-64)"
ws=$(pgrep -x WindowServer); start=$(date -j -f "%a %b %e %T %Y" "$(ps -o lstart= -p $ws | xargs)" +%s)
echo "ws-after $((start - boot))"
echo "ws-reports $(find $reports -maxdepth 1 -name "WindowServer*" -newermt "@$boot" | wc -l | xargs)"
echo "panics $(find $reports -maxdepth 1 -name "*panic*" -newermt "@$boot" | wc -l | xargs)"
echo "reports $(find $reports -maxdepth 1 | wc -l | xargs)"
lsof -p $ws 2>/dev/null > /private/tmp/piano-gate-lsof.$$
echo "ws-text $(grep -c SkyLight /private/tmp/piano-gate-lsof.$$)"
echo "plugins $(grep -oE "[^/ ]*NativeAdrenoMetal[^/ ]*[.]bundle/Contents/MacOS/" /private/tmp/piano-gate-lsof.$$ | sort -u | tr "\n" " ")"
rm -f /private/tmp/piano-gate-lsof.$$
echo "gpu-lines $(dmesg | grep -c "PianoA830: ")"
echo "refused $(dmesg | grep -c "GPU open refused")"
echo "faults $(dmesg | grep -c "SMMU fault: fsr")"
echo "recoveries $(sysctl -n machdep.piano_gpu_recovery | grep -oE "recoveries [0-9]+" | head -1 | cut -d" " -f2)"' > "$OUT/state.txt" 2>&1
is() { sed -nE "s/^$1 //p" "$OUT/state.txt" | head -1; }
judge() { [[ $2 == "$3" ]] && row PASS "$1" "$2" || row FAIL "$1" "${2:-not read}, want $3"; }
judge kernel "$(is kernel)" "$NEW 0"                      # 0: booted from the disk
judge cpus "$(is cpus)" '8 of 8'
judge stage "$(is stage)" "$WANT"
if [[ $(is ws-text) =~ ^[1-9] ]]; then judge bundle "$(is plugins)" "$BUNDLE/Contents/MacOS/ "; else row VOID bundle 'the open files of WindowServer were not read'; fi
a=$(is ws-after); [[ $a =~ ^[0-9]+$ ]] && ((a < 90)) && [[ $(is ws-reports) == 0 ]] && row PASS windowserver "one start, $a s after the boot" || row FAIL windowserver "started ${a:-?} s after the boot, reports $(is ws-reports)"
[[ $(is reports) =~ ^[1-9] ]] && judge panic "$(is panics)" 0 || row VOID panic 'the report folder was not read'
if [[ $(is gpu-lines) =~ ^[1-9] ]]; then judge open-refused "$(is refused)" 0; judge smmu "$(is faults)" 0; else row VOID gpu-log 'no PianoA830 line in dmesg'; fi
judge gpu-recoveries "$(is recoveries)" 0

shell 20 first
capture gate; nap 6
rows conf timebase storage wifi:P0,P3,P1,P6,P7
net=$(bash "$PIPE_ROWS/sleepnet.sh" "$PAD" start 60 900)
if [[ $net == *NET-ON* ]]; then
    rows sleep; rows wifi:SCHK
    bash "$PIPE_ROWS/sleepnet.sh" "$PAD" stop > "$OUT/net.txt" 2>&1
    judge usb-net-wake "$(kernel)" "$NEW"
    uncapture; shell 10 after-wake
else row VOID sleep-R5-all-back "no timed wake, no sleep: ${net:0:120}"; fi
python3 -I "$PIPE_ROWS/wjudge.py" "$OUT/rows.txt"

missing=""
for name in $CRITICAL; do grep -q "^ROW PASS $name:" "$OUT/rows.txt" || missing="$missing $name"; done
failed=$(grep '^ROW FAIL' "$OUT/rows.txt" | cut -d: -f1 | cut -d' ' -f3 | sort -u | tr '\n' ' ')
echo "GATE $([[ -z $missing$failed ]] && echo PASS || echo RED): $(grep -c '^ROW PASS' "$OUT/rows.txt") passed${failed:+; failed: $failed}${missing:+; without a pass:$missing}" | tee "$OUT/verdict.txt"
[[ -z $missing$failed ]]
