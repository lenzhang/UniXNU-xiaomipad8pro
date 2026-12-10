#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mem-headroom-run.sh: the GPU headroom and pressure session on one pad, to run there in an ssh shell as root. It is the a-f of the
# memory status's E2 (Q9 and Q10 of DESIGN-unified-memory.md 3.1) over the headless modes of piano-gpubench:
#
#   bash mem-headroom-run.sh [--bin PATH] [--out DIR] [--step-gb 1] [--max-gb 10] [--target-gb 8] [--hold-at-gb 8] [--quiet-s 60]
#                            [--level-s 120] [--purgeable-s 150] [--wire-max-gb 12] [--budget-s 1800]
#                            [--step-delay 3] [--ledger-wait 1.5] [--anonhog PATH] [--hog-step-mib 512]
#
#   a  idle: machdep.piano_mem, machdep.piano_gpu_paged, the pressure counters, vm_stat's wired and free pages
#   b  the climb (--alloc-climb, --step-gb a step up to --max-gb), the ledger read after every step line: the step the target
#      (--target-gb) was reached at, 10 G, and every refusal counter at that point
#   c  at --hold-at-gb a hold (SIGUSR1) for --quiet-s, then the resume (the next SIGUSR1): parked rose, wired fell by as much, the
#      write after it completed, no `call failed` in the kernel's log since
#   d  ONE real-pressure climb (memory_pressure -l only allocates: with headroom the kernel never raises the level, 12-10):
#      piano-anonhog (--anonhog, default beside this script; tooling/native/piano-anonhog) fills the pad with random pages in
#      --hog-step-mib steps up to hw.memsize + 4096 MiB, a reading every 2 s, until the kernel itself raises the level. The first
#      level >= 1 is the warn reading (SIGUSR1: the hog holds what it has; 6 s of readings there), the first level >= 2 the
#      critical reading (a second hog climbs under the first when the level does not go on by itself; 6 s of readings after it).
#      --level-s per stage, or the cap, without the level change is the ceiling: FAIL with the last reading. Then the hogs are
#      ended and the time until the level is 0 again is taken.
#      Without the hog, or with a piano-anonhog already running, d is NA
#   e  a purgeable texture is volatile from before d: the state it reads inside the climb's window, while the hog still holds
#   f  a wired shortage (--wire-hold), stopped at the first shortage the kernel notes: the handlers ran, reclaimed rose, no deadlock
#   g  the release: wired back within the idle value, WindowServer the same process
#
# --bin is the bare piano-gpubench of tooling/native/piano-gpubench/build.sh (default: piano-gpubench/out beside this script).
# OUT (default /tmp/mem-headroom-<time>) holds steps.csv (a row a reading, then a row a check), verdict.txt, samples/<tag>.txt (the
# raw sysctls) and every process's own output. The last line printed is HEADROOM PASS|FAIL|VOID with the ceiling in bytes (never a
# constant); exit 0, 1, 2. A check is PASS, FAIL or NA (not read on this system; NA does not fail the session).
#
# Timers: every allocator and every hog runs under a timer of its own that lives apart from this script (nohup: it survives the
# ssh session and this script being killed or jetsammed): it ends the allocator. A hog also has its own alarm (--max-seconds)
# and leaves when this script, its parent, is gone. --budget-s for the climb; twice --level-s + 30 s for the first hog and
# --level-s + 30 s for the second, each + HOG_GRACE for its timer; 300 s for the wired allocator; the purgeable test's wait + 60 s.
set -u

GIB=1073741824
MIB=1048576
STEP_DELAY=3       # piano-gpubench's quiet time after a step line (the hold is taken in it): --step-delay
LEDGER_WAIT=1.5    # machdep.piano_mem is filled once a second: a reading waits this long after the line it follows: --ledger-wait
WIRED_BACK_MB=256  # g: wired is back within this of the idle value
LEVEL_GRACE=60     # a timer's grace: the purgeable test's wait plus this, and how long the level is given to be 0 again
HOG_GRACE=20       # a hog's timer: its own --max-seconds plus this
WARN_DWELL_S=6     # d: how long the level is watched at the warn reading before the second hog climbs under the first
TOUCH_S=3          # d: the working set is written every this many seconds while the level is 0 (the kernel parks 10 s of quiet)
WIRE_S=300         # f: the wired allocator's timer

