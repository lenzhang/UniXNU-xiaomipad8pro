#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# swap-pressure-run.sh: the E3 session (swap under pressure, Q12 of the unified-memory design; docs/swap.md section 7).
# It runs ON the pad, as root (log show and the kernel's counters want it), and uses piano-anonhog (tooling/native/piano-anonhog)
# as the throwaway allocator. Read-only on the system: it reads sysctls, the log and the mount table, and it allocates
# anonymous memory in one child that dies with the script. It never creates, moves or deletes a swap file: the files belong
# to the kernel and go away by its own path (a reboot).
#
#   1. pre-reads: vm.swap_enabled, vm.compressor_mode, vm.swapfileprefix, vm.swapusage, ls -ld /System/Volumes/VM, mount,
#      vm_stat, the NativeUfs sysctls, the WindowServer pid.
#   2. the climb: piano-anonhog in --step-mib steps (default 1024) up to the cap (default hw.memsize + 4096 MiB) until
#      vm.swapusage "used" is above its pre-read value. SIGUSR1 starts the hold (default 120 s). With no swap at the cap the
#      allocator holds on for --grace-seconds (the kernel's swap thread retries every 15 s); a swap that shows up then
#      restarts the hold, one that does not ends the run as VOID-no-swap.
#   3. the release: the allocator frees and leaves (SIGTERM, its own alarm, or this script's trap).
#   4. post-reads: vm.swapusage, the Swapins / Swapouts deltas of vm_stat, log show for "swap file", for memorystatus and
#      jetsam lines (the kill order) and for swap failures, the NativeUfs sysctl deltas, the swap files listed, the
#      WindowServer pid, the tick lateness of this script (the interactivity probe), and an optional ssh round trip.
#   5. one verdict line:  SWAPRUN VERDICT PASS | FAIL reasons=... | VOID-no-swap | INCONCLUSIVE ...
#      PASS needs: used above its pre-read value under pressure, no I/O error counter that moved and no swap-failure line in the
#      log, an allocator that ended on its own terms, WindowServer unchanged, every probe answered in time.
#      The jetsam kill order is recorded (SWAPRUN jetsam lines), not graded. The sleep cycle after swapping is by hand.
#
# Every external command runs under `bounded` (there is no timeout(1) on the pad). A trap kills the allocator on any exit; the
# allocator also has its own alarm and leaves when its parent dies. memory_pressure is never run here.
#
# Run (the lead; take /tmp/piano-tablet.lock first, copy both files to the pad):
#   ssh PAD 'sudo bash /tmp/swap-pressure-run.sh --anonhog /tmp/piano-anonhog --out /tmp/swap-pressure-E3'
# Options: --anonhog PATH  --cap-mib N  --step-mib N  --hold-seconds N  --grace-seconds N  --out DIR  --ssh-probe TARGET
# Host-only: --self-test checks the swap failure filter against synthetic log lines.
# Test hook: SWAPRUN_TEST_PATH=DIR puts stand-in commands (a fake sysctl) first in PATH.
# Exit: 0 PASS, 1 FAIL, 2 VOID-no-swap, 3 INCONCLUSIVE, 4 refused (arguments, allocator missing, another allocator running).
# Bash 3.2 (the stock /bin/bash): no associative arrays, no BASHPID.

set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin:/opt/homebrew/bin:${PATH:-}
export LC_ALL=C
# test hook only: a directory of stand-in commands (a fake sysctl) that wins over the system ones
[ -z "${SWAPRUN_TEST_PATH:-}" ] || PATH="$SWAPRUN_TEST_PATH:$PATH"

HERE=$(cd "$(dirname "$0")" && pwd)
ANONHOG="$HERE/piano-anonhog"
STEP_MIB=1024
CAP_MIB=""
HOLD=120
GRACE=30
OUT=""
SSH_PROBE=""
WS_NAME=WindowServer
VM_DIR=/System/Volumes/VM
FALLBACK_DIR=/private/var/vm

