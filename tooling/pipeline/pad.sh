# SPDX-License-Identifier: GPL-2.0-or-later
# pad.sh (sourced): how install's tablet scripts talk to a tablet. install holds the tablet's lock and sets PAD and PIPE_*.
export PATH=/opt/homebrew/bin:$HOME/bin:$PATH
SER=${PIPE_SERIAL:?}; USER_SER=$(printf '%s' "$SER" | tr a-f A-F)
SIM=${PIPE_SIM:-0}
if [[ $SIM != 1 && ${PIANO_TEST_NO_REAL_DEVICE:-0} == 1 ]]; then echo 'Host-only mode is active.' >&2; exit 2; fi
CAPTURE=""
nap() { [[ $SIM == 1 ]] || sleep "$1"; }
tries() { [[ $SIM == 1 ]] && echo 3 || echo "$1"; }
log() { echo "$(date '+%F %T') $*" >&2; }
row() { echo "ROW $1 $2: $3" | tee -a "$OUT/rows.txt"; }
# Bounded ssh: a dropped connection fails in ~20 s, not at the outer timeout (8 s connect + 4 s x 3 keepalives).
# The options follow PAD: the pssh helper takes PAD first and hands the rest to ssh (ssh accepts -o after the destination).
SSH_OPTS=(-o ConnectTimeout=8 -o ServerAliveInterval=4 -o ServerAliveCountMax=3)
U() { timeout "${T:-60}" "$PIPE_PSSH" "$PAD" "${SSH_OPTS[@]}" "$1" </dev/null; }                   # as the user
R() {                                                                                            # as root
    local script; script=$(printf '%s' "$1" | /usr/bin/base64 | tr -d '\n')
    timeout "${T:-90}" "$PIPE_PSSH" "$PAD" "${SSH_OPTS[@]}" "sudo -S -p '' /bin/bash -c \"\$(echo $script | /usr/bin/base64 -D)\"" < "$PIPE_SECRET"; }
word() { tr -d ' \r'; }
kernel() { T=10 U 'sysctl -n kern.uuid' 2>/dev/null | word; }
session() { T=10 U 'sysctl -n kern.bootsessionuuid' 2>/dev/null | word; }
stage() { U 'shasum -a 256 /private/var/piano/userland/SHA256SUMS' 2>/dev/null | cut -c1-64; }
desktop() { U 'stat -f %u /dev/console; pgrep -x WindowServer | wc -l; pgrep -x Finder | wc -l' 2>/dev/null | word | tr '\n' ' '; }
has_desktop() { [[ $(desktop) =~ ^50[1-9][0-9]*\ 1\ 1\ $ ]]; }
login() { timeout -k 20 $((${2:-300} + 420)) "$PIPE_HIDLOGIN" "$PAD" "$OUT" "$1" "${2:-300}" > "$OUT/login-$1.out" 2>&1; }
console() { case $PIPE_CONSOLE in *.py) python3 "$PIPE_CONSOLE" --serial "$USER_SER" "$@" ;; *) "$PIPE_CONSOLE" --serial "$USER_SER" "$@" ;; esac; }
capture() {   # the console into $OUT/console-$1 until uncapture; it never sends
    uncapture; mkdir -p "$OUT/console-$1"
    if [[ $PIPE_CONSOLE == *.py ]]; then    # exec: the process that is ended later is the capture itself
        python3 "$PIPE_CONSOLE" --serial "$USER_SER" --wait-seconds 900 --capture 7200 --log-dir "$OUT/console-$1" </dev/null >/dev/null 2>"$OUT/console-$1.err" &
        CAPTURE=$!
    fi; }
uncapture() { [[ -z $CAPTURE ]] || { kill "$CAPTURE"; wait "$CAPTURE"; } 2>/dev/null; CAPTURE=""; }
in_fastboot() { timeout 10 "$PIPE_FASTBOOT" -s "$SER" devices 2>/dev/null | awk -v s="$SER" 'tolower($1)==s && $2=="fastboot" {f=1} END {exit !f}'; }
to_fastboot() {   # one short sender; it has ended before anything is booted, because usb-console repeats --send on each reconnect
    local i
    uncapture; in_fastboot && return 0
    "$PIPE_UPGATE" "$PIPE_PSSH" "$PAD" >&2; U /bin/sync >/dev/null 2>&1
    console --wait-seconds 60 --capture 8 --send 'reset fastboot' --log-dir "$OUT/reset-$1" </dev/null >/dev/null 2>&1
    for i in $(seq "$(tries 60)"); do in_fastboot && return 0; nap 3; done
    return 1; }
from_disk() {   # $1 kernel UUID: the installed system, booted from its disk
    local i a
    for i in $(seq "$(tries 140)"); do
        in_fastboot && timeout 30 "$PIPE_FASTBOOT" -s "$SER" reboot >/dev/null 2>&1
        a=$(T=10 U 'echo "$(sysctl -n kern.uuid) $(sysctl -n kern.bootargs | grep -c piano-reset-after=)"' 2>/dev/null | tr -d '\r')
        [[ $a == "$1 0" ]] && return 0
        nap 3
    done
    return 1; }
