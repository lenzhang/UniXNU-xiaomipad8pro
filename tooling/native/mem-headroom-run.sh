#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mem-headroom-run.sh: the GPU headroom and pressure session on one pad, to run there in an ssh shell as root. It is the a-f of the
# memory status's E2 (Q9 and Q10 of DESIGN-unified-memory.md 3.1) over the headless modes of piano-gpubench:
#
#   bash mem-headroom-run.sh [--bin PATH] [--out DIR] [--step-gb 1] [--max-gb 10] [--target-gb 8] [--hold-at-gb 8] [--quiet-s 60]
#                            [--level-s 20] [--purgeable-s 150] [--wire-max-gb 12] [--budget-s 1800]
#                            [--step-delay 3] [--ledger-wait 1.5]
#
#   a  idle: machdep.piano_mem, machdep.piano_gpu_paged, the pressure counters, vm_stat's wired and free pages
#   b  the climb (--alloc-climb, --step-gb a step up to --max-gb), the ledger read after every step line: the step the target
#      (--target-gb) was reached at, 10 G, and every refusal counter at that point
#   c  at --hold-at-gb a hold (SIGUSR1) for --quiet-s, then the resume (the next SIGUSR1): parked rose, wired fell by as much, the
#      write after it completed, no `call failed` in the kernel's log since
#   d  memory_pressure -l warn, then -l critical, the ledger read after each (the working set is written before each, so there is
#      something to park); CACHE's mark at the warn reading (reclaimed rose: the volatile texture was discarded), then parked
#   e  a purgeable texture is volatile from before d: the state it reads while the levels run
#   f  a wired shortage (--wire-hold), stopped at the first shortage the kernel notes: the handlers ran, reclaimed rose, no deadlock
#   g  the release: wired back within the idle value, WindowServer the same process
#
# --bin is the bare piano-gpubench of tooling/native/piano-gpubench/build.sh (default: piano-gpubench/out beside this script).
# OUT (default /tmp/mem-headroom-<time>) holds steps.csv (a row a reading, then a row a check), verdict.txt, samples/<tag>.txt (the
# raw sysctls) and every process's own output. The last line printed is HEADROOM PASS|FAIL|VOID with the ceiling in bytes (never a
# constant); exit 0, 1, 2. A check is PASS, FAIL or NA (not read on this system; NA does not fail the session).
#
# Timers: every pressure level and every allocator runs under a timer of its own that lives apart from this script (nohup: it
# survives the ssh session and this script being killed or jetsammed): it ends the allocator and restores memory_pressure -l normal.
# --budget-s for the climb, --level-s + 60 s for a level, 300 s for the wired allocator, the purgeable test's wait + 60 s.
set -u

GIB=1073741824
MIB=1048576
STEP_DELAY=3       # piano-gpubench's quiet time after a step line (the hold is taken in it): --step-delay
LEDGER_WAIT=1.5    # machdep.piano_mem is filled once a second: a reading waits this long after the line it follows: --ledger-wait
WIRED_BACK_MB=256  # g: wired is back within this of the idle value
LEVEL_GRACE=60     # a level's timer: --level-s plus this
WIRE_S=300         # f: the wired allocator's timer

here=$(cd "$(dirname "$0")" && pwd)
bin=$here/piano-gpubench/out/piano-gpubench
out= step_gb=1 max_gb=10 target_gb=8 hold_gb= quiet_s=60 level_s=20 purgeable_s=150 wire_max_gb=12 budget_s=1800 ledger_wait=$LEDGER_WAIT step_delay=$STEP_DELAY
while [ $# -gt 0 ]; do
    case $1 in
        --bin) bin=${2:?--bin needs a path}; shift 2 ;;
        --out) out=${2:?--out needs a directory}; shift 2 ;;
        --step-gb) step_gb=${2:?}; shift 2 ;;
        --max-gb) max_gb=${2:?}; shift 2 ;;
        --target-gb) target_gb=${2:?}; shift 2 ;;
        --hold-at-gb) hold_gb=${2:?}; shift 2 ;;
        --quiet-s) quiet_s=${2:?}; shift 2 ;;
        --level-s) level_s=${2:?}; shift 2 ;;
        --purgeable-s) purgeable_s=${2:?}; shift 2 ;;
        --wire-max-gb) wire_max_gb=${2:?}; shift 2 ;;
        --budget-s) budget_s=${2:?}; shift 2 ;;
        --step-delay) step_delay=${2:?}; shift 2 ;;
        --ledger-wait) ledger_wait=${2:?}; shift 2 ;;
        --help|-h) sed -n '3,32p' "$0"; exit 0 ;;
        *) echo "mem-headroom-run: unknown argument $1" >&2; exit 2 ;;
    esac
done
for v in "$step_gb" "$max_gb" "$target_gb" "$wire_max_gb" "$ledger_wait" "$step_delay"; do
    case $v in ''|.*|*[!0-9.]*) echo "mem-headroom-run: $v is not a positive number" >&2; exit 2 ;; esac
done
for v in "$quiet_s" "$level_s" "$purgeable_s" "$budget_s"; do
    case $v in ''|*[!0-9]*) echo "mem-headroom-run: $v is not a number of seconds" >&2; exit 2 ;; esac
