#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# pad-smoke.sh PAD IMAGE NEW_KERNEL INSTALLED_KERNEL OUT: a new kernel from RAM. PIPE_TRIAL=1: the 90 s trial (rows boot, cpus and
# desktop only; the image resets itself to the bootloader at 90 s). Without it: the ten-minute smoke (boot, cpus, sound, wifi,
# display, sleep). The installed system is booted again whatever they say.
# PIPE_DESKTOP=0: the installed userland speaks the older GPU ABI, so this boot has no desktop: desktop (or display and sleep) not run.
# Exit 0: every row passed. 1: a row did not. Both with the pad back on its installed system. 9: it is not back.
set -uo pipefail
PAD=${1:?usage: pad-smoke.sh PAD IMAGE NEW_KERNEL INSTALLED_KERNEL OUT}; IMAGE=${2:?}; NEW=${3:?}; OLD=${4:?}; OUT=${5:?}
mkdir -p "$OUT"; : > "$OUT/rows.txt"
source "$(dirname "$0")/pad.sh"
export KNOB95=skip      # the login helper's interim trip setting is for installed systems; a RAM boot keeps the image's own
trap uncapture EXIT

back() {
    local code=$1
    uncapture
    to_fastboot back || to_fastboot back-again || { log "$PAD does not reach its bootloader"; exit 9; }
    from_disk "$OLD" || { log "$PAD does not answer on its installed kernel $OLD"; exit 9; }
    [[ $code == 0 ]] || R 'sysctl -n machdep.piano_last_console_tail' > "$OUT/last-console-tail.txt" 2>&1
    unset KNOB95; login back
    has_desktop || { log "$PAD is on its installed kernel without a desktop: $(desktop)"; exit 9; }
    exit "$code"; }
rows() {   # the measured rows of the private row scripts
    PATH=$PATH SESSION_PID=$PIPE_LOCK_PID CON94="$OUT/console-smoke" BASE94="$PIPE_ROW_BASE" R94_WIFI=new SLEEPS94=1 TRIP_RULE=95 \
        timeout 700 bash "$PIPE_ROWS/r94.sh" "$PAD" "$OUT/r94" new "$@" 2>>"$OUT/r94.err" | grep '^ROW' >> "$OUT/rows.txt"; }

[[ $(kernel) == "$OLD" ]] || { log "$PAD runs $(kernel), not its installed kernel $OLD: nothing done"; exit 1; }
if [[ ${PIPE_TRIAL:-0} == 1 ]]; then
    # 90 s trial: desktop and 8 CPUs only; the image was built with piano-reset-after=90 and resets itself to ABL.
    to_fastboot smoke || { row FAIL boot 'the bootloader was not reached'; back 1; }
    capture smoke; start=$SECONDS
    timeout 600 "$PIPE_FASTBOOT" -s "$SER" boot "$IMAGE" > "$OUT/fastboot.txt" 2>&1 || { row FAIL boot "fastboot boot: $(tail -1 "$OUT/fastboot.txt")"; back 1; }
    a=""
    for i in $(seq "$(tries 120)"); do
        a=$(T=10 U 'echo "$(sysctl -n kern.uuid) $(sysctl -n kern.bootargs | grep -c piano-reset-after=) $(sysctl -n hw.activecpu)"' 2>/dev/null | tr -d '\r')
        [[ -n $a ]] && break
        nap 3
    done
    [[ $a == "$NEW 1 "* ]] || { row FAIL boot "want kernel $NEW from RAM, got [${a:-no answer in 6 min}]"; back 1; }
    row PASS boot "ssh after $((SECONDS - start)) s"
    [[ $a == *' 8' ]] && row PASS cpus '8 of 8' || row FAIL cpus "${a##* } of 8"
    if [[ ${PIPE_DESKTOP:-1} == 1 ]]; then
        login smoke; if has_desktop; then row PASS desktop 'uid, WindowServer, Finder'; else row FAIL desktop "uid, WindowServer, Finder: $(desktop)"; fi
    else row INFO desktop 'not run: the GPU ABI changes with this build'; fi
    need='boot cpus'; [[ ${PIPE_DESKTOP:-1} != 1 ]] || need="$need desktop"
    missing=""; for name in $need; do grep -q "^ROW PASS $name:" "$OUT/rows.txt" || missing="$missing $name"; done
    if [[ -n $missing ]] || grep -q '^ROW FAIL' "$OUT/rows.txt"; then
        log "trial not passed:${missing:-} $(grep '^ROW FAIL' "$OUT/rows.txt" | cut -d: -f1 | cut -d' ' -f3 | tr '\n' ' ')"; back 1
    fi
    dl=$((SECONDS + 120))
    until in_fastboot; do (( SECONDS < dl )) || { row FAIL boot 'the RAM image did not reset to ABL within 120 s'; back 1; }; nap 5; done
    log "$PAD RAM trial passed and reset to ABL ($((SECONDS - start)) s)"
    back 0