here=$(cd "$(dirname "$0")" && pwd)
bin=$here/piano-gpubench/out/piano-gpubench
out= step_gb=1 max_gb=10 target_gb=8 hold_gb= quiet_s=60 level_s=120 purgeable_s=150 wire_max_gb=12 budget_s=1800 ledger_wait=$LEDGER_WAIT step_delay=$STEP_DELAY
anonhog=$here/piano-anonhog hog_step_mib=512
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
        --anonhog) anonhog=${2:?--anonhog needs a path}; shift 2 ;;
        --hog-step-mib) hog_step_mib=${2:?}; shift 2 ;;
        --help|-h) sed -n '3,35p' "$0"; exit 0 ;;
        *) echo "mem-headroom-run: unknown argument $1" >&2; exit 2 ;;
    esac
done
for v in "$step_gb" "$max_gb" "$target_gb" "$wire_max_gb" "$ledger_wait" "$step_delay"; do
    case $v in ''|.*|*[!0-9.]*) echo "mem-headroom-run: $v is not a positive number" >&2; exit 2 ;; esac
done
for v in "$quiet_s" "$level_s" "$purgeable_s" "$budget_s"; do
    case $v in ''|*[!0-9]*) echo "mem-headroom-run: $v is not a number of seconds" >&2; exit 2 ;; esac
done
case $hog_step_mib in ''|*[!0-9]*) echo "mem-headroom-run: --hog-step-mib must be a whole number of MiB" >&2; exit 2 ;; esac
[ "$hog_step_mib" -gt 0 ] && [ "$level_s" -gt 0 ] || { echo "mem-headroom-run: --hog-step-mib and --level-s must be above 0" >&2; exit 2; }
hold_gb=${hold_gb:-$target_gb}
[ -x "$bin" ] || { echo "mem-headroom-run: no executable $bin (tooling/native/piano-gpubench/build.sh builds it)" >&2; exit 2; }
[ -n "$out" ] || out=/tmp/mem-headroom-$(date +%Y%m%d-%H%M%S)
mkdir -p "$out/samples" || exit 2
out=$(cd "$out" && pwd)
for c in sysctl vm_stat log pgrep nohup ps grep awk sed date sleep; do
    command -v "$c" >/dev/null 2>&1 || { echo "mem-headroom-run: no $c on this system" >&2; exit 2; }
done
SYSCTL=$(command -v sysctl); VM_STAT=$(command -v vm_stat); LOGCMD=$(command -v log); PGREP=$(command -v pgrep)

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
    local tag=$1 phase=$2 step=${3:-} held=${4:-} pm gp vs w f c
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
    # the classes' own columns: reclaimed and parked of every client row of the ledger (a CACHE handler moves its row's reclaimed,
    # a BACKGROUND handler its parked), then their sums
    while read -r line; do
        case $line in *client=*) ;; *) continue ;; esac
        c=$(field "$line" client)
        printf 'reclaimed_%s=%s\nparked_%s=%s\n' "$c" "$(num_or_na "$(field "$line" reclaimed)")" "$c" "$(num_or_na "$(field "$line" parked)")" \
            >> "$out/samples/$tag.kv"
    done <<<"$pm"
    printf 'class_reclaimed=%s\nclass_parked=%s\n' "$(class_sum "$pm" reclaimed)" "$(class_sum "$pm" parked)" >> "$out/samples/$tag.kv"
    put_row "$tag" "$phase" "$step" "$held" "$(date '+%H:%M:%S')"
}

# class_sum TEXT COLUMN : the sum of COLUMN over every client row of TEXT (na without a row, or when a row lacks the column)
class_sum() {
    local line v sum=0 seen=0
    while read -r line; do
        case $line in *client=*) ;; *) continue ;; esac
        v=$(field "$line" "$2") || { printf na; return; }
        case $v in ''|*[!0-9]*) printf na; return ;; esac
        sum=$((sum + v)); seen=1
    done <<<"$1"
    if [ "$seen" = 1 ]; then printf '%s' "$sum"; else printf na; fi
}

# put_row TAG PHASE STEP HELD AT : a reading's row of steps.csv from the s_* figures (sample writes it; d writes a milestone
# reading again under its own tag, d-warn or d-critical)
put_row() {
    row=$((row + 1))
    csv_put "$row" "$2" "$1" "$3" "$4" "$s_active" "$s_parked" "$s_volatile" "$s_reclaimed" "$s_refused_memory" "$s_refused_iova" \
        "$s_peak" "$s_owned_parked" "$s_purged" "$s_boalloc_fails" "$s_level" "$s_changes" "$s_shortages" "$s_passes" "$s_calls" "$s_wired" \
        "$s_free" "$s_ws" sample "$(csv_safe "$5")" >> "$out/steps.csv"
}