usage() {
  sed -n '/^# Run (the lead/,/^# Exit/p' "$0" | sed 's/^# \{0,1\}//' >&2
  exit 4
}

num_arg() { case "$2" in '' | *[!0-9]*) echo "swap-pressure-run: $1 needs a whole number, got '$2'" >&2; exit 4 ;; esac; }

# The unified log query supplies candidates. Display frame swaps have no bearing on VM swap I/O.
swap_failure_events() {
  awk '{
    msg = tolower($0)
    if (msg ~ /(nativegopdisplay|pianodpu):|\((nativegopdisplay|pianodpu)\)|swaps flipped/) next
    if (msg ~ /windowserver|compositor/ && msg ~ /frame swaps?([^[:alnum:]_]|$)/) next
    while (sub(/(^|[^[:alnum:]_])0[[:space:]]+(failed|failures?|errors?)([^[:alnum:]_]|$)/, " ", msg)) {}
    if (msg ~ /swap/ && msg ~ /fail|error/) print
  }'
}

swap_failure_self_test() {
  local expected actual
  expected=$(cat <<'EOF'
kernel: low swap: failed to create swapfile
kernel: vm_swap_put: I/O error, wrote 0 bytes
kernel: APFS: Failed to open swap file
kernel: NativeUfs: swap write failed with error 5, 0 failed retries
kernel: vm_swap_put: I/O error while paging PianoDpu memory
EOF
)
  actual=$(swap_failure_events <<'EOF'
kernel: NativeGopDisplay: flip mode: 0 swaps flipped, surface maps: 0 prepared read-only, 0 failed
kernel: PianoDpu: swap submission failed
kernel: (PianoDpu) swap submission error
WindowServer: frame swap failed
kernel: flip mode: 1 swaps flipped, surface maps: 2 failed
kernel: swap activity: 0 failed, 0 errors
kernel: APFS: opened swap file
kernel: low swap: failed to create swapfile
kernel: vm_swap_put: I/O error, wrote 0 bytes
kernel: APFS: Failed to open swap file
kernel: NativeUfs: swap write failed with error 5, 0 failed retries
kernel: vm_swap_put: I/O error while paging PianoDpu memory
EOF
)
  if [ "$actual" != "$expected" ]; then
    printf 'FAIL swap failure filter\nExpected:\n%s\nActual:\n%s\n' "$expected" "$actual" >&2
    return 1
  fi
  printf 'ok swap failure filter (7 exclusions, 5 retained errors)\n'
}

if [ "$#" -eq 1 ] && [ "$1" = --self-test ]; then
  swap_failure_self_test
  exit $?
fi

while [ $# -gt 0 ]; do
  case "$1" in
    --anonhog) [ $# -ge 2 ] || usage; ANONHOG=$2; shift 2 ;;
    --cap-mib) [ $# -ge 2 ] || usage; num_arg "$1" "$2"; CAP_MIB=$2; shift 2 ;;
    --step-mib) [ $# -ge 2 ] || usage; num_arg "$1" "$2"; STEP_MIB=$2; shift 2 ;;
    --hold-seconds) [ $# -ge 2 ] || usage; num_arg "$1" "$2"; HOLD=$2; shift 2 ;;
    --grace-seconds) [ $# -ge 2 ] || usage; num_arg "$1" "$2"; GRACE=$2; shift 2 ;;
    --out) [ $# -ge 2 ] || usage; OUT=$2; shift 2 ;;
    --ssh-probe) [ $# -ge 2 ] || usage; SSH_PROBE=$2; shift 2 ;;
    -h | --help) usage ;;
    *) echo "swap-pressure-run: unknown argument '$1'" >&2; usage ;;
  esac
done
[ "$STEP_MIB" -gt 0 ] || { echo "swap-pressure-run: --step-mib must be above 0" >&2; exit 4; }

STAMP=$(date +%Y%m%d-%H%M%S)
[ -n "$OUT" ] || OUT="/tmp/swap-pressure-$STAMP"
mkdir -p "$OUT" || { echo "swap-pressure-run: cannot make $OUT" >&2; exit 4; }
REPORT="$OUT/report.txt"
: > "$REPORT"