done
hold_gb=${hold_gb:-$target_gb}
[ -x "$bin" ] || { echo "mem-headroom-run: no executable $bin (tooling/native/piano-gpubench/build.sh builds it)" >&2; exit 2; }
[ -n "$out" ] || out=/tmp/mem-headroom-$(date +%Y%m%d-%H%M%S)
mkdir -p "$out/samples" || exit 2
out=$(cd "$out" && pwd)
for c in sysctl vm_stat memory_pressure log pgrep nohup ps grep awk sed date sleep; do
    command -v "$c" >/dev/null 2>&1 || { echo "mem-headroom-run: no $c on this system" >&2; exit 2; }
done
SYSCTL=$(command -v sysctl); VM_STAT=$(command -v vm_stat); MP=$(command -v memory_pressure); LOGCMD=$(command -v log); PGREP=$(command -v pgrep)

gb_bytes() { awk -v g="$1" 'BEGIN { printf "%d", g * 1073741824 }'; }
target_bytes=$(gb_bytes "$target_gb")
hold_bytes_at=$(gb_bytes "$hold_gb")
ten_bytes=$(gb_bytes 10)
wire_max_mb=$(awk -v g="$wire_max_gb" 'BEGIN { printf "%d", g * 1024 }')
climb_ticks=$(awk -v s="$step_delay" 'BEGIN { printf "%d", (s + 300) * 5 }')   # a step line is waited for this long
T0=$(date '+%Y-%m-%d %H:%M:%S')
KLOG_OK=1 KLOG_TEXT=

# ------------------------------------------------------------------------------ output

row=0 pass_n=0 fail_n=0 na_n=0 failed=
EMPTY20=$(printf ',%.0s' $(seq 20))   # the 20 figure columns of a check's row
say() { printf '%s\n' "$*" | tee -a "$out/verdict.txt"; }
csv_put() { local IFS=,; printf '%s\n' "$*"; }
csv_safe() { local s=$1; s=${s//\"/\'}; s=${s//,/;}; printf '%s' "$s"; }

# verdict PHASE CHECK PASS|FAIL|NA DETAIL
verdict() {
    row=$((row + 1))
    case $3 in
        PASS) pass_n=$((pass_n + 1)) ;;
        FAIL) fail_n=$((fail_n + 1)); failed="$failed $2" ;;
        *) na_n=$((na_n + 1)) ;;
    esac
    printf '%s,%s,%s%s,%s,%s\n' "$row" "$1" "$2" "$EMPTY20" "$3" "$(csv_safe "$4")" >> "$out/steps.csv"
    say "HEADROOM_CHECK phase=$1 check=$2 verdict=$3 detail=\"$4\""
}

# ------------------------------------------------------------------------------ reading the pad

num_or_na() { case $1 in ''|*[!0-9]*) printf na ;; *) printf '%s' "$1" ;; esac; }
read_sysctl() { "$SYSCTL" "$1" 2>/dev/null; }
read_n() { "$SYSCTL" -n "$1" 2>/dev/null; }
read_int() { num_or_na "$("$SYSCTL" -n "$1" 2>/dev/null | head -n 1)"; }
page_size=$(read_int hw.pagesize); [ "$page_size" != na ] || page_size=4096
bytes_of_pages() { case $1 in ''|*[!0-9]*) printf na ;; *) printf '%d' $(( $1 * page_size )) ;; esac; }

# memval TEXT CLIENT COLUMN : one column of a driver's row of machdep.piano_mem
memval() {
    local line kv
    while read -r line; do
        case $line in *"client=$2 "*) ;; *) continue ;; esac
        for kv in $line; do case $kv in "$3="*) printf '%s' "${kv#*=}"; return 0 ;; esac; done
    done <<<"$1"
    return 1
}

# lineval TEXT HEAD COLUMN : in the sysctl row that begins with HEAD, the value of COLUMN=
lineval() {
    local line kv
    while read -r line; do
        line=${line#*: }
        case $line in "$2"*) ;; *) continue ;; esac
        for kv in $line; do case $kv in "$3="*) printf '%s' "${kv#*=}"; return 0 ;; esac; done
    done <<<"$1"
    return 1
}

# vmval TEXT LINE : the page count of a vm_stat line ("Pages wired down")
vmval() { awk -v k="$2" 'index($0, k ":") == 1 { gsub(/[^0-9]/, "", $NF); printf "%s\n", $NF; exit }' <<<"$1"; }

# field LINE KEY : the value of "KEY=" among a tool line's words
field() { local kv; for kv in $1; do case $kv in "$2="*) printf '%s' "${kv#*=}"; return 0 ;; esac; done; return 1; }

s_active= s_parked= s_volatile= s_reclaimed= s_refused_memory= s_refused_iova= s_peak= s_owned_parked= s_purged= s_boalloc_fails=
s_level= s_changes= s_shortages= s_passes= s_calls= s_wired= s_free= s_ws=