kvget() { sed -n "s/^$2=//p" "$out/samples/$1.kv" 2>/dev/null | head -n 1; }

# delta TAG_A TAG_B FIGURE : B minus A; na when either reading lacks it
delta() {
    local a b
    a=$(kvget "$1" "$3"); b=$(kvget "$2" "$3")
    if [ -z "$a" ] || [ -z "$b" ] || [ "$a" = na ] || [ "$b" = na ]; then printf na; else printf '%d' $(( b - a )); fi
}

# ------------------------------------------------------------------------------ processes, timers

ALLOC= PURGE= WIRE= HOG= HOG2= TIMERS=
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

# kill_after SECONDS PID FLAG : a timer apart from this script: after SECONDS, TERM then KILL to the process PID if its command
# line still carries FLAG (the mode it was started in; a pid that was reused is never signalled)
kill_after() {
    detach bash -c 'sleep "$1" & w=$!; trap "kill $w 2>/dev/null; exit 0" TERM INT HUP; wait $w
        if ps -o command= -p "$2" 2>/dev/null | grep -qF -- "$3"; then kill -TERM "$2" 2>/dev/null; sleep 10; kill -KILL "$2" 2>/dev/null; fi' \
        _ "$1" "$2" "$3"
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
    stop_proc "${HOG:-0}" 20 hog
    stop_proc "${HOG2:-0}" 20 hog2
    stop_proc "${PURGE:-0}" 10 purgeable
    stop_proc "${WIRE:-0}" 10 wire
    stop_proc "${ALLOC:-0}" 30 climb
    timers_stop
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
say "HEADROOM_BEGIN out=$out bin=$bin step_gb=$step_gb max_gb=$max_gb target_gb=$target_gb hold_gb=$hold_gb quiet_s=$quiet_s level_s=$level_s purgeable_s=$purgeable_s wire_max_gb=$wire_max_gb budget_s=$budget_s anonhog=$anonhog hog_step_mib=$hog_step_mib"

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

# ---- e, then d: a purgeable texture is volatile before the climb; the real pressure is what empties it, and its state is read
# inside the climb's window, while the hog still holds

# hog_holds FILE : the bytes the hog whose output is FILE holds now (0 once it ended; else the bytes of its last line carrying them)
hog_holds() {
    local b
    [ -s "$1" ] || { printf 0; return; }
    if grep -q '^ANONHOG_END' "$1"; then printf 0; return; fi
    b=$(grep -E '^ANONHOG [a-z0-9]+(=[0-9]+)? bytes=' "$1" | tail -n 1)   # step=K, usr1, cap: the lines that carry bytes
    field "${b:-ANONHOG bytes=0}" bytes
}

# hog_bytes : what the climb's hogs hold together
hog_bytes() { printf '%d' $(( $(hog_holds "$out/hog.txt") + $(hog_holds "$out/hog2.txt") )); }

# write_working_set : SIGUSR1 to the climb at its top (everything held is active again, so there is something to park at the
# level); 0 once its TOUCH line is there
write_working_set() {
    local n0
    n0=$(wc -l < "$out/allocator.txt" | tr -d ' ')
    kill -USR1 "$ALLOC" 2>/dev/null
    wait_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH' 100 "$ALLOC" 'GPUBENCH_ALLOC_CUT|GPUBENCH_END|GPUBENCH_GPU_ERROR' "$n0"
}

# start_hog NAME ALARM HOLD : the hog NAME (hog: the climb's first leg, hog2: its second): steps of --hog-step-mib up to the pad's
# cap, its own alarm at ALARM seconds, under a timer of its own apart from this script (kill_after: ALARM + HOG_GRACE). Its pid is
# HOG or HOG2; 0 once its start line is there
start_hog() {
    local pid
    : > "$out/$1.txt"
    nohup "$anonhog" --step-mib "$hog_step_mib" --cap-mib "$cap_mib" --hold-seconds "$3" --max-seconds "$2" > "$out/$1.txt" 2>&1 &
    pid=$!
    disown
    case $1 in hog) HOG=$pid ;; hog2) HOG2=$pid ;; esac
    kill_after $(($2 + HOG_GRACE)) "$pid" "--max-seconds $2"
    say "HEADROOM_NOTE what=hog name=$1 pid=$pid alarm_s=$2 hold_s=$3"
    wait_line "$out/$1.txt" 'ANONHOG start' 150 "$pid" 'ANONHOG_END|ANONHOG_ERROR'
}