rep() { printf 'SWAPRUN %s\n' "$*" | tee -a "$REPORT"; }

# bounded SECS OUTFILE CMD...: CMD's stdout and stderr go to OUTFILE; a timer kills it after SECS (TERM, then KILL 2 s later).
# Returns CMD's status, 124 when the timer fired. Sequential use only (one flag file per process).
bounded() {
  local secs=$1 outfile=$2 pid killer rc flag="$OUT/.timer.$$"
  shift 2
  rm -f "$flag"
  "$@" < /dev/null > "$outfile" 2>&1 &
  pid=$!
  (
    sleep "$secs" &
    local sp=$!
    trap 'kill "$sp" 2>/dev/null; exit 0' TERM
    wait "$sp"
    : > "$flag"
    kill -TERM "$pid" 2>/dev/null
    sleep 2
    kill -KILL "$pid" 2>/dev/null
  ) > /dev/null 2>&1 &
  killer=$!
  wait "$pid"
  rc=$?
  kill -TERM "$killer" 2>/dev/null
  wait "$killer" 2>/dev/null
  if [ -e "$flag" ]; then rc=124; rm -f "$flag"; fi
  return "$rc"
}

# run_text SECS CMD...: bounded, its first line (or the marker "unreadable rc=N") on stdout
run_text() {
  local secs=$1 f="$OUT/.run.$$" rc
  shift
  bounded "$secs" "$f" "$@"
  rc=$?
  if [ "$rc" -ne 0 ]; then echo "unreadable rc=$rc"; else head -n 1 "$f"; fi
  rm -f "$f"
}

sysctl_text() { run_text 5 sysctl -n "$1"; }

# swap_used_mib: vm.swapusage "used = 5730.19M" as a number of MiB (K, M, G suffixes); "-" when unreadable
swap_used_mib() {
  local f="$OUT/.swapusage.$$" rc
  bounded 5 "$f" sysctl -n vm.swapusage
  rc=$?
  if [ "$rc" -ne 0 ]; then echo "-"; rm -f "$f"; return 1; fi
  awk '{ for (i = 1; i <= NF; i++) if ($i == "used" && $(i + 1) == "=") { v = $(i + 2); u = substr(v, length(v));
         n = v + 0; if (u == "K") n /= 1024; else if (u == "G") n *= 1024; printf "%.2f\n", n; found = 1; exit }
         } END { if (!found) print "-" }' "$f"
  rm -f "$f"
}

# vm_stat_counter NAME: the number after "NAME:" in vm_stat ("Swapins", "Swapouts"); "-" when absent
vm_stat_counter() {
  local f="$OUT/.vmstat.$$"
  if ! bounded 10 "$f" vm_stat; then echo "-"; rm -f "$f"; return 1; fi
  awk -F: -v k="$1" '$1 == k { gsub(/[ .]/, "", $2); print $2; found = 1; exit } END { if (!found) print "-" }' "$f"
  rm -f "$f"
}

gt() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a + 0 > b + 0) }'; }
delta() { case "$1$2" in *-*) echo "-" ;; *) echo $(($2 - $1)) ;; esac; }
now() { date +%s; }

# ---------------------------------------------------------------------------------------------------------------------
# guards, the trap, the pre-reads

ANON_PID=""
cleanup() {
  local n=0
  if [ -n "$ANON_PID" ] && kill -0 "$ANON_PID" 2>/dev/null; then
    kill -TERM "$ANON_PID" 2>/dev/null
    while kill -0 "$ANON_PID" 2>/dev/null && [ "$n" -lt 20 ]; do sleep 0.5; n=$((n + 1)); done
    kill -KILL "$ANON_PID" 2>/dev/null
    wait "$ANON_PID" 2>/dev/null
  fi
  ANON_PID=""
}
trap cleanup EXIT
trap 'rep "signal: INT, the allocator is being stopped"; exit 130' INT
trap 'rep "signal: TERM or HUP, the allocator is being stopped"; exit 143' TERM HUP

