#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# run_host_jobs reports each task by the status the task itself recorded: a pass, a set -e abort, a plain non-zero
# return and a killed task (no status written: 125), in the parallel and the serial path. Before 2026-12-15 the
# parallel path read 'wait PID', which bash 3.2 can answer with 127 for a passed task it has already reaped.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/host-test-jobs.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cat > "$work/suite.sh" <<'SUITE'
#!/bin/bash
set -euo pipefail
source "$1"; shift
task() {
  case $1 in
    3) false; echo "after-false $1" ;;
    7) return 4 ;;
    9) kill -9 "$(sh -c 'echo $PPID')" ;;
    *) sleep "0.$(( $1 % 4 ))"; echo "ok $1" ;;
  esac
}
mkdir -p "$SCRATCH"
run_host_jobs "$SCRATCH" task "$@"
SUITE
check() {
  local name=$1 jobs=$2 want_rc=$3 want_fail=$4 want_ok=$5; shift 5
  local rc=0
  SCRATCH="$work/$name" CI_SUBJOBS=$jobs /bin/bash "$work/suite.sh" "$here/host-test-jobs.sh" "$@" > "$work/$name.out" 2> "$work/$name.err" || rc=$?
  local fails ok
  fails=$(grep -o '^[0-9]* failed (exit [0-9]*)' "$work/$name.err" | tr '\n' ' ' || true)
  ok=$(grep -c '^ok ' "$work/$name.out" || true)
  if [ "$rc" != "$want_rc" ] || [ "$fails" != "$want_fail" ] || [ "$ok" != "$want_ok" ] || grep -q after-false "$work/$name.out" "$work/$name.err"; then
    echo "FAIL $name: rc=$rc (want $want_rc) failures [$fails] (want [$want_fail]) ok=$ok (want $want_ok)"; exit 1
  fi
  echo "PASS $name: rc=$rc failures [$fails] ok=$ok"
}
check all-pass 4 0 '' 12 $(seq 0 2) $(seq 4 6) $(seq 10 15)
check mixed 4 1 '3 failed (exit 1) 7 failed (exit 4) 9 failed (exit 125) ' 18 $(seq 0 20)
check killed-alone 4 125 '9 failed (exit 125) ' 0 9
check serial 1 1 '' 2 0 1 3 7
echo "PASS: run_host_jobs reports each task's own status"