# Without the hog phase d cannot run: NA with the reason, never FAIL (with a hog already running the climb would not be this
# session's). The default path is what the pad has (the hog copied beside this script; in a checkout it is the source directory,
# and tooling/native/piano-anonhog/Makefile builds out/native-tools/piano-anonhog). The cap is swap-pressure-run.sh's rule.
hog_ok=1 hog_why= cap_mib=na
if [ ! -f "$anonhog" ] || [ ! -x "$anonhog" ]; then
    hog_ok=0; hog_why="no piano-anonhog at $anonhog (tooling/native/piano-anonhog/Makefile builds it: --anonhog PATH)"
elif "$PGREP" -x piano-anonhog >/dev/null 2>&1; then
    hog_ok=0; hog_why="a piano-anonhog already runs on this pad (pid $("$PGREP" -x piano-anonhog | head -n 1)): the climb would not be this session's"
else
    memsize=$(read_int hw.memsize)
    if [ "$(read_int machdep.piano_vm_pressure_level)" = na ]; then
        hog_ok=0; hog_why="no machdep.piano_vm_pressure_level here: the climb's readings cannot be made"
    elif [ "$memsize" = na ] || [ "$memsize" -le 0 ]; then
        hog_ok=0; hog_why="hw.memsize is unreadable here: the hog's cap (hw.memsize + 4096 MiB) cannot be made"
    else
        cap_mib=$(( memsize / MIB + 4096 ))
    fi
fi

climb_n=0 warn_seen=0 crit_seen=0 warn_n=0 warn_lv=na warn_t=na warn_bytes=na warn_ch=na crit_lv=na crit_t=na crit_bytes=na crit_ch=na
last_lv=na last_bytes=na level_back_s=na lv_after=na end_t=na end_why= purge_in=0 purge_line= purge_t=na base_rec=na base_par=na
d_jetsam=na
climb_at=() climb_lv=()

# milestone TAG : the reading just taken (the climb's last sample) is kept again under TAG (d-warn, d-critical): the read back's
# tag for that same reading
milestone() {
    cp "$out/samples/d-climb-$climb_n.txt" "$out/samples/$1.txt" && cp "$out/samples/d-climb-$climb_n.kv" "$out/samples/$1.kv"
    put_row "$1" d "" "$held_bytes" "$(date '+%H:%M:%S')"
}

