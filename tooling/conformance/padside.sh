#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# padside.sh: the target side of tooling/conformance (conformance.py drives it). The same script runs on the oracle Mac (called
# locally) and on a tablet (called through the ssh wrapper), so both sides share one watchdog, one counter read and one file
# layout. bash 3.2 only (the tablet has no Python). Nothing outside ROOT is written; only processes this script started are
# signalled (the shard's own process group).
#
#   padside.sh probe ROOT
#   padside.sh shard ROOT RUN SHARD MODE CASE_TIMEOUT SHARD_TIMEOUT BINDIR [VAR=VALUE ...] -- PROGRAM [ARGS ...]  < CASEFILE
#        MODE batch:   one process runs every case of the shard; ARGS may hold __CASEFILE__ (the shard's case file),
#                      __GTESTFILTER__ (the cases joined with ':'), __SHARDDIR__ (a per-shard output folder)
#        MODE percase: one process per case; a case line is NAME<TAB>ARGS (split on blanks, no globbing): PROGRAM ARGS runs
#                      it; output is framed by "@@CASE NAME" and "@@END NAME rc=N wd=..." lines in SHARD.out
#        MODE list:    PROGRAM ARGS once, no case file (the target's own case list)
#      CASE_TIMEOUT: seconds without any output growth (batch / list) or one case's time (percase) before the process group
#      is ended (TERM, then KILL after 3 s). SHARD_TIMEOUT: the whole shard's limit (0 = none).
#        MODE+put (batch+put, percase+put): the case file is RUN/SHARD.cases.in, stored by "put" (a GUI-session shard's stdin
#        is the sudo secret, which nothing here reads); otherwise it is stdin.
#   padside.sh put ROOT RUN SHARD < CASEFILE     stores the shard's case file for the next "shard" call
#   padside.sh logwin ROOT RUN SHARD PREDICATE   the unified log of the shard's window on stdout (KEY/TOKEN/SECRET/PASSWORD lines dropped)
#   padside.sh fetch ROOT RUN SHARD              tar of the shard's files on stdout
#   padside.sh sums ROOT SUBDIR                  sha256 of every file below ROOT/SUBDIR (push check)
set -u
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
CMD=${1:-}; shift || true
CTRS="machdep.piano_gpu_recovery machdep.piano_gpu_state machdep.piano_gpu_refusals"
die() { echo "PADSIDE-ERROR $*"; exit 64; }
redact() { /usr/bin/grep -v -i -E 'key|token|secret|password|serial|mac.?address|ssid|crashreporter' || true; }
counters() {  # one "== name" block per GPU counter; "absent" where the kernel has no such sysctl (the Mac)
  local n
  for n in $CTRS; do
    echo "== $n"
    /usr/sbin/sysctl -n "$n" 2>/dev/null | /usr/bin/head -c 4000 || true
    /usr/sbin/sysctl -n "$n" > /dev/null 2>&1 || echo "absent"
  done
}
guipids() { echo "ws=$(/usr/bin/pgrep -x WindowServer | /usr/bin/head -1) dock=$(/usr/bin/pgrep -x Dock | /usr/bin/head -1) finder=$(/usr/bin/pgrep -x Finder | /usr/bin/head -1) ws_ips=$(/bin/ls /Library/Logs/DiagnosticReports 2>/dev/null | /usr/bin/grep -c '^WindowServer.*\.ips$')"; }
safe() { [[ "$1" =~ ^[A-Za-z0-9._-]+$ ]] || die "bad name '$1'"; }
safesub() { [[ "$1" =~ ^[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)?$ && ! "$1" =~ (^|/)\.\.?(/|$) ]] || die "bad path '$1'"; }
fsize() { local s=0 f; for f in "$@"; do [ -f "$f" ] && s=$((s + $(/usr/bin/stat -f %z "$f"))); done; echo $s; }
# emit FILE LIMIT: the file, or its first 3/4 and last 1/4 of LIMIT bytes with a "@@TRUNCATED N bytes" line between (a
# result line printed last survives), always ending in a newline (so the next marker line starts a line)
emit() {
  local f=$1 lim=$2 n; n=$(fsize "$f")
  if [ "$n" -le "$lim" ]; then /bin/cat "$f"
  else /usr/bin/head -c $((lim * 3 / 4)) "$f"; printf '\n@@TRUNCATED %s bytes\n' "$n"; /usr/bin/tail -c $((lim / 4)) "$f"; fi
  if [ "$n" -gt 0 ] && [ -n "$(/usr/bin/tail -c 1 "$f")" ]; then echo; fi
  return 0
}