if [ ! -x "$ANONHOG" ]; then
  echo "swap-pressure-run: allocator '$ANONHOG' is not executable (--anonhog PATH)" >&2
  exit 4
fi
if pgrep -x piano-anonhog > /dev/null 2>&1; then
  echo "swap-pressure-run: a piano-anonhog is already running: refused" >&2
  exit 4
fi

MEMSIZE=$(sysctl_text hw.memsize)
case "$MEMSIZE" in '' | *[!0-9]*) MEMSIZE=0 ;; esac
if [ -z "$CAP_MIB" ]; then
  if [ "$MEMSIZE" -gt 0 ]; then CAP_MIB=$((MEMSIZE / 1048576 + 4096)); else echo "swap-pressure-run: hw.memsize unreadable; give --cap-mib" >&2; exit 4; fi
fi
[ "$CAP_MIB" -gt 0 ] || { echo "swap-pressure-run: --cap-mib must be above 0" >&2; exit 4; }
# the allocator's own alarm: a generous minute a GiB of climb, the hold, the grace, and room for a slow release
ALARM=$(((CAP_MIB + 1023) / 1024 * 60 + 180 + HOLD + GRACE))

T0=$(now)
IS_ROOT=no
[ "$(id -u)" -eq 0 ] && IS_ROOT=yes
rep "start stamp=$STAMP out=$OUT root=$IS_ROOT anonhog=$ANONHOG cap_mib=$CAP_MIB step_mib=$STEP_MIB hold_s=$HOLD grace_s=$GRACE alarm_s=$ALARM memsize_bytes=$MEMSIZE"
[ "$IS_ROOT" = yes ] || rep "warn not root: log show and some counters may be incomplete"

ws_pid() { local f="$OUT/.ws.$$"; if bounded 5 "$f" pgrep -x "$WS_NAME"; then head -n 1 "$f"; else echo none; fi; rm -f "$f"; }

ufs_snapshot() { # DEST: "name: value" lines of the NativeUfs sysctls, sorted
  local f="$OUT/.ufs.$$"
  bounded 60 "$f" sysctl -a
  grep -i ufs "$f" | sort > "$1" 2> /dev/null
  rm -f "$f"
}

pre_reads() {
  local d f
  rep "pre vm.swap_enabled=$(sysctl_text vm.swap_enabled)"
  rep "pre vm.compressor_mode=$(sysctl_text vm.compressor_mode)"
  rep "pre vm.swapfileprefix=$(sysctl_text vm.swapfileprefix)"
  rep "pre vm.swapusage=$(sysctl_text vm.swapusage)"
  rep "pre kern.memorystatus_level=$(sysctl_text kern.memorystatus_level)"
  for d in "$VM_DIR" "$FALLBACK_DIR"; do
    f="$OUT/.ls.$$"
    bounded 10 "$f" ls -ld "$d"
    rep "pre ls -ld $d: $(head -n 1 "$f")"
    rm -f "$f"
  done
  bounded 10 "$OUT/pre-mount.txt" mount
  rep "pre mount: $(wc -l < "$OUT/pre-mount.txt" | tr -d ' ') lines in pre-mount.txt; VM line: $(grep -F " $VM_DIR " "$OUT/pre-mount.txt" | head -n 1)"
  bounded 10 "$OUT/pre-vm_stat.txt" vm_stat
  ufs_snapshot "$OUT/pre-ufs.txt"
  rep "pre ufs sysctls: $(wc -l < "$OUT/pre-ufs.txt" | tr -d ' ') lines in pre-ufs.txt"
  WS_BEFORE=$(ws_pid)
  rep "pre $WS_NAME pid=$WS_BEFORE"
  SWAPINS0=$(vm_stat_counter Swapins)
  SWAPOUTS0=$(vm_stat_counter Swapouts)
  BASE_USED=$(swap_used_mib)
  rep "pre swapins=$SWAPINS0 swapouts=$SWAPOUTS0 swap_used_mib=$BASE_USED"
}