# sample TAG PHASE [STEP] [HELD] : every figure once, saved under samples/TAG (.txt raw, .kv figures) and as a CSV row; the s_* hold it
sample() {
    local tag=$1 phase=$2 step=${3:-} held=${4:-} pm gp vs w f
    pm=$(read_sysctl machdep.piano_mem)
    gp=$(read_sysctl machdep.piano_gpu_paged)
    vs=$("$VM_STAT" 2>/dev/null)
    s_active=$(num_or_na "$(memval "$pm" gpu active)")
    s_parked=$(num_or_na "$(memval "$pm" gpu parked)")
    s_volatile=$(num_or_na "$(memval "$pm" gpu volatile)")
    s_reclaimed=$(num_or_na "$(memval "$pm" gpu reclaimed)")
    s_refused_memory=$(num_or_na "$(memval "$pm" gpu refused-memory)")
    s_refused_iova=$(num_or_na "$(memval "$pm" gpu refused-iova)")
    s_peak=$(num_or_na "$(memval "$pm" gpu peak-active)")
    s_owned_parked=$(num_or_na "$(lineval "$gp" "owned-parked" "owned-parked")")
    s_purged=$(num_or_na "$(lineval "$gp" "owned-parked" "purged")")
    s_boalloc_fails=$(num_or_na "$(lineval "$gp" "alloc user" "fails")")
    s_level=$(read_int machdep.piano_vm_pressure_level)
    s_changes=$(read_int machdep.piano_vm_pressure_changes)
    s_shortages=$(read_int machdep.piano_vm_pressure_shortages)
    s_passes=$(read_int machdep.piano_vm_pressure_passes)
    s_calls=$(read_int machdep.piano_vm_pressure_calls)
    s_wired=$(bytes_of_pages "$(vmval "$vs" "Pages wired down")")
    s_free=$(bytes_of_pages "$(vmval "$vs" "Pages free")")
    s_ws=$("$PGREP" -x WindowServer 2>/dev/null | head -n 1); [ -n "$s_ws" ] || s_ws=na
    {
        printf '# %s (%s) %s\n# machdep.piano_mem\n%s\n# machdep.piano_gpu_paged\n%s\n# vm_stat\n%s\n' "$tag" "$phase" "$(date '+%H:%M:%S')" "$pm" "$gp" "$vs"
    } > "$out/samples/$tag.txt"
    printf 'active=%s\nparked=%s\nvolatile=%s\nreclaimed=%s\nrefused_memory=%s\nrefused_iova=%s\npeak=%s\nowned_parked=%s\npurged=%s\n' \
        "$s_active" "$s_parked" "$s_volatile" "$s_reclaimed" "$s_refused_memory" "$s_refused_iova" "$s_peak" "$s_owned_parked" "$s_purged" > "$out/samples/$tag.kv"
    printf 'boalloc_fails=%s\nlevel=%s\nchanges=%s\nshortages=%s\npasses=%s\ncalls=%s\nwired=%s\nfree=%s\nws=%s\n' \
        "$s_boalloc_fails" "$s_level" "$s_changes" "$s_shortages" "$s_passes" "$s_calls" "$s_wired" "$s_free" "$s_ws" >> "$out/samples/$tag.kv"
    row=$((row + 1))
    csv_put "$row" "$phase" "$tag" "$step" "$held" "$s_active" "$s_parked" "$s_volatile" "$s_reclaimed" "$s_refused_memory" "$s_refused_iova" \
        "$s_peak" "$s_owned_parked" "$s_purged" "$s_boalloc_fails" "$s_level" "$s_changes" "$s_shortages" "$s_passes" "$s_calls" "$s_wired" \
        "$s_free" "$s_ws" sample "$(csv_safe "$(date '+%H:%M:%S')")" >> "$out/steps.csv"
}

kvget() { sed -n "s/^$2=//p" "$out/samples/$1.kv" 2>/dev/null | head -n 1; }

# delta TAG_A TAG_B FIGURE : B minus A; na when either reading lacks it
delta() {
    local a b
    a=$(kvget "$1" "$3"); b=$(kvget "$2" "$3")
    if [ -z "$a" ] || [ -z "$b" ] || [ "$a" = na ] || [ "$b" = na ]; then printf na; else printf '%d' $(( b - a )); fi
}

# ------------------------------------------------------------------------------ processes, timers

ALLOC= PURGE= WIRE= MPID= TIMERS=
alive() { local s; s=$(ps -o stat= -p "$1" 2>/dev/null | tr -d ' '); [ -n "$s" ] && [ "${s#Z}" = "$s" ]; }

# wait_line FILE REGEX TICKS [PID] [STOP] [FROM] : 0 once a line matching the extended regex is in FILE (every 0.2 s); 1 after
# TICKS, or when PID is given and no longer runs; 2 when a line matching STOP came first. With FROM only the lines after line
# FROM of FILE are looked at (a line that repeats in a run).
wait_line() {
    local f=$1 re=$2 ticks=$3 pid=${4:-} stop=${5:-} from=${6:-} i text
    for ((i = 0; i < ticks; i++)); do
        if [ -n "$from" ]; then text=$(tail -n +"$((from + 1))" "$f" 2>/dev/null); else text=$(cat "$f" 2>/dev/null); fi
        if printf '%s\n' "$text" | grep -Eq -- "$re"; then return 0; fi
        if [ -n "$stop" ] && printf '%s\n' "$text" | grep -Eq -- "$stop"; then return 2; fi
        if [ -n "$pid" ] && ! alive "$pid"; then sleep 0.5; cat "$f" 2>/dev/null | grep -Eq -- "$re"; return; fi
        sleep 0.2
    done
    return 1
}