# watch OUT ERR STALL TOTAL argv...: runs argv in its own process group; sets RC and WD ("" | stall | total)
watch() {
  local out=$1 err=$2 stall=$3 total=$4; shift 4
  set -m
  "$@" > "$out" 2> "$err" < /dev/null &
  local p=$! t0 now last size lastsize=-1
  set +m
  echo "$p" > "$SD.pid"
  t0=$(/bin/date +%s); last=$t0; WD=""
  while /bin/kill -0 "$p" 2>/dev/null; do
    /bin/sleep 0.5
    now=$(/bin/date +%s); size=$(fsize "$out" "$err")
    if [ "$size" != "$lastsize" ]; then lastsize=$size; last=$now; fi
    if [ "$stall" -gt 0 ] && [ $((now - last)) -ge "$stall" ]; then WD=stall; fi
    if [ "$total" -gt 0 ] && [ $((now - t0)) -ge "$total" ]; then WD=total; fi
    if [ -n "$WD" ]; then
      /bin/kill -TERM -- "-$p" 2>/dev/null || /bin/kill -TERM "$p" 2>/dev/null
      local i=0; while [ $i -lt 6 ] && /bin/kill -0 "$p" 2>/dev/null; do /bin/sleep 0.5; i=$((i + 1)); done
      /bin/kill -KILL -- "-$p" 2>/dev/null || /bin/kill -KILL "$p" 2>/dev/null
      break
    fi
  done
  wait "$p"; RC=$?
}

case "$CMD" in
probe)
  ROOT=${1:?root}; /bin/mkdir -p "$ROOT/runs" "$ROOT/bin" || die "cannot create $ROOT"
  echo "PROBE host_os=$(/usr/bin/sw_vers -productVersion 2>/dev/null) build=$(/usr/bin/sw_vers -buildVersion 2>/dev/null) arch=$(/usr/bin/uname -m)"
  echo "PROBE boottime=$(/usr/sbin/sysctl -n kern.boottime 2>/dev/null | /usr/bin/sed -E 's/.*sec = ([0-9]+),.*/\1/') now=$(/bin/date +%s) console=$(/usr/bin/stat -f %Su /dev/console 2>/dev/null) user=$(/usr/bin/id -un)"
  echo "PROBE $(guipids)"
  echo "PROBE free_kb=$(/bin/df -k "$ROOT" | /usr/bin/awk 'NR==2{print $4}')"
  for f in /System/Library/Extensions/NativeAdrenoMetal*.bundle/Contents/MacOS/NativeAdrenoMetal \
           /System/Library/Extensions/NativeAdrenoMetal*.bundle/Contents/MacOS/libpiano_a830_direct.dylib; do
    [ -f "$f" ] && echo "PROBE driver $(/usr/bin/shasum -a 256 "$f" | /usr/bin/cut -c1-16) ${f#/System/Library/Extensions/}"
  done
  counters | /usr/bin/sed 's/^/PROBE-CTR /'
  echo "PROBE-END"
  ;;
