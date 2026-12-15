#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
host_job_limit() {
  local limit=${CI_SUBJOBS:-2} cpus
  case $limit in
    [1-4]) ;;
    0*|*[!0-9]*)
      printf 'CI_SUBJOBS must be a positive integer\n' >&2
      return 2
      ;;
    *) limit=4 ;;
  esac
  cpus=$(getconf _NPROCESSORS_ONLN 2>/dev/null || true)
  [[ $cpus =~ ^[1-9][0-9]*$ ]] || cpus=1
  if (( limit > cpus )); then limit=$cpus; fi
  if [[ ${SELFTEST_SUBJOB_LIMIT:-} =~ ^[1-9][0-9]*$ ]] && (( limit > SELFTEST_SUBJOB_LIMIT )); then
    limit=$SELFTEST_SUBJOB_LIMIT
  fi
  printf '%d\n' "$limit"
}

# Run independent compile-and-test tasks from a wrapper with set -e enabled.
run_host_jobs() {
  local scratch=$1 run=$2
  shift 2
  local limit i test status failed=0
  local -a tests=("$@") pids
  limit=$(host_job_limit)
  if (( limit == 1 )); then
    for test in "${tests[@]}"; do
      "$run" "$test"
    done
    return
  fi

  for i in "${!tests[@]}"; do
    # Bash 3.2 has no wait -n. Refill any free slot, even while the oldest task is still running.
    while (( $(jobs -pr | wc -l) >= limit )); do
      sleep 0.1
    done
    # Each task records its own exit status: bash 3.2 can forget a reaped task, and 'wait PID' then answers 127
    # ("not a child of this shell") for a task that passed (PianoVideo suite 2026-12-15: hevc_host, then
    # native_two_session_host, each with an all-PASS log). The EXIT trap keeps set -e's abort-on-first-failure.
    ( trap 'echo $? > "$scratch/job-$i.rc"' EXIT; "$run" "${tests[i]}" ) > "$scratch/job-$i.log" 2>&1 &
    pids[i]=$!
  done
  # Wait for every task before the caller removes its scratch directory. Replay each diagnostic intact.
  for i in "${!tests[@]}"; do
    wait "${pids[i]}" 2>/dev/null || true
    status=$(cat "$scratch/job-$i.rc" 2>/dev/null || echo 125)
    if [ "$status" = 0 ]; then
      cat "$scratch/job-$i.log"
    else
      printf '%s failed (exit %d)\n' "${tests[i]}" "$status" >&2
      cat "$scratch/job-$i.log" >&2
      if (( failed == 0 )); then failed=$status; fi
    fi
  done
  return "$failed"
}