last_line() { grep -E -- "$2" "$1" 2>/dev/null | tail -n 1; }

# stop_proc PID SECONDS NAME : TERM, then KILL when it is still there after SECONDS
stop_proc() {
    local i
    case $1 in ''|*[!0-9]*) return 0 ;; esac
    [ "$1" -gt 0 ] || return 0   # never the process group: pid 0
    alive "$1" || return 0
    kill -TERM "$1" 2>/dev/null
    for ((i = 0; i < $2 * 5; i++)); do alive "$1" || return 0; sleep 0.2; done
    kill -KILL "$1" 2>/dev/null
    say "HEADROOM_NOTE what=killed name=$3 pid=$1"
    return 1
}

# detach CMD... : runs CMD apart from this script (no HUP when the session ends; it outlives this script); LAST_TIMER is its pid
detach() { nohup "$@" >/dev/null 2>&1 & TIMERS="$TIMERS $!"; LAST_TIMER=$!; disown; }

# timer_cancel PID : ends a timer that is no longer needed (its level is over) and forgets it
timer_cancel() {
    local p keep=
    kill -TERM "$1" 2>/dev/null
    for p in $TIMERS; do [ "$p" != "$1" ] && keep="$keep $p"; done
    TIMERS=$keep
}

# kill_after SECONDS PID FLAG : a timer apart from this script: after SECONDS, TERM then KILL to the process PID if its command
# line still carries FLAG (the mode it was started in; a pid that was reused is never signalled)
kill_after() {
    detach bash -c 'sleep "$1" & w=$!; trap "kill $w 2>/dev/null; exit 0" TERM INT HUP; wait $w
        if ps -o command= -p "$2" 2>/dev/null | grep -qF -- "$3"; then kill -TERM "$2" 2>/dev/null; sleep 10; kill -KILL "$2" 2>/dev/null; fi' \
        _ "$1" "$2" "$3"
}

# restore_after SECONDS PIDFILE : a timer apart from this script: after SECONDS the pressure holder named in PIDFILE is ended, and
# the level is normal again. The file is this level's own: a timer never ends a later level's holder.
restore_after() {
    detach bash -c 'sleep "$1" & w=$!; trap "kill $w 2>/dev/null; exit 0" TERM INT HUP; wait $w
        pkill -TERM -x memory_pressure 2>/dev/null; if [ -s "$2" ]; then kill -TERM "$(cat "$2")" 2>/dev/null; fi
        "$3" -l normal >/dev/null 2>&1 & m=$!; sleep 10 & w=$!; wait $w; kill $m 2>/dev/null' \
        _ "$1" "$2" "$MP"
}

timers_stop() { local p; for p in $TIMERS; do kill -TERM "$p" 2>/dev/null; done; TIMERS=; }

# ------------------------------------------------------------------------------ the kernel's log

# klog SINCE PREDICATE : the kernel's lines since SINCE in KLOG_TEXT (KLOG_OK is 0 when the log cannot be read here)
klog() {
    KLOG_TEXT=$("$LOGCMD" show --start "$1" --style compact --predicate "process BEGINSWITH \"kernel\" AND $2" 2>/dev/null) || KLOG_OK=0
}
count_lines() { if [ "$KLOG_OK" != 1 ]; then printf na; else printf '%s\n' "$KLOG_TEXT" | grep -c -- "$1"; fi; }
# ------------------------------------------------------------------------------ the session

ceiling=na target_step=0 step_10=0 ref_at_target=na wired_back=na held_bytes=0 refused_step=0

on_signal() { say "HEADROOM_NOTE what=signal detail=\"the session was interrupted\""; finish VOID "ended by a signal"; exit 2; }

# finish VERDICT NOTE : the session's processes and timers are ended first, then the line every reader starts from; this exits
finish() {
    stop_proc "${PURGE:-0}" 10 purgeable
    stop_proc "${WIRE:-0}" 10 wire
    stop_proc "${ALLOC:-0}" 30 climb
    timers_stop
    "$MP" -l normal >/dev/null 2>&1 & sleep 3; kill $! 2>/dev/null   # the level is normal when the session ends, whatever happened
    say "HEADROOM $1 ceiling_bytes=$ceiling target_bytes=$target_bytes reached_step=$target_step step_at_10g=$step_10 refused_step=$refused_step refused_memory_at_target=$ref_at_target wired_back_bytes=$wired_back checks=$pass_n/$fail_n/$na_n failed=\"${failed# }\" note=\"$2\""
    case $1 in PASS) exit 0 ;; FAIL) exit 1 ;; esac
    exit 2
}