# pressure_climb : d's real-pressure climb. The working set is written first and every TOUCH_S seconds while the level is 0 (the
# kernel parks a connection 10 s after its last call at that level: at the level there must still be something to park). A reading
# every 2 s. The first level >= 1 is the warn reading: SIGUSR1 stops the hog (it holds what it has). WARN_DWELL_S later without a
# level >= 2 a second hog climbs under the first. The first level >= 2 is the critical reading, followed by as many readings at
# that level. --level-s for a stage without its level change, or the cap, is the ceiling. The texture's state is read once more
# while the hogs still hold, the hogs are ended, and the time until the level reads 0 again is taken.
pressure_climb() {
    local n=0 now last_touch since i lv hb tag base_ch l
    if write_working_set; then
        say "HEADROOM_NOTE what=resume-write line=\"$(last_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH')\""
    else
        verdict d climb-write FAIL "no write of the working set before the climb: $(last_line "$out/allocator.txt" 'GPUBENCH_(ALLOC_CUT|END|GPU_ERROR)|.')"
    fi
    last_touch=$(date +%s)   # the kernel's quiet time counts from this write
    sleep 2
    sample d-pre-warn d "" "$held_bytes"
    base_ch=$s_changes base_rec=$(kvget d-pre-warn class_reclaimed) base_par=$(kvget d-pre-warn class_parked)
    d_e0=$(date +%s); d_t0=$(date '+%Y-%m-%d %H:%M:%S')
    say "HEADROOM_PHASE d step_mib=$hog_step_mib cap_mib=$cap_mib level_s=$level_s"
    if ! start_hog hog "$((2 * level_s + 30))" "$((level_s + 60))"; then
        # a hog that is there and cannot run is as good as absent: NA with the reason (its own line, when it printed one)
        hog_ok=0; hog_why="the hog did not start on this pad (no start line; hog.txt)"
        l=$(last_line "$out/hog.txt" '.')
        if [ -n "$l" ]; then hog_why="$hog_why: $l"; fi
        end_why=$hog_why
        stop_proc "$HOG" 20 hog
        klog "$d_t0" 'eventMessage CONTAINS "memorystatus"'
        printf '%s\n' "$KLOG_TEXT" > "$out/jetsam-d.txt"
        d_jetsam=$(count_lines memorystatus)
        return
    fi
    since=$d_e0
    while :; do
        n=$((n + 1)); climb_n=$n
        now=$(date +%s)
        if [ "$warn_seen" = 0 ] && [ $((now - last_touch)) -ge $TOUCH_S ]; then
            last_touch=$now
            if write_working_set; then
                say "HEADROOM_NOTE what=keep-write line=\"$(last_line "$out/allocator.txt" 'GPUBENCH_ALLOC_TOUCH')\""
            else
                last_touch=$((now + 3600))   # the climb is gone: not asked again
                say "HEADROOM_NOTE what=no-keep-write detail=\"the working set was not written during the climb: $(last_line "$out/allocator.txt" 'GPUBENCH_(ALLOC_CUT|END|GPU_ERROR)|.')\""
            fi
        fi
        tag=d-climb-$n
        sample "$tag" d "" "$held_bytes"
        now=$(date +%s)
        hb=$(hog_bytes)
        echo "hog_bytes=$hb" >> "$out/samples/$tag.kv"
        climb_at[$n]=$((now - d_e0)); climb_lv[$n]=$s_level
        say "HEADROOM_LEVEL t=+${climb_at[$n]}s level=$s_level changes=$s_changes passes=$s_passes calls=$s_calls hog_bytes=$hb cache_reclaimed=$(kvget "$tag" class_reclaimed) background_parked=$(kvget "$tag" class_parked)"
        if [ "$s_level" != na ]; then last_lv=$s_level; fi
        last_bytes=$hb
        if [ "$purge_in" = 0 ]; then
            purge_line=$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE state=')
            if [ -n "$purge_line" ]; then
                purge_in=1; purge_t=$((now - d_e0))
                say "HEADROOM_NOTE what=purgeable-in-window t=+$purge_t s level=$s_level hog_bytes=$hb line=\"$purge_line\""
            fi
        fi
        if [ "$warn_seen" = 0 ]; then
            if [ "$s_level" != na ] && [ "$s_level" -ge 1 ]; then
                warn_seen=1; warn_n=$n; warn_lv=$s_level; warn_t=${climb_at[$n]}; warn_bytes=$hb
                if [ "$s_changes" != na ] && [ "$base_ch" != na ]; then warn_ch=$((s_changes - base_ch)); fi
                milestone d-warn
                kill -USR1 "$HOG" 2>/dev/null
                since=$now
                say "HEADROOM_LEVEL event=warn t=+$warn_t s level=$warn_lv hog_bytes=$hb changes=+$warn_ch"
            elif [ $((now - d_e0)) -ge "$level_s" ]; then
                end_why="+$((now - d_e0)) s is --level-s and the level did not change (the hog holds $hb B)"; break
            elif ! alive "$HOG" || grep -q '^ANONHOG_END' "$out/hog.txt" 2>/dev/null; then
                end_why="the hog ended before the level rose (it held $hb B): $(last_line "$out/hog.txt" 'ANONHOG_END|ANONHOG_(term|timeout|orphan|hold-end)|ANONHOG_ERROR|.')"
                break
            elif grep -q '^ANONHOG cap ' "$out/hog.txt" 2>/dev/null; then
                end_why="the cap ($cap_mib MiB) is reached and the level did not change (the hog holds $hb B)"; break
            fi
        elif [ "$crit_seen" = 0 ]; then
            if [ "$s_level" != na ] && [ "$s_level" -ge 2 ]; then
                crit_seen=1; crit_lv=$s_level; crit_t=${climb_at[$n]}; crit_bytes=$hb
                if [ "$s_changes" != na ] && [ "$warn_ch" != na ]; then crit_ch=$((s_changes - base_ch - warn_ch)); fi
                milestone d-critical
                if [ -n "$HOG2" ] && alive "$HOG2"; then kill -USR1 "$HOG2" 2>/dev/null; fi
                since=$now   # the critical dwell: WARN_DWELL_S of readings at that level (the background step parks a second after the last write)
                say "HEADROOM_LEVEL event=critical t=+$crit_t s level=$crit_lv hog_bytes=$hb changes=+$crit_ch since the warn reading"
            elif [ $((now - since)) -ge "$level_s" ]; then
                end_why="+$((now - since)) s after the warn reading is --level-s and the level did not reach 2 (the hogs hold $hb B)"; break
            elif [ -n "$HOG2" ] && { ! alive "$HOG2" || grep -q '^ANONHOG_END' "$out/hog2.txt" 2>/dev/null; }; then
                end_why="the second hog ended before the level reached 2 (the hogs held $hb B): $(last_line "$out/hog2.txt" 'ANONHOG_END|ANONHOG_(term|timeout|orphan|hold-end)|ANONHOG_ERROR|.')"
                break
            elif [ -n "$HOG2" ] && grep -q '^ANONHOG cap ' "$out/hog2.txt" 2>/dev/null; then
                end_why="the second hog reached the cap ($cap_mib MiB) and the level did not reach 2 (the hogs hold $hb B)"; break
            elif [ -z "$HOG2" ] && [ $((now - since)) -ge "$WARN_DWELL_S" ]; then
                if ! alive "$HOG" || grep -q '^ANONHOG_END' "$out/hog.txt" 2>/dev/null; then
                    end_why="the hog's hold ended before the level reached 2 (it held $hb B): $(last_line "$out/hog.txt" 'ANONHOG_END|ANONHOG_(term|timeout|orphan|hold-end)|ANONHOG_ERROR|.')"
                    break
                fi
                if ! start_hog hog2 "$((level_s + 30))" 30; then
                    end_why="the second hog did not start: $(last_line "$out/hog2.txt" '.')"; break
                fi
                say "HEADROOM_NOTE what=second-hog pid=$HOG2 detail=\"the level stayed below 2 for $WARN_DWELL_S s of the first hog's hold: a second hog climbs under it\""
            fi
        elif [ $((now - since)) -ge "$WARN_DWELL_S" ]; then
            break   # the critical reading is taken: its dwell is over
        fi
        # a first reading already of 2 or more is the warn and the critical reading at once
        if [ "$warn_seen" = 1 ] && [ "$crit_seen" = 0 ] && [ "$n" = "$warn_n" ] && [ "$warn_lv" -ge 2 ]; then
            crit_seen=1; crit_lv=$warn_lv; crit_t=$warn_t; crit_bytes=$warn_bytes; crit_ch=0
            milestone d-critical
            say "HEADROOM_LEVEL event=critical t=+$crit_t s level=$crit_lv hog_bytes=$crit_bytes changes=+0 since the warn reading (the same reading)"
        fi
        sleep 2
    done
    # the window's end: the second hog's climb stops; the texture is looked at once more while the hogs still hold; then they end
    if [ -n "$HOG2" ] && alive "$HOG2"; then kill -USR1 "$HOG2" 2>/dev/null; fi
    since=$(date +%s)
    while [ "$purge_in" = 0 ] && [ $(( $(date +%s) - since )) -lt 3 ]; do
        purge_line=$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE state=')
        if [ -n "$purge_line" ]; then
            purge_in=1; purge_t=$(( $(date +%s) - d_e0 ))
            say "HEADROOM_NOTE what=purgeable-in-window t=+$purge_t s level=${last_lv:-na} hog_bytes=$last_bytes line=\"$purge_line\""
        else
            sleep 0.5
        fi
    done
    stop_proc "$HOG" 20 hog
    stop_proc "${HOG2:-0}" 20 hog2
    end_t=$(( $(date +%s) - d_e0 ))
    say "HEADROOM_NOTE what=window-end t=+$end_t s level=${last_lv:-na} hog_bytes=${last_bytes:-na} hog1=\"$(last_line "$out/hog.txt" 'ANONHOG_END')\" hog2=\"$(last_line "$out/hog2.txt" 'ANONHOG_END')\" detail=\"${end_why:-the critical reading}\""
    since=$(date +%s); lv_after=$last_lv
    for ((i = 0; i < LEVEL_GRACE / 2; i++)); do
        lv=$(read_int machdep.piano_vm_pressure_level)
        if [ "$lv" != na ] && [ "$lv" -eq 0 ]; then level_back_s=$(( $(date +%s) - since )); break; fi
        if [ "$lv" != na ]; then lv_after=$lv; fi
        sleep 2
    done
    sleep 2
    sample d-after-critical d "" "$held_bytes"
    klog "$d_t0" 'eventMessage CONTAINS "memorystatus"'
    printf '%s\n' "$KLOG_TEXT" > "$out/jetsam-d.txt"   # the jetsam lines of the window; counted here: a later klog replaces the text
    d_jetsam=$(count_lines memorystatus)
}