WS_BEFORE=none
pre_reads
if [ "$BASE_USED" = "-" ]; then
  rep "VERDICT INCONCLUSIVE vm.swapusage unreadable before the climb"
  exit 3
fi
if gt "$BASE_USED" 0; then rep "warn swap already in use before the climb ($BASE_USED MiB): the hit is growth above it"; fi

# ---------------------------------------------------------------------------------------------------------------------
# the climb and the hold

# the hit: "used" above its pre-read. Growth of one MiB when the pre-read was not 0 (a pad starts at 0.00M, so any page counts)
HIT_ABOVE=$BASE_USED
if gt "$BASE_USED" 0; then HIT_ABOVE=$(awk -v b="$BASE_USED" 'BEGIN { printf "%.2f", b + 1 }'); fi

ANON_LOG="$OUT/anon.log"
: > "$ANON_LOG"
"$ANONHOG" --cap-mib "$CAP_MIB" --step-mib "$STEP_MIB" --hold-seconds "$HOLD" --max-seconds "$ALARM" > "$ANON_LOG" 2>&1 &
ANON_PID=$!
CLIMB_T0=$(now)
rep "climb allocator pid=$ANON_PID (log anon.log); a hit is vm.swapusage used above $HIT_ABOVE MiB"

HIT=0; HIT_AT=-; HIT_BYTES=-; HIT_USED=-
PEAK=$BASE_USED
CAP_AT=""
LAST_STEP=0
TICKS=0; STALLS=0; MAX_DT=0
PREV=$(now)
DEADLINE=$((CLIMB_T0 + ALARM + 30))
END_REASON=allocator-ended

last_bytes() { grep '^ANONHOG step=' "$ANON_LOG" | tail -n 1 | sed 's/.* bytes=\([0-9]*\).*/\1/'; }

while :; do
  if ! kill -0 "$ANON_PID" 2> /dev/null; then END_REASON=allocator-ended; break; fi
  T=$(now)
  if [ "$T" -ge "$DEADLINE" ]; then END_REASON=script-deadline; break; fi
  U=$(swap_used_mib)
  RC_U=$?
  TICKS=$((TICKS + 1))
  DT=$((T - PREV))
  PREV=$T
  [ "$DT" -gt "$MAX_DT" ] && MAX_DT=$DT
  if [ "$RC_U" -ne 0 ]; then
    STALLS=$((STALLS + 1))
    rep "stall vm.swapusage did not answer in 5 s (t=$((T - CLIMB_T0)) s)"
  elif gt "$U" "$PEAK"; then
    PEAK=$U
  fi
  if [ "$RC_U" -eq 0 ] && [ "$HIT" -eq 0 ] && gt "$U" "$HIT_ABOVE"; then
    HIT=1
    HIT_AT=$((T - CLIMB_T0))
    HIT_BYTES=$(last_bytes)
    HIT_USED=$U
    kill -USR1 "$ANON_PID" 2> /dev/null
    rep "hit swap_used_mib=$U at t=$HIT_AT s allocated_bytes=${HIT_BYTES:-0}: the allocator holds $HOLD s from now"
  fi
  STEPS=$(grep -c '^ANONHOG step=' "$ANON_LOG")
  if [ "$STEPS" -gt "$LAST_STEP" ]; then
    LAST_STEP=$STEPS
    rep "climb step=$STEPS allocated_bytes=$(last_bytes) swap_used_mib=$U t=$((T - CLIMB_T0)) s"
  elif [ $((TICKS % 15)) -eq 0 ]; then
    rep "tick t=$((T - CLIMB_T0)) s swap_used_mib=$U max_tick_s=$MAX_DT"
  fi
  if [ -z "$CAP_AT" ] && grep -q '^ANONHOG cap ' "$ANON_LOG"; then
    CAP_AT=$T
    rep "cap reached at t=$((T - CLIMB_T0)) s swap_used_mib=$U hit=$HIT"
  fi
  if [ -n "$CAP_AT" ] && [ "$HIT" -eq 0 ] && [ $((T - CAP_AT)) -ge "$GRACE" ]; then
    rep "no swap $GRACE s after the cap: stopping the allocator"
    END_REASON=no-swap-at-cap
    break
  fi
  sleep 1