# quiet_phase WHERE : the quiet time on a held climb (at the hold, or at the top), then the resume: the write that reaches every
# buffer again. parked rose, wired fell by about as much, the write completed, no `call failed` since.
quiet_phase() {
    local where=$1 d_parked d_wired tol since n0 line n tw
    sleep "$ledger_wait"
    sample "$where-hold" c "" "$held_bytes"
    say "HEADROOM_PHASE c where=$where held_bytes=$held_bytes quiet_s=$quiet_s"
    sleep "$quiet_s"
    sample "$where-quiet" c "" "$held_bytes"
    d_parked=$(delta "$where-hold" "$where-quiet" parked)
    d_wired=$(delta "$where-hold" "$where-quiet" wired)
    if [ "$d_parked" != na ] && [ "$d_parked" -gt 0 ]; then
        verdict c parked PASS "parked rose $d_parked B in $quiet_s s (owned-parked $(delta "$where-hold" "$where-quiet" owned_parked) B)"
    else
        verdict c parked FAIL "parked moved $d_parked B in $quiet_s s (held $held_bytes B)"
    fi
    if [ "$d_wired" != na ] && [ "$d_parked" != na ] && [ "$d_parked" -gt 0 ]; then
        tol=$(( d_parked / 8 )); [ "$tol" -ge $((64 * MIB)) ] || tol=$((64 * MIB))
        if [ $(( d_parked + d_wired )) -le "$tol" ]; then verdict c wired PASS "wired moved $d_wired B for $d_parked B parked"
        else verdict c wired FAIL "wired moved $d_wired B for $d_parked B parked (within $tol B wanted)"; fi
    else
        verdict c wired NA "no parked rise to compare wired with"
    fi
    since=$(date '+%Y-%m-%d %H:%M:%S')
    n0=$(wc -l < "$out/allocator.txt" | tr -d ' ')
    kill -USR1 "$ALLOC" 2>/dev/null
    if ! wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_(RESUME|TOUCH)' 100 "$ALLOC" 'GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR' "$n0"; then
        verdict c resume FAIL "no resume line after SIGUSR1: $(last_line "$out/allocator.txt" 'GPUBENCH_(ALLOC_CUT|END|GPU_ERROR)|.')"
        return
    fi
    line=$(tail -n +"$((n0 + 1))" "$out/allocator.txt" | grep -E 'GPUBENCH_ALLOC_(RESUME|TOUCH)' | head -n 1)
    tw=$(field "$line" touch)
    sleep "$ledger_wait"
    sample "$where-resume" c "" "$held_bytes"
    klog "$since" 'eventMessage CONTAINS "call failed"'
    printf '%s\n' "$KLOG_TEXT" > "$out/klog-$where.txt"
    n=$(count_lines "call failed")
    if [ "$tw" != ok ]; then verdict c resume FAIL "the write after the hold answered $tw"
    elif [ "$n" = na ]; then verdict c resume NA "the write completed; the kernel's log is not readable here"
    elif [ "$n" -gt 0 ]; then verdict c resume FAIL "the write completed, then $n kernel 'call failed' lines (klog-$where.txt)"
    else verdict c resume PASS "the write completed in $(field "$line" ms) ms, no call failed since"; fi
}

# The binary has the headless modes: an old build answers `unknown argument`.
"$bin" --alloc-climb 2 1 --out "$out/probe.txt" > "$out/probe.log" 2>&1
if ! grep -q 'GPUBENCH_START mode=alloc-climb' "$out/probe.log" 2>/dev/null || ! grep -q 'GPUBENCH_USAGE_ERROR' "$out/probe.log" 2>/dev/null; then
    echo "HEADROOM VOID what=\"no --alloc-climb in $bin (tooling/native/piano-gpubench/build.sh builds it; probe.log)\""
    exit 2
fi
trap on_signal INT TERM HUP
csv_put row phase tag step held_bytes active parked volatile reclaimed refused_memory refused_iova peak_active owned_parked purged \
    boalloc_fails pressure_level pressure_changes shortages passes calls wired_bytes free_bytes ws_pid verdict detail > "$out/steps.csv"
: > "$out/verdict.txt"
: > "$out/mp.pid"
say "HEADROOM_BEGIN out=$out bin=$bin step_gb=$step_gb max_gb=$max_gb target_gb=$target_gb hold_gb=$hold_gb quiet_s=$quiet_s level_s=$level_s purgeable_s=$purgeable_s wire_max_gb=$wire_max_gb budget_s=$budget_s"

# ---- a: idle

sleep 2
sample idle a
if [ "$s_active" = na ]; then
    verdict a ledger NA "machdep.piano_mem has no gpu row here, nothing to measure (samples/idle.txt)"
    finish VOID "no ledger"
fi
verdict a ledger PASS "active=$s_active parked=$s_parked volatile=$s_volatile reclaimed=$s_reclaimed wired=$s_wired free=$s_free level=$s_level"
ws_idle=$s_ws

# ---- b: the climb, a reading after every step line

nohup "$bin" --alloc-climb "$step_gb" "$max_gb" --step-delay "$step_delay" --out "$out/allocator.txt" > "$out/allocator.log" 2>&1 &
ALLOC=$!
disown
if ! wait_line "$out/allocator.txt" 'GPUBENCH_START' 150 "$ALLOC"; then
    verdict b start FAIL "the allocator printed no START line"
    finish VOID "the allocator did not start"
fi
if grep -q 'GPUBENCH_ERROR' "$out/allocator.txt"; then
    verdict b start FAIL "$(last_line "$out/allocator.txt" 'GPUBENCH_ERROR')"
    finish VOID "the allocator has no Metal device"
fi
kill_after "$budget_s" "$ALLOC" --alloc-climb
verdict b start PASS "pid=$ALLOC step_delay=$step_delay"