if [ "$hog_ok" = 1 ]; then
    # the texture's wait covers the whole window (the climb's two ceilings): it must still be watching when the level rises
    d_wait=$((purgeable_s + 2 * level_s + WARN_DWELL_S + 30))
    : > "$out/purgeable.txt"
    nohup "$bin" --purgeable-test --wait "$d_wait" --out "$out/purgeable.txt" > "$out/purgeable.log" 2>&1 &
    PURGE=$!
    disown
    kill_after $((d_wait + LEVEL_GRACE)) "$PURGE" --purgeable-test
    if wait_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE phase=marked' 150 "$PURGE" 'GPUBENCH_END|GPUBENCH_ERROR'; then
        verdict e marked PASS "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE phase=marked')"
    else
        verdict e marked FAIL "the texture was not marked volatile: $(last_line "$out/purgeable.txt" 'GPUBENCH_(ERROR|PURGEABLE|END)|.')"
    fi
    pressure_climb
fi
klog "$T0" 'eventMessage CONTAINS "clients"'
printf '%s\n' "$KLOG_TEXT" > "$out/clients-after.txt"

# ---- d read back: the kernel raised the level by the hog's bytes, the classes ran in order, the level is 0 again

# rose BASE VALUE : yes when VALUE is a number above BASE
rose() { case $1$2 in ''|*na*) printf no ;; *) if [ "$2" -gt "$1" ]; then printf yes; else printf no; fi ;; esac; }
# reading_at N : climb reading N for a detail: its time and its level
reading_at() { printf '+%s s at d-climb-%s (level %s)' "${climb_at[$1]}" "$1" "${climb_lv[$1]}"; }