shard)
  [ $# -ge 9 ] || die "shard needs ROOT RUN SHARD MODE CASE_TIMEOUT SHARD_TIMEOUT BINDIR [VAR=VALUE ...] -- PROGRAM"
  ROOT=$1 RUN=$2 SHARD=$3 MODE=$4 CTO=$5 STO=$6 BINDIR=$7; shift 7
  safe "$RUN"; safe "$SHARD"
  PUT=0; case "$MODE" in *+put) PUT=1; MODE=${MODE%+put};; esac
  case "$MODE" in batch|percase|list) ;; *) die "bad mode '$MODE'";; esac
  [[ "$CTO" =~ ^[0-9]+$ ]] && [[ "$STO" =~ ^[0-9]+$ ]] || die "bad timeouts"
  ENVV=()
  while [ $# -gt 0 ] && [ "$1" != "--" ]; do
    [[ "$1" =~ ^[A-Za-z_][A-Za-z0-9_]*= ]] || die "bad env '$1'"; ENVV+=("$1"); shift
  done
  [ "${1:-}" = "--" ] || die "missing --"; shift
  [ $# -ge 1 ] || die "missing program"
  D=$ROOT/runs/$RUN; SD=$D/$SHARD; /bin/mkdir -p "$D" "$SD.d" || die "cannot create $D"
  /bin/rm -f "$SD".cases "$SD".out "$SD".err "$SD".end "$SD".ctr0 "$SD".ctr1 "$SD".gui0 "$SD".gui1 "$SD".ips "$SD".log "$SD".pid "$SD".start
  if [ "$MODE" = list ]; then : > "$SD.cases"
  elif [ $PUT = 1 ]; then /bin/mv -f "$SD.cases.in" "$SD.cases" 2>/dev/null || die "no case file put for $SHARD"
  else /bin/rm -f "$SD.cases.in"; /bin/cat > "$SD.cases"; fi
  cd "$ROOT/bin/$BINDIR" 2>/dev/null || cd "$BINDIR" 2>/dev/null || die "no bin dir $BINDIR"
  PROG=$1; shift
  case "$PROG" in /*) ;; *) PROG=$PWD/$PROG;; esac
  [ -x "$PROG" ] || die "not executable: $PROG"
  FILTER=$(/usr/bin/paste -s -d: "$SD.cases" 2>/dev/null)
  ARGS=()
  for a in "$@"; do
    a=${a//__CASEFILE__/$SD.cases}; a=${a//__GTESTFILTER__/$FILTER}; a=${a//__SHARDDIR__/$SD.d}; ARGS+=("$a")
  done
  counters > "$SD.ctr0"; guipids > "$SD.gui0"
  T0=$(/bin/date +%s); echo "start_epoch=$T0 start=$(/bin/date '+%Y-%m-%d %H:%M:%S')" > "$SD.start"
  if [ "$MODE" = percase ]; then
    : > "$SD.out"; : > "$SD.err"; RC=0; WD=""; NC=0
    while IFS=$'\t' read -r NAME CARGS; do
      [ -n "$NAME" ] || continue
      NC=$((NC + 1))
      echo "@@CASE $NAME" >> "$SD.out"
      set -f; CA=($CARGS); set +f
      watch "$SD.c.out" "$SD.c.err" 0 "$CTO" /usr/bin/env ${ENVV[@]+"${ENVV[@]}"} "$PROG" ${ARGS[@]+"${ARGS[@]}"} ${CA[@]+"${CA[@]}"}
      emit "$SD.c.out" 65536 >> "$SD.out"; emit "$SD.c.err" 16384 >> "$SD.err"
      echo "@@END $NAME rc=$RC wd=${WD:-none}" >> "$SD.out"
      if [ "$STO" -gt 0 ] && [ $(($(/bin/date +%s) - T0)) -ge "$STO" ]; then WD=total; break; fi
    done < "$SD.cases"
    /bin/rm -f "$SD.c.out" "$SD.c.err"
  else
    watch "$SD.out" "$SD.err" "$CTO" "$STO" /usr/bin/env ${ENVV[@]+"${ENVV[@]}"} "$PROG" ${ARGS[@]+"${ARGS[@]}"}
  fi
  T1=$(/bin/date +%s)
  echo "end_epoch=$T1 end=$(/bin/date '+%Y-%m-%d %H:%M:%S')" >> "$SD.start"
  if [ "$RC" -ge 128 ] && [ -z "$WD" ] && [ "$MODE" != percase ]; then  # a crash: keep the newest report of this program
    /bin/sleep 3
    EXE=${PROG##*/}
    for dir in "$HOME/Library/Logs/DiagnosticReports" /Library/Logs/DiagnosticReports; do
      F=$(/usr/bin/find "$dir" -maxdepth 1 -name "$EXE*.ips" -newer "$SD.ctr0" 2>/dev/null | /usr/bin/head -1)
      [ -n "$F" ] && { /usr/bin/head -c 400000 "$F" | redact > "$SD.ips"; break; }
    done
  fi
  counters > "$SD.ctr1"; guipids > "$SD.gui1"
  echo "rc=$RC wd=${WD:-none} elapsed=$((T1 - T0)) mode=$MODE" > "$SD.end"
  /bin/rm -f "$SD.pid"
  /bin/rmdir "$SD.d" 2>/dev/null
  echo "SHARD-END $(/bin/cat "$SD.end")"
  ;;
put)
  ROOT=${1:?} RUN=${2:?} SHARD=${3:?}; safe "$RUN"; safe "$SHARD"
  /bin/mkdir -p "$ROOT/runs/$RUN" || die "cannot create run folder"
  /bin/cat > "$ROOT/runs/$RUN/$SHARD.cases.in.new" && /bin/mv -f "$ROOT/runs/$RUN/$SHARD.cases.in.new" "$ROOT/runs/$RUN/$SHARD.cases.in" \
    || die "cannot store the case file"
  echo "PUT-END $(/usr/bin/wc -l < "$ROOT/runs/$RUN/$SHARD.cases.in" | /usr/bin/tr -d ' ')"
  ;;