k=0 hold_done=0 hold_asked=0
while :; do
    k=$((k + 1))
    wait_line "$out/allocator.txt" "GPUBENCH_ALLOC_STEP step=$k " "$climb_ticks" "$ALLOC" 'GPUBENCH_ALLOC_TOP|GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR'
    case $? in
        0) ;;
        2) break ;;   # the top, or the end of the climb
        *) verdict b climb FAIL "no step line $k and no top"; break ;;
    esac
    line=$(last_line "$out/allocator.txt" "GPUBENCH_ALLOC_STEP step=$k ")
    held_bytes=$(field "$line" held_bytes)
    step_alloc=$(field "$line" alloc)
    # the hold is asked for at once: the tool takes it in its quiet time after the step line
    if [ "$step_alloc" = ok ] && [ "$hold_done" = 0 ] && [ "$hold_asked" = 0 ] && [ "$hold_gb" != 0 ] && [ "$held_bytes" -ge "$hold_bytes_at" ]; then
        kill -USR1 "$ALLOC" 2>/dev/null
        hold_asked=1
    fi
    sleep "$ledger_wait"
    sample "step-$k" b "$k" "$held_bytes"
    if [ "$target_step" = 0 ] && [ "$step_alloc" = ok ] && [ "$held_bytes" -ge "$target_bytes" ]; then
        target_step=$k
        t=step-$k
        verdict b target PASS "held $held_bytes B at step $k: active=$(kvget "$t" active) parked=$(kvget "$t" parked)"
        rm_=$(delta idle "$t" refused_memory); bf_=$(delta idle "$t" boalloc_fails); ri_=$(delta idle "$t" refused_iova)
        ref_at_target=$rm_
        if [ "$rm_" = 0 ] && [ "$bf_" = 0 ]; then verdict b refused-memory PASS "since idle: refused-memory +$rm_, BoAlloc failures +$bf_, refused-iova +$ri_"
        elif [ "$rm_" = na ] && [ "$bf_" = na ]; then verdict b refused-memory NA "no refusal counter on this system"
        else verdict b refused-memory FAIL "since idle: refused-memory +$rm_, BoAlloc failures +$bf_, refused-iova +$ri_"; fi
    fi
    if [ "$step_10" = 0 ] && [ "$held_bytes" -ge "$ten_bytes" ]; then step_10=$k; fi
    if [ "$step_alloc" != ok ]; then
        refused_step=$k
        say "HEADROOM_NOTE what=refused step=$k detail=\"the ceiling is what is held: $line\""
        break
    fi
    if [ "$hold_asked" = 1 ]; then
        hold_asked=0
        hold_done=1
        if wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_HOLD' 100 "$ALLOC" 'GPUBENCH_ALLOC_TOP|GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR'; then
            quiet_phase climb
        else
            say "HEADROOM_NOTE what=no-hold detail=\"the hold was not taken: the climb is at its top\""
        fi
    fi