if [ "$hog_ok" = 1 ]; then
# the level over the readings: each level and the first and last reading it was read at
lv_seq= i=1
while [ "$i" -le "$climb_n" ]; do
    j=$i
    while [ $((j + 1)) -le "$climb_n" ] && [ "${climb_lv[$((j + 1))]}" = "${climb_lv[$i]}" ]; do j=$((j + 1)); done
    if [ "$i" = "$j" ]; then lv_seq="$lv_seq ${climb_lv[$i]}@+${climb_at[$i]}s"; else lv_seq="$lv_seq ${climb_lv[$i]}@+${climb_at[$i]}..${climb_at[$j]}s"; fi
    i=$((j + 1))
done
lv_seq="the level over the readings:${lv_seq:- none}"
if [ "$climb_n" -gt 0 ]; then last_show="level $last_lv at the last reading"; else last_show="no reading"; fi
if [ "$warn_seen" = 1 ]; then
    verdict d warn-level PASS "level $warn_lv at +$warn_t s with the hog holding $warn_bytes B (changes +$warn_ch; $lv_seq)"
else
    verdict d warn-level FAIL "$last_show: $end_why ($lv_seq)"
fi
if [ "$crit_seen" = 1 ]; then
    verdict d critical-level PASS "level $crit_lv at +$crit_t s with the hogs holding $crit_bytes B (changes +$crit_ch since the warn reading; $lv_seq)"
else
    verdict d critical-level FAIL "$last_show: ${end_why:-the window ended without a reading of 2} ($lv_seq)"
fi
d_rec=$(delta d-pre-warn d-after-critical reclaimed)
if [ "$d_rec" = na ]; then verdict d reclaimed NA "no reclaimed column here"
elif [ "$d_rec" -gt 0 ]; then verdict d reclaimed PASS "reclaimed rose $d_rec B over the climb ($(delta d-pre-warn d-after-critical class_reclaimed) B over every row)"
else verdict d reclaimed FAIL "reclaimed moved $d_rec B over the climb"; fi