fi
to_fastboot smoke || { row FAIL boot 'the bootloader was not reached'; back 1; }
capture smoke; start=$SECONDS
timeout 600 "$PIPE_FASTBOOT" -s "$SER" boot "$IMAGE" > "$OUT/fastboot.txt" 2>&1 || { row FAIL boot "fastboot boot: $(tail -1 "$OUT/fastboot.txt")"; back 1; }
a=""
for i in $(seq "$(tries 120)"); do
    a=$(T=10 U 'echo "$(sysctl -n kern.uuid) $(sysctl -n kern.bootargs | grep -c piano-reset-after=) $(sysctl -n hw.activecpu)"' 2>/dev/null | tr -d '\r')
    [[ -n $a ]] && break
    nap 3
done
[[ $a == "$NEW 1 "* ]] || { row FAIL boot "want kernel $NEW from RAM, got [${a:-no answer in 6 min}]"; back 1; }
row PASS boot "ssh after $((SECONDS - start)) s"
boot=$(session)
[[ $a == *' 8' ]] && row PASS cpus '8 of 8' || row FAIL cpus "${a##* } of 8"
if [[ ${PIPE_DESKTOP:-1} == 1 ]]; then login smoke; has_desktop || row FAIL desktop "uid, WindowServer, Finder: $(desktop)"; fi

amps() { T=20 R 'sysctl -n machdep.piano_audio_amps' 2>/dev/null | tr '\n' ' '; }
starts() { sed -nE 's/.* starts ([0-9]+) failed ([0-9]+) .*/\1 \2/p' <<< "$1"; }
before=$(starts "$(amps)")
T=120 U 'for i in 1 2 3 4 5; do afplay -v 0.1 /System/Library/Sounds/Tink.aiff || echo BAD; sleep 5; done; echo PLAYED' > "$OUT/sound.txt" 2>&1
line=$(amps); after=$(starts "$line")
if [[ -z $before || -z $after ]]; then row FAIL sound "the amplifier counters were not read: ${line:0:160}"
elif grep -q PLAYED "$OUT/sound.txt" && ! grep -q BAD "$OUT/sound.txt" && ((${after% *} >= ${before% *} + 5)) && [[ ${after#* } == "${before#* }" && $line == *'usable 0xf'* ]]; then
    row PASS sound "starts $before -> $after (starts, failed)"
else row FAIL sound "starts $before -> $after (starts, failed); ${line:0:60}"; fi

rows wifi:P0,P6
python3 -I "$PIPE_ROWS/wjudge.py" "$OUT/rows.txt"
need='boot cpus sound wifi-P0-state wifi-P6-download'
if [[ ${PIPE_DESKTOP:-1} == 1 ]]; then
    need="$need display sleep-R5-all-back"
    U pmset\ displaysleepnow >/dev/null 2>&1; nap 15; login display
    a=$(U 'echo "$(sysctl -n machdep.piano_dpu_idle_state | tr " " "\n" | grep -m1 ^display=)"' 2>/dev/null | word)
    [[ $a == display=on ]] && has_desktop && row PASS display 'off, then on with the desktop' || row FAIL display "after off and on: [$a], $(desktop)"
    net=$(bash "$PIPE_ROWS/sleepnet.sh" "$PAD" start 60 900)      # a full wake after 60 s, whatever else happens
    if [[ $net == *NET-ON* ]]; then rows sleep; bash "$PIPE_ROWS/sleepnet.sh" "$PAD" stop > "$OUT/net.txt" 2>&1; else row FAIL sleep "no timed wake, no sleep: ${net:0:120}"; fi
else
    row INFO display 'not run: no desktop on this pair'; row INFO sleep 'not run: no desktop on this pair'
fi
[[ $(session) == "$boot" ]] && row PASS same-boot 'no reset in the smoke' || row FAIL same-boot 'the RAM boot ended during the smoke'

missing=""
for name in $need; do grep -q "^ROW PASS $name:" "$OUT/rows.txt" || missing="$missing $name"; done
[[ -z $missing ]] && ! grep -q '^ROW FAIL' "$OUT/rows.txt" && back 0
log "not passed:${missing:-} $(grep '^ROW FAIL' "$OUT/rows.txt" | cut -d: -f1 | cut -d' ' -f3 | tr '\n' ' ')"
back 1