done

# stop the allocator when it is still there (grace over, deadline), then take its status
if kill -0 "$ANON_PID" 2> /dev/null; then
  kill -TERM "$ANON_PID" 2> /dev/null
  N=0
  while kill -0 "$ANON_PID" 2> /dev/null && [ "$N" -lt 60 ]; do sleep 0.5; N=$((N + 1)); done
  if kill -0 "$ANON_PID" 2> /dev/null; then
    kill -KILL "$ANON_PID" 2> /dev/null
    rep "warn the allocator needed SIGKILL after 30 s"
  fi
fi
wait "$ANON_PID" 2> /dev/null
ANON_RC=$?
ANON_PID=""
RELEASE_AT=$(now)
rep "release allocator_status=$ANON_RC reason=$END_REASON climb_hold_s=$((RELEASE_AT - CLIMB_T0)) peak_swap_used_mib=$PEAK"
grep '^ANONHOG' "$ANON_LOG" | grep -v '^ANONHOG step=' | while IFS= read -r L; do rep "anon: $L"; done

# ---------------------------------------------------------------------------------------------------------------------
# the post-reads

post_log() { # NAME PREDICATE [FILTER]: log show of the last N minutes (the run's length and a margin, at least 10)
  local rc
  bounded 120 "$OUT/$1.log" log show --last "${LOG_MIN}m" --style compact --predicate "$2"
  rc=$?
  LOG_RC=$rc
  # the two header lines of log show are not events
  # (and log show's own invocation line, which carries the predicate text it was asked for)
  grep -v -e '^Filtering the log data' -e '^Skipping ' -e '^Timestamp ' -e 'log run noninteractively' "$OUT/$1.log" 2> /dev/null \
    | "${3:-cat}" > "$OUT/$1.events"
  rep "post log show $1: rc=$rc events=$(wc -l < "$OUT/$1.events" | tr -d ' ')"
}

LOG_MIN=$((($(now) - T0) / 60 + 3))
[ "$LOG_MIN" -lt 10 ] && LOG_MIN=10

SWAPINS1=$(vm_stat_counter Swapins)
SWAPOUTS1=$(vm_stat_counter Swapouts)
USED_AFTER=$(swap_used_mib)
rep "post vm.swapusage=$(sysctl_text vm.swapusage) swap_used_mib=$USED_AFTER (the release may have dropped it)"
rep "post swapins=$SWAPINS1 swapouts=$SWAPOUTS1 swapins_delta=$(delta "$SWAPINS0" "$SWAPINS1") swapouts_delta=$(delta "$SWAPOUTS0" "$SWAPOUTS1")"
bounded 10 "$OUT/post-vm_stat.txt" vm_stat

for D in "$VM_DIR" "$FALLBACK_DIR"; do
  bounded 10 "$OUT/post-ls.$(basename "$D").txt" ls -l "$D"
  rep "post swap files in $D: $(grep -c 'swapfile' "$OUT/post-ls.$(basename "$D").txt" 2> /dev/null)"
done
bounded 10 "$OUT/post-mount.txt" mount
rep "post vm.swapfileprefix=$(sysctl_text vm.swapfileprefix)"

post_log swapfile 'eventMessage CONTAINS "swap file"'
SWAPFILE_EVENTS=$(wc -l < "$OUT/swapfile.events" | tr -d ' ')
head -n 12 "$OUT/swapfile.events" | while IFS= read -r L; do rep "swapfile-log: $L"; done
SWAPFILE_RC=$LOG_RC