logwin)
  ROOT=${1:?} RUN=${2:?} SHARD=${3:?} PRED=${4:?}; safe "$RUN"; safe "$SHARD"
  SD=$ROOT/runs/$RUN/$SHARD; [ -f "$SD.start" ] || die "no shard $SHARD"
  S=$(/usr/bin/sed -n 's/^start_epoch=[0-9]* start=//p' "$SD.start"); E=$(/usr/bin/sed -n 's/^end_epoch=[0-9]* end=//p' "$SD.start")
  [ -n "$S" ] || die "no start time in $SD.start"
  [ -n "$E" ] || E=$(/bin/date '+%Y-%m-%d %H:%M:%S')
  # one second of margin after the end (the last lines of a dying process)
  E2=$(/bin/date -j -v+2S -f '%Y-%m-%d %H:%M:%S' "$E" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "$E")
  /usr/bin/log show --style compact --start "$S" --end "$E2" --predicate "$PRED" 2>&1 | redact | /usr/bin/head -c 2000000
  echo "LOGWIN-END"
  ;;
fetch)
  ROOT=${1:?} RUN=${2:?} SHARD=${3:?}; safe "$RUN"; safe "$SHARD"
  cd "$ROOT/runs/$RUN" || die "no run"
  COPYFILE_DISABLE=1 /usr/bin/tar cf - $(/bin/ls -d "$SHARD".* 2>/dev/null)   # no ._ AppleDouble members
  ;;
sums)
  ROOT=${1:?} SUB=${2:?}; safesub "$SUB"
  cd "$ROOT/bin/$SUB" 2>/dev/null || { echo "SUMS-NONE"; exit 0; }
  /usr/bin/find . -type f ! -name '.*' | /usr/bin/sort | while read -r f; do /usr/bin/shasum -a 256 "$f"; done
  echo "SUMS-END"
  ;;
*) die "usage: padside.sh probe|shard|put|logwin|fetch|sums ...";;
esac