done
if grep -q 'GPUBENCH_ALLOC_TOP' "$out/allocator.txt"; then
    top_line=$(last_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOP')
    ceiling=$(field "$top_line" ceiling_bytes)
    verdict b top PASS "$(field "$top_line" steps) steps, refused_step=$(field "$top_line" refused_step): ceiling_bytes=$ceiling"
    if [ "$hold_done" = 0 ]; then quiet_phase top; fi   # quiet at the top: the same quiet time and resume there
else
    verdict b top FAIL "the climb ended before its top: $(last_line "$out/allocator.txt" 'GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR')"
    finish VOID "the climb was cut"
fi
if [ "$target_step" = 0 ]; then
    verdict b target FAIL "the target $target_bytes B was not reached (held $held_bytes B at step $k)"
    verdict b refused-memory NA "no reading at the target"
fi
klog "$T0" 'eventMessage CONTAINS "memorystatus"'
printf '%s\n' "$KLOG_TEXT" > "$out/jetsam.txt"
say "HEADROOM_NOTE what=jetsam lines=$(count_lines memorystatus) since the session began (jetsam.txt)"
held_bytes=$(field "$top_line" held_bytes)
klog "$T0" 'eventMessage CONTAINS "clients"'
printf '%s\n' "$KLOG_TEXT" > "$out/clients-before.txt"   # the kernel's per-client MiB lines before the levels (WindowServer's)

# ---- e, then d: a purgeable texture is volatile before the levels; the levels are what empty it

: > "$out/purgeable.txt"
nohup "$bin" --purgeable-test --wait "$purgeable_s" --out "$out/purgeable.txt" > "$out/purgeable.log" 2>&1 &
PURGE=$!
disown
kill_after $((purgeable_s + LEVEL_GRACE)) "$PURGE" --purgeable-test
if wait_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE phase=marked' 150 "$PURGE" 'GPUBENCH_END|GPUBENCH_ERROR'; then
    verdict e marked PASS "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE phase=marked')"
else
    verdict e marked FAIL "the texture was not marked volatile: $(last_line "$out/purgeable.txt" 'GPUBENCH_(ERROR|PURGEABLE|END)|.')"
fi

# level_phase LEVEL PRE READ POST : the working set is written first (everything held is active again, so there is something to
# park), then memory_pressure holds LEVEL for --level-s under a timer of its own; a reading before, at the level and after the restore
level_phase() {
    local level=$1 pre=$2 read_tag=$3 post=$4 n0 timer
    n0=$(wc -l < "$out/allocator.txt" | tr -d ' ')
    kill -USR1 "$ALLOC" 2>/dev/null
    if wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH' 100 "$ALLOC" 'GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR' "$n0"; then
        say "HEADROOM_NOTE what=resume-write line=\"$(last_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH')\""
    else
        verdict d level-resume FAIL "no write of the working set before the $level level"
    fi
    sleep 2
    sample "$pre" d "" "$held_bytes"
    restore_after $((level_s + LEVEL_GRACE)) "$out/mp-$level.pid"
    timer=$LAST_TIMER
    nohup "$MP" -l "$level" > "$out/mp-$level.log" 2>&1 &
    MPID=$!
    disown
    echo "$MPID" > "$out/mp.pid"
    echo "$MPID" > "$out/mp-$level.pid"
    kill_after $((level_s + LEVEL_GRACE)) "$MPID" "-l $level"
    say "HEADROOM_PHASE d level=$level pid=$MPID seconds=$level_s"
    sleep "$level_s"
    sample "$read_tag" d "" "$held_bytes"
    stop_proc "$MPID" 20 "memory_pressure -l $level"
    "$MP" -l normal >/dev/null 2>&1 & sleep 3; kill $! 2>/dev/null   # restored now: the level's own timer is not needed any more
    timer_cancel "$timer"
    sleep 2
    sample "$post" d "" "$held_bytes"
}

level_phase warn d-pre-warn d-warn d-after-warn
level_phase critical d-pre-critical d-critical d-after-critical
klog "$T0" 'eventMessage CONTAINS "clients"'
printf '%s\n' "$KLOG_TEXT" > "$out/clients-after.txt"

# ---- d read back: the level followed, the pressure was counted, reclaimed rose, CACHE's mark at warn then parked

lv=$(kvget d-warn level)
if [ "$lv" = na ]; then verdict d warn-level NA "no machdep.piano_vm_pressure_level here"
elif [ "$lv" -ge 1 ]; then verdict d warn-level PASS "level $lv at the warn reading (changes +$(delta d-pre-warn d-warn changes))"
else verdict d warn-level FAIL "level $lv at the warn reading: memory_pressure -l warn did not raise it"; fi
lv=$(kvget d-critical level)
if [ "$lv" = na ]; then verdict d critical-level NA "no machdep.piano_vm_pressure_level here"
elif [ "$lv" -ge 3 ]; then verdict d critical-level PASS "level $lv at the critical reading (changes +$(delta d-after-warn d-critical changes))"
else verdict d critical-level FAIL "level $lv at the critical reading (memory_pressure -l critical; mp-critical.log)"; fi
d_rec=$(delta d-pre-warn d-after-critical reclaimed)
if [ "$d_rec" = na ]; then verdict d reclaimed NA "no reclaimed column here"
elif [ "$d_rec" -gt 0 ]; then verdict d reclaimed PASS "reclaimed rose $d_rec B over the two levels"
else verdict d reclaimed FAIL "reclaimed moved $d_rec B over the two levels"; fi
d_cache=$(delta d-pre-warn d-warn reclaimed)
d_back1=$(delta d-pre-warn d-warn parked)
d_back2=$(delta d-pre-critical d-critical parked)
if [ "$d_cache" = na ] || [ "$d_back1" = na ]; then verdict d class-order NA "no ledger columns to read the classes from"
elif [ "$d_cache" -gt 0 ] && { [ "$d_back1" -gt 0 ] || [ "$d_back2" -gt 0 ]; }; then
    verdict d class-order PASS "CACHE at warn: reclaimed +$d_cache B; BACKGROUND: parked +$d_back1 B at warn, +$d_back2 B at critical (RENDER_SERVER: clients-before.txt, clients-after.txt)"
else
    verdict d class-order FAIL "CACHE at warn: reclaimed +$d_cache B; BACKGROUND: parked +$d_back1 B at warn, +$d_back2 B at critical"
fi

# ---- e read back

kill -TERM "$PURGE" 2>/dev/null   # the levels are over: the texture is read as it is
wait_line "$out/purgeable.txt" 'GPUBENCH_END' 150 "$PURGE"
pstate=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE state=')" state)
prefill=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE refill=')" refill)
prc=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_END')" rc)
if [ "$pstate" = empty ] && [ "$prefill" = ok ] && [ "$prc" = 0 ]; then
    verdict e purgeable-empty PASS "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE state='); refilled"
else
    verdict e purgeable-empty FAIL "state=${pstate:-none} refill=${prefill:-none} rc=${prc:-none} (purgeable.txt)"
fi

# ---- f: a wired shortage, with a fresh volatile texture for the shortage to discard

: > "$out/purgeable-wire.txt"
nohup "$bin" --purgeable-test --wait $((WIRE_S + 30)) --out "$out/purgeable-wire.txt" > "$out/purgeable-wire.log" 2>&1 &
PURGE=$!
disown
kill_after $((WIRE_S + LEVEL_GRACE)) "$PURGE" --purgeable-test
wait_line "$out/purgeable-wire.txt" 'GPUBENCH_PURGEABLE phase=marked' 150 "$PURGE" 'GPUBENCH_END|GPUBENCH_ERROR'
n0=$(wc -l < "$out/allocator.txt" | tr -d ' ')
kill -USR1 "$ALLOC" 2>/dev/null   # the held set is active again: there is something for a handler to park
wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH' 100 "$ALLOC" 'GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR' "$n0"
sleep 2
sample f-pre f "" "$held_bytes"
: > "$out/wire.txt"
nohup "$bin" --wire-hold "$wire_max_mb" --out "$out/wire.txt" > "$out/wire.log" 2>&1 &
WIRE=$!
disown
kill_after "$WIRE_S" "$WIRE" --wire-hold
say "HEADROOM_PHASE f wire_pid=$WIRE max_mb=$wire_max_mb"
short0=$(kvget f-pre shortages)
shortage=0 capped=0 i=0
while [ "$i" -lt $((WIRE_S * 2)) ]; do
    if [ "$short0" != na ] && [ "$(read_int machdep.piano_vm_pressure_shortages)" -gt "$short0" ]; then shortage=1; break; fi
    if grep -Eq 'GPUBENCH_WIRE_(TOP|REFUSED)|GPUBENCH_END' "$out/wire.txt" 2>/dev/null; then capped=1; break; fi   # the cap, no shortage
    alive "$WIRE" || break
    sleep 0.5
    i=$((i + 1))
done
[ "$shortage" = 1 ] && sleep 2   # the wiring thread goes on past the shortage, or does not: both are read after this
kill -TERM "$WIRE" 2>/dev/null
f_rel=1
wait_line "$out/wire.txt" 'GPUBENCH_WIRE_RELEASE' 300 "$WIRE" 'GPUBENCH_END' || f_rel=0
if [ "$f_rel" = 1 ]; then verdict f no-deadlock PASS "the allocator released at SIGTERM after $i half-seconds: $(last_line "$out/wire.txt" 'GPUBENCH_WIRE_TOP')"
else verdict f no-deadlock FAIL "no release 60 s after SIGTERM: $(last_line "$out/wire.txt" '.')"; fi
sleep 2
sample f-post f "" "$held_bytes"
f_sh=$(delta f-pre f-post shortages); f_pa=$(delta f-pre f-post passes); f_ca=$(delta f-pre f-post calls); f_re=$(delta f-pre f-post reclaimed)
if [ "$f_sh" = na ]; then verdict f shortage NA "no machdep.piano_vm_pressure_shortages here"
elif [ "$f_sh" -gt 0 ]; then verdict f shortage PASS "the kernel noted $f_sh shortage(s) (wire max $wire_max_mb MiB)"
else verdict f shortage FAIL "no shortage was noted up to the wire cap of $wire_max_mb MiB (capped=$capped; wire.txt)"; fi
if [ "$f_pa" = na ] && [ "$f_ca" = na ]; then verdict f handlers NA "no pressure counters here"
elif [ "$f_pa" -gt 0 ] || [ "$f_ca" -gt 0 ]; then verdict f handlers PASS "passes +$f_pa, calls +$f_ca over the wire step"
else verdict f handlers FAIL "passes +$f_pa, calls +$f_ca over the wire step: no handler ran"; fi
if [ "$f_re" = na ]; then verdict f shortage-reclaimed NA "no reclaimed column here"
elif [ "$f_re" -gt 0 ]; then verdict f shortage-reclaimed PASS "reclaimed rose $f_re B over the wire step"
else verdict f shortage-reclaimed FAIL "reclaimed moved $f_re B over the wire step"; fi
kill -TERM "$PURGE" 2>/dev/null
wait_line "$out/purgeable-wire.txt" 'GPUBENCH_END' 150 "$PURGE"
wstate=$(field "$(last_line "$out/purgeable-wire.txt" 'GPUBENCH_PURGEABLE state=')" state)
if [ "$wstate" = empty ]; then verdict f purgeable-shortage PASS "the second volatile texture was emptied by the shortage"
else verdict f purgeable-shortage FAIL "state=${wstate:-none} for the second texture (purgeable-wire.txt)"; fi

# ---- g: the release

kill -TERM "$ALLOC" 2>/dev/null
wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_RELEASE' 150 "$ALLOC" 'GPUBENCH_END'
sleep 3
sample release g
wired_back=$(delta release idle wired)   # what idle had above the release: positive is wired that did not come back
if [ "$wired_back" = na ]; then verdict g wired-back NA "no vm_stat here"
elif [ "$wired_back" -ge -$((WIRED_BACK_MB * MIB)) ] && [ "$wired_back" -le $((WIRED_BACK_MB * MIB)) ]; then
    verdict g wired-back PASS "wired $(kvget release wired) B at the release, $(kvget idle wired) B idle"
else verdict g wired-back FAIL "wired $(kvget release wired) B at the release, $(kvget idle wired) B idle (within $WIRED_BACK_MB MiB wanted)"; fi
if [ "$s_ws" = na ]; then verdict g windowserver NA "no WindowServer pid read"
elif [ "$s_ws" = "$ws_idle" ]; then verdict g windowserver PASS "WindowServer pid $s_ws before and after"
else verdict g windowserver FAIL "WindowServer pid $ws_idle before, ${s_ws} after: it was restarted"; fi

if [ "$fail_n" -eq 0 ]; then finish PASS "every check passed"
else finish FAIL "failed checks:${failed}"; fi