post_log jetsam 'eventMessage CONTAINS[c] "memorystatus" OR eventMessage CONTAINS[c] "jetsam"'
JETSAM_RC=$LOG_RC
# the kills, in the order the log has them
# (the telemetry reports, the "not memory-managed" updates and the snapshot notes are not kills)
grep -i -E 'kill|JETSAM_REASON|jetsam.*(terminat|exit)' "$OUT/jetsam.events" \
  | grep -v -i -E 'report-jetsam-telemetry|Ignoring jetsam update|snapshot note' > "$OUT/jetsam-kills.txt" 2> /dev/null
JETSAM_KILLS=$(wc -l < "$OUT/jetsam-kills.txt" | tr -d ' ')
rep "post jetsam kill lines: $JETSAM_KILLS (all in jetsam-kills.txt, first 30 below, in log order)"
head -n 30 "$OUT/jetsam-kills.txt" | cat -n | while IFS= read -r L; do rep "jetsam $L"; done

post_log swapfail 'eventMessage CONTAINS[c] "swap" AND (eventMessage CONTAINS[c] "fail" OR eventMessage CONTAINS[c] "error")' swap_failure_events
SWAPFAIL_EVENTS=$(wc -l < "$OUT/swapfail.events" | tr -d ' ')
SWAPFAIL_RC=$LOG_RC
head -n 12 "$OUT/swapfail.events" | while IFS= read -r L; do rep "swapfail-log: $L"; done

# NativeUfs counters: a name with err / fail / timeout / abort / retry / reset in it whose value moved (or is new and not 0)
ufs_snapshot "$OUT/post-ufs.txt"
UFS_LINES=$(wc -l < "$OUT/post-ufs.txt" | tr -d ' ')
awk -F': ' 'NR == FNR { pre[$1] = $2; next }
  tolower($1) ~ /err|fail|timeout|abort|retry|reset/ { if (($1 in pre) ? pre[$1] != $2 : $2 + 0 != 0) print $1 ": " (($1 in pre) ? pre[$1] : "new") " -> " $2 }' \
  "$OUT/pre-ufs.txt" "$OUT/post-ufs.txt" > "$OUT/ufs-error-deltas.txt"
UFS_ERRS=$(wc -l < "$OUT/ufs-error-deltas.txt" | tr -d ' ')
rep "post ufs sysctls: $UFS_LINES lines; error-counter deltas: $UFS_ERRS"
head -n 12 "$OUT/ufs-error-deltas.txt" | while IFS= read -r L; do rep "ufs-delta: $L"; done

# interactivity: the pid, a 1 s round trip through the shell, and optionally one through ssh
WS_AFTER=$(ws_pid)
rep "post $WS_NAME pid=$WS_AFTER (before: $WS_BEFORE)"
R0=$(now)
bounded 5 "$OUT/.probe" sleep 1
PROBE_RC=$?
PROBE_S=$(($(now) - R0))
rep "probe 1 s shell round trip: rc=$PROBE_RC took=${PROBE_S} s"
SSH_RESULT=skipped
if [ -n "$SSH_PROBE" ]; then
  R0=$(now)
  if bounded 10 "$OUT/.sshprobe" ssh -o BatchMode=yes -o ConnectTimeout=5 "$SSH_PROBE" 'sleep 1; echo ok'; then SSH_RESULT="ok-$(($(now) - R0))s"; else SSH_RESULT="failed-rc-$?"; fi
  rep "probe ssh $SSH_PROBE round trip: $SSH_RESULT"
fi
rm -f "$OUT/.probe" "$OUT/.sshprobe"
rep "probe ticks=$TICKS max_tick_s=$MAX_DT swapusage_stalls=$STALLS"

# ---------------------------------------------------------------------------------------------------------------------
# the verdict

REASONS=""
add() { REASONS="$REASONS${REASONS:+,}$1"; }

