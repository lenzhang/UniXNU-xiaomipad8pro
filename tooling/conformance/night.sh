#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# night.sh PAD WORK [SUITE ...]: the night sweep on one tablet, one suite after another, each against its newest Mac oracle
# (WORK/oracle/SUITE-mac-r*, newest by time). Per suite: run (resumable, WORK/runs/SUITE-PAD-TAG), report against the
# expectation file, triage of the NEW groups, report again with the triage verdicts.
#   GUI-DOWN (run or triage exit 4) ends the night at once: the desktop died during that shard (RUN_DIR/GUI-DOWN names it).
#   A resumable stop (exit 2: wait limit, setup failure, max shards) moves on to the next suite; calling night.sh again later
#   continues every suite where it stopped.
# Environment: CONFORMANCE_SUITES (spec folder, default suites/ next to this script), CONFORMANCE_NIGHT_ARGS (arguments for
# run and triage, default "--max-hold-min 0"; e.g. "--max-hold-min 15" in daytime; "--gui-session FILE --log-sudo FILE" for
# suites that open windows), CONFORMANCE_RUN_ARGS (run only, e.g.
# "--env VAR=VALUE"), CONFORMANCE_TAG (run folder suffix, default "night"), CONFORMANCE_STOP_ON_STOP=1 (a resumable stop
# ends the sequence instead of moving on: daytime, so that one wait limit is not followed by another), and the runner's own
# (CONFORMANCE_SSH, CONFORMANCE_LOCK_DIR, ...). CONFORMANCE_PYTHON: a Python 3.12 or later (default python3 on PATH).
set -u
PAD=${1:?usage: night.sh PAD WORK [SUITE ...]}
W=${2:?usage: night.sh PAD WORK [SUITE ...]}
shift 2
CF=$(cd "$(dirname "$0")" && pwd)
SPECS=${CONFORMANCE_SUITES:-$CF/suites}
PY=${CONFORMANCE_PYTHON:-python3}
"$PY" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null || { echo "night: $PY is not Python 3.12 or later (set CONFORMANCE_PYTHON)"; exit 2; }
SUITES=${*:-direct-metal metalmatrix dawn-end2end angle-gles2 angle-gles3 angle-end2end glcts-gl41 vk-cts-sel1}
read -r -a EXTRA <<< "${CONFORMANCE_NIGHT_ARGS---max-hold-min 0}"
read -r -a RUNX <<< "${CONFORMANCE_RUN_ARGS-}"
summary=()
for s in $SUITES; do
  R=$W/runs/$s-$PAD-${CONFORMANCE_TAG:-night}
  if [ "$s" = direct-metal ]; then
    # Independent expectations. Never rerun or continue past a bad shard.
    "$PY" "$CF/conformance.py" run --suite "$SPECS/$s.json" --target "$PAD" --run-dir "$R" --bin-root "$W/bin" \
      --max-wait-min 30 ${EXTRA[@]+"${EXTRA[@]}"} ${RUNX[@]+"${RUNX[@]}"} || exit $?
    summary+=("$s: see $R/ledger.json")
    continue
  fi
  O=$(ls -td "$W"/oracle/"$s"-mac-r* 2>/dev/null | head -1)
  [ -n "$O" ] || { echo "night: no Mac oracle for $s under $W/oracle: skipped"; summary+=("$s: no oracle"); continue; }
  SEL=()
  [ "$s" = vk-cts-sel1 ] && SEL=(--oracle-select "$O:pass,fail")   # MoltenVK's NotSupported two thirds stay out
  echo "night: $s on $PAD (oracle $O, run $R)"
  "$PY" "$CF/conformance.py" run --suite "$SPECS/$s.json" --target "$PAD" --run-dir "$R" --bin-root "$W/bin" \
    --max-wait-min 30 ${EXTRA[@]+"${EXTRA[@]}"} ${RUNX[@]+"${RUNX[@]}"} ${SEL[@]+"${SEL[@]}"}
  rc=$?
  if [ $rc -eq 4 ]; then echo "night: GUI-DOWN during $s: stopping (see $R/GUI-DOWN)"; exit 4; fi
  if [ $rc -ne 0 ]; then
    summary+=("$s: run stopped rc=$rc (resumable)")
    if [ "${CONFORMANCE_STOP_ON_STOP:-0}" = 1 ]; then printf 'night: %s\n' "${summary[@]}"; exit $rc; fi
    continue
  fi
  "$PY" "$CF/conformance.py" report --suite "$SPECS/$s.json" --oracle "$O" --run "$R" --expectations "$CF/expectations/$s.txt" > /dev/null
  rrc=$?
  if [ $rrc -eq 3 ]; then
    "$PY" "$CF/conformance.py" triage --suite "$SPECS/$s.json" --target "$PAD" --run-dir "$R" --max-wait-min 30 \
      ${EXTRA[@]+"${EXTRA[@]}"}
    trc=$?
    if [ $trc -eq 4 ]; then echo "night: GUI-DOWN during triage of $s: stopping"; exit 4; fi
    "$PY" "$CF/conformance.py" report --suite "$SPECS/$s.json" --oracle "$O" --run "$R" --expectations "$CF/expectations/$s.txt" > /dev/null
    rrc=$?
  fi
  summary+=("$s: $( [ $rrc -eq 3 ] && echo NEW differences || echo no new differences ) -> $R/report/report.md")
done
printf 'night: %s\n' "${summary[@]}"
