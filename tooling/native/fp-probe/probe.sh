#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Which fingerprint reader answers in the power key? With the tablet in Maintenance Linux (fastboot boot installer.img) and on USB:
#   tooling/native/fp-probe/probe.sh [--stage-only] [--any-build]
# Pushes out/fp-probe (build.sh makes it), runs it, pulls the log to out/fp-probe/logs/. Under a minute. Writes to no partition,
# sends no RPMB command, loads only fpapp, and puts the reader's supply and reset back.
#   PIANO_MAINT_ARGS   more arguments for maint-shell.py, such as --tablet ADDRESS
#
# What the answers mean (exit status, RESULT line):
#   0  chip id 0x05050201, status 1    The Goodix gf3656 answered. Supply, reset, secure SPI and loading a fingerprint app from outside
#                                      Android all work: gfpia is the next question.
#   1  another id, status 1            SPI ran. 0x00000000 or 0xffffffff: nobody drove the line, so the reader had no supply or stayed in
#                                      reset (look at "supply on" and gpio73). Any other value: another reader than stock's table says.
#   1  status 0                        fpapp ran but its SPI open or transfer failed: the secure side lacks the bus (a clock or pins
#                                      Linux would have to leave on), not the reader. The next step is that bus, not gfpia.
#   2  FAIL ... load fpapp: signature, rollback, blocked, untrusted client
#                                      This tablet's QTEE does not take fingerprint apps from us: a stop for this path.
#   2  FAIL ... load fpapp: already loaded     An earlier run did not end: restart the tablet and run it once more.
#   2  any other FAIL                  Not an answer about the reader; the line names the step.
#   3  HUNG ...                        That call did not come back. Reset and supply were put back; restart the tablet before the next run.
#   4                                  Reset or supply could not be put back: restart the tablet.
#   124, 125                           maint-shell.py: out of time; no tablet.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd); OUT=$REPO/out/fp-probe
FILES=(fp-probe piano_fp_l9.ko kernel-release fp_message.h on_tablet.py)
for a in "$@"; do
  case $a in --stage-only|--any-build) ;; *) sed -n '4,/^set /{/^#/p;}' "$0"; exit 2 ;; esac
done
for f in "${FILES[@]}"; do [ -f "$OUT/$f" ] || { echo "Error: no $OUT/$f; run $HERE/build.sh" >&2; exit 2; }; done
# shellcheck disable=SC2206
SHELL_ARGS=(${PIANO_MAINT_ARGS:-})
maint() { python3 "$REPO/tooling/persist/maint-shell.py" ${SHELL_ARGS[@]+"${SHELL_ARGS[@]}"} --timeout 55 "$@"; }
R=/run/fp-probe LOG=$OUT/logs/$(date +%m%d-%H%M%S).log
mkdir -p "$OUT/logs"
COPYFILE_DISABLE=1 tar --no-xattrs -C "$OUT" -cf "$OUT/push.tar" "${FILES[@]}"
maint push "$OUT/push.tar" /run/fp-probe.tar
status=0
maint run "rm -rf $R && mkdir $R && tar -xf /run/fp-probe.tar -C $R && rm /run/fp-probe.tar && cd $R && python3 on_tablet.py $* >log 2>&1; s=\$?; echo \"exit \$s\" >>log; exit \$s" || status=$?
maint pull "$R/log" "$LOG" || { echo "Error: no log from the tablet (status $status)" >&2; exit "$([ $status != 0 ] && echo $status || echo 125)"; }
cat "$LOG"
echo "log: $LOG"
exit $status
