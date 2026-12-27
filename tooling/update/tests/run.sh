#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests of the tablet's self-update (docs/tablet-update.md), each class and each power-loss case in its own process.
#   tooling/update/tests/run.sh
cd "$(dirname "$0")" || exit 1
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export PYTHONDONTWRITEBYTECODE=1
for t in test_updater.Install test_updater.Refusal test_updater.Partitions test_updater.PowerLoss.test_install_over_the_macs_version \
         test_updater.PowerLoss.test_install_over_an_update test_updater.PowerLoss.test_going_back $(ls test_*.py | sed 's/\.py$//' | grep -v test_updater); do
  { python3 -m unittest "$t" > "$T/$t" 2>&1; echo $? > "$T/$t.rc"; } &
done
wait
rc=0
for f in "$T"/*.rc; do
  t=${f%.rc}
  if [ "$(cat "$f")" = 0 ]; then echo "PASS ${t##*/}: $(grep '^Ran' "$t")"; else rc=1; echo "FAIL ${t##*/}"; tail -30 "$t"; fi
done
exit $rc