# the classes over the whole window, from the 2 s readings: CACHE's mark is reclaimed risen, BACKGROUND's parked risen; the
# first reading of each decides the order
cache_i=0 back_i=0 i=1
while [ "$i" -le "$climb_n" ]; do
    if [ "$cache_i" = 0 ] && [ "$(rose "$base_rec" "$(kvget "d-climb-$i" class_reclaimed)")" = yes ]; then cache_i=$i; fi
    if [ "$back_i" = 0 ] && [ "$(rose "$base_par" "$(kvget "d-climb-$i" class_parked)")" = yes ]; then back_i=$i; fi
    i=$((i + 1))
done
d_cache=$(delta d-pre-warn d-after-critical class_reclaimed); d_back=$(delta d-pre-warn d-after-critical class_parked)
if [ "$base_rec" = na ] || [ "$base_par" = na ]; then verdict d class-order NA "no ledger rows to read the classes from"
elif [ "$cache_i" -eq 0 ] && [ "$back_i" -eq 0 ]; then
    verdict d class-order FAIL "neither class moved over the window ($climb_n readings): CACHE reclaimed $d_cache B, BACKGROUND parked $d_back B"
elif [ "$cache_i" -eq 0 ]; then
    verdict d class-order FAIL "BACKGROUND parked rose $(reading_at "$back_i") before any CACHE reclaim ($d_cache B over the window)"
elif [ "$back_i" -eq 0 ]; then
    verdict d class-order FAIL "CACHE reclaimed rose $(reading_at "$cache_i"); BACKGROUND parked did not rise after it ($d_back B over the window)"
elif [ "$cache_i" -le "$back_i" ]; then
    verdict d class-order PASS "CACHE reclaimed rose $(reading_at "$cache_i"); BACKGROUND parked rose $(reading_at "$back_i"): CACHE first ($climb_n readings)"
else
    if [ "${climb_lv[$back_i]}" = 0 ]; then order_note="; the park came at level 0 (the normal level's 10 s quiet rule), before any pressure pass"
    else order_note=": CACHE was not first"; fi
    verdict d class-order FAIL "BACKGROUND parked rose $(reading_at "$back_i") before CACHE reclaimed rose $(reading_at "$cache_i")$order_note"
fi
if [ "$warn_seen" = 0 ]; then verdict d level-back NA "the level never rose: nothing to come back"
elif [ "$level_back_s" = na ]; then verdict d level-back FAIL "the level still reads $lv_after $LEVEL_GRACE s after the hogs were ended (hog.txt, hog2.txt)"
else verdict d level-back PASS "the level is 0 again $level_back_s s after the hogs were ended (it read $last_lv at +$end_t s)"; fi
if [ "$d_jetsam" = na ]; then verdict d jetsam NA "the kernel's log is not readable here"
else verdict d jetsam PASS "$d_jetsam memorystatus lines in the climb window (jetsam-d.txt; recorded, not graded)"; fi

# ---- e read back: the texture's state is the one read inside the window, while the hog still held

kill -TERM "$PURGE" 2>/dev/null   # the window is over: what the texture reads at its end is the record, not the verdict
wait_line "$out/purgeable.txt" 'GPUBENCH_END' 150 "$PURGE"
pstate=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE state=')" state)
prefill=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_PURGEABLE refill=')" refill)
prc=$(field "$(last_line "$out/purgeable.txt" 'GPUBENCH_END')" rc)
pin_state=$(field "${purge_line:-state=none}" state)
if [ "$purge_in" = 1 ] && [ "$pin_state" = empty ] && [ "$prefill" = ok ] && [ "$prc" = 0 ]; then
    verdict e purgeable-empty PASS "$purge_line; read inside the window at +$purge_t s; refilled"
elif [ "$purge_in" = 1 ]; then
    verdict e purgeable-empty FAIL "state=$pin_state read inside the window at +$purge_t s ($purge_line): the texture was not discarded; refill=${prefill:-none} rc=${prc:-none} (purgeable.txt)"
else
    verdict e purgeable-empty FAIL "state=${pstate:-none} read after the window (the hogs were ended at +${end_t:-na} s, the window's last level ${last_lv:-na}): the texture was not discarded while the pressure held; refill=${prefill:-none} rc=${prc:-none} (purgeable.txt)"
fi
else
    # without a climb there is nothing to read: NA with the reason, never FAIL
    for c in warn-level critical-level reclaimed class-order level-back jetsam; do verdict d $c NA "$hog_why"; done
    verdict e purgeable-empty NA "$hog_why"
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
