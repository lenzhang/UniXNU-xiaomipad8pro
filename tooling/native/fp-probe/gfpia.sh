#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Does the fingerprint reader's own trusted app run outside Android? With the tablet in Maintenance Linux (fastboot boot installer.img)
# and on USB:
#   tooling/native/fp-probe/gfpia.sh              the start alone, about 20 s, no finger
#   tooling/native/fp-probe/gfpia.sh --finger     and one image; somebody touches the power key when >>>> says so (30 s)
#   tooling/native/fp-probe/gfpia.sh --enrol      and what stands between this and an enrolment; it stops there, no finger
#   ... --stage-only [--any-build]                only take gfpia and its models out of the partitions
# Pushes out/fp-probe (build.sh makes it), runs it with its output here as it comes, pulls the log to out/fp-probe/logs/. Writes to no
# partition, refuses every RPMB write, and puts back the supply, both pins, the memory helper and the cover keyboard's daemon.
#   PIANO_MAINT_ARGS   more arguments for maint-shell.py, such as --tablet ADDRESS
#
# What the answers mean (exit status, RESULT line):
#   0  "gfpia runs, the sensor is valid" (--finger: "and it took an image")   The vendor's app, secure SPI, files in RAM and the
#                                      interrupt line all work without Android.
#   1  the sensor is NOT valid, or no image came in 30 s. With "0 interrupts": the line or the touch; with a NOTE and an error number:
#                                      gfpia's own reason.
#   2  the first FAIL names the step. "listener ...: 12 somebody else has it": restart the tablet. "load gfpia: 12" signature, 11
#                                      rollback, 21 untrusted client: a stop. "gfpia DETECT/INIT: 10xx": gfpia's reason; with
#                                      "WRITES REFUSED" above 0 at the end, it wants to write the RPMB, and that is a stop too.
#   3  HUNG ...                        That call did not come back. Everything outside QTEE was put back; restart the tablet.
#   4                                  Something could not be put back: restart the tablet.
#   5  --enrol only: as planned, stopped where a token of the lock screen's gatekeeper is needed.
#   124, 125                           maint-shell.py: out of time; no tablet.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd); OUT=$REPO/out/fp-probe
FILES=(fp-gfpia piano_fp_l9.ko piano_fp_mem.ko kernel-release gf_message.h on_tablet.py gfpia_on_tablet.py)
finger=0
for a in "$@"; do
  case $a in --finger) finger=1 ;; --enrol|--stage-only|--any-build) ;; *) sed -n '4,/^set /{/^#/p;}' "$0"; exit 2 ;; esac
done
for f in "${FILES[@]}"; do [ -f "$OUT/$f" ] || { echo "Error: no $OUT/$f; run $HERE/build.sh" >&2; exit 2; }; done
# shellcheck disable=SC2206
SHELL_ARGS=(${PIANO_MAINT_ARGS:-})
maint() { python3 "$REPO/tooling/persist/maint-shell.py" ${SHELL_ARGS[@]+"${SHELL_ARGS[@]}"} --timeout 200 "$@"; }
R=/run/fp-gfpia LOG=$OUT/logs/gfpia-$(date +%m%d-%H%M%S).log
if ! maint net >/dev/null && [ $finger = 1 ]; then
  echo "Error: no USB network to the tablet. Over the serial port the output comes at the end, too late for a finger." >&2; exit 125
fi
mkdir -p "$OUT/logs"
COPYFILE_DISABLE=1 tar --no-xattrs -C "$OUT" -cf "$OUT/push.tar" "${FILES[@]}"
maint push "$OUT/push.tar" /run/fp-gfpia.tar
status=0
maint run "rm -rf $R && mkdir $R && tar -xf /run/fp-gfpia.tar -C $R && rm /run/fp-gfpia.tar && cd $R && { python3 -u gfpia_on_tablet.py $* 2>&1; echo \"exit \$?\"; } | tee log; exit \$(sed -n 's/^exit //p' log | tail -n 1)" || status=$?
maint pull "$R/log" "$LOG" || { echo "Error: no log from the tablet (status $status)" >&2; exit "$([ $status != 0 ] && echo $status || echo 125)"; }
echo "log: $LOG"
exit $status