# interactivity and deadlock
INTERACTIVE=yes
[ "$MAX_DT" -le 5 ] || { INTERACTIVE=no; add "tick-gap-${MAX_DT}s"; }
[ "$STALLS" -eq 0 ] || { INTERACTIVE=no; add "sysctl-stalls-$STALLS"; }
{ [ "$PROBE_RC" -eq 0 ] && [ "$PROBE_S" -le 3 ]; } || { INTERACTIVE=no; add "probe-slow-or-failed"; }
case "$SSH_RESULT" in failed-*) INTERACTIVE=no; add "ssh-probe-$SSH_RESULT" ;; esac
WS_OK=yes
if [ "$WS_BEFORE" != none ] && [ "$WS_AFTER" != "$WS_BEFORE" ]; then WS_OK=no; add "windowserver-pid-changed"; fi
[ "$SWAPFILE_RC" -eq 124 ] && add "log-show-timeout"

# I/O errors: counters that moved, swap-failure lines of the log
IO_ERRS=$((UFS_ERRS + SWAPFAIL_EVENTS))
IO_CHECKED=yes
if [ "$UFS_LINES" -eq 0 ]; then IO_CHECKED=no; fi

LOG_SWAPFILE_NOTE=""
[ "$HIT" -eq 1 ] && [ "$SWAPFILE_EVENTS" -eq 0 ] && LOG_SWAPFILE_NOTE=" (no 'swap file' line in the log: the lead reads the swap file listing instead)"

rep "summary hit=$HIT hit_at_s=$HIT_AT hit_bytes=${HIT_BYTES:--} base_used_mib=$BASE_USED peak_used_mib=$PEAK allocator_status=$ANON_RC reason=$END_REASON"
rep "summary io_errors=$IO_ERRS (ufs_deltas=$UFS_ERRS swap_failure_lines=$SWAPFAIL_EVENTS) io_counters_checked=$IO_CHECKED swapfile_log_lines=$SWAPFILE_EVENTS$LOG_SWAPFILE_NOTE"
rep "summary interactive=$INTERACTIVE windowserver_unchanged=$WS_OK jetsam_kill_lines=$JETSAM_KILLS (order in jetsam-kills.txt)"

VERDICT=""
EXIT=0
if [ "$HIT" -eq 0 ]; then
  case "$ANON_RC" in
    0 | 2)
      if [ "$END_REASON" = no-swap-at-cap ] || [ "$ANON_RC" -eq 0 ]; then
        VERDICT="VOID-no-swap"
        EXIT=2
      else
        VERDICT="INCONCLUSIVE allocator-stopped-early reason=$END_REASON"
        EXIT=3
      fi
      ;;
    137) VERDICT="FAIL jetsam-killed-the-allocator-before-any-swap reasons=$REASONS (no swap file ever appeared: the brief becomes an REA, docs/swap.md section 1)"; EXIT=1 ;;
    *) VERDICT="FAIL allocator-status=$ANON_RC before-any-swap reasons=$REASONS"; EXIT=1 ;;
  esac
  if [ "$EXIT" -eq 2 ] && [ -n "$REASONS" ]; then VERDICT="VOID-no-swap (probe notes: $REASONS)"; fi
else
  # a swap hit: the allocator's status must be a hold that ended or our own stop; its own alarm means a stall
  case "$ANON_RC" in 0 | 2 | 137) ;; 3) add "allocator-alarm-hold-never-ended" ;; *) add "allocator-status-$ANON_RC" ;; esac
  # a jetsam kill of the allocator after the hit is an outcome to record, not a failure
  [ "$ANON_RC" -eq 137 ] && rep "note the allocator was jetsam-killed after the hit: recorded, not graded"
  [ "$IO_ERRS" -eq 0 ] || add "io-errors-$IO_ERRS"
  if [ -n "$REASONS" ]; then
    VERDICT="FAIL reasons=$REASONS"
    EXIT=1
  elif [ "$IO_CHECKED" = no ]; then
    VERDICT="INCONCLUSIVE swap-held-and-the-rest-clean-but-no-NativeUfs-counters-were-readable (the lead reads the log lines)"
    EXIT=3
  else
    VERDICT="PASS"
    EXIT=0
  fi
fi
rep "VERDICT $VERDICT"
rep "next: the sleep cycle after swapping (pad2) is by hand; swap files stay until the kernel's own path (a reboot); record dir $OUT"
exit "$EXIT"
