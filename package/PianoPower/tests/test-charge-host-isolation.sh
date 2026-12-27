#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The charge suite must keep compiler outputs separate across invocations.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/charge-host-isolation.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/repo/package" "$work/repo/scripts/ci" "$work/repo/tooling/pipeline" "$work/repo/tooling/firmware" "$work/repo/firmware"
# The suite's first step, full-stats/host.py, compiles the production worker and the policy from the tree it runs in.
cp -R "$here/.." "$work/repo/package/PianoPower"
cp -R "$here/../../PianoPolicy" "$work/repo/package/PianoPolicy"
cp -R "$here/../../include" "$work/repo/package/include"
suite="$work/repo/package/PianoPower/tests/run-charge-host.sh"
cp "$here/run-charge-host.sh" "$suite"
cp "$here/../../../tooling/pipeline/compute.sh" "$work/repo/tooling/pipeline/"
cp "$here/../../../scripts/ci/host-test-jobs.sh" "$work/repo/scripts/ci/host-test-jobs.sh"
# The suite generates the firmware known-set tables before it compiles (PianoMca.c includes PianoFwSets.h): the generator
# and the two sets it reads, the committed one and the fixtures beside this test.
cp "$here/../../../tooling/firmware/make-fwset-header.py" "$work/repo/tooling/firmware/"
cp -R "$here/../../../firmware/known-sets" "$work/repo/firmware/known-sets"

cat > "$work/cc" <<'EOF'
#!/bin/bash
set -eu
while [ "$1" != -o ]; do shift; done
printf '%s\n' "${2%/*}" >> "$OUTPUT_LOG"
printf '#!/bin/bash\nexit 0\n' > "$2"
chmod +x "$2"
EOF
chmod +x "$work/cc"

for run in first second; do
    TMPDIR="$work" OUTPUT_LOG="$work/$run" CC="$work/cc" CXX="$work/cc" bash "$suite"
done
first=$(sort -u "$work/first")
second=$(sort -u "$work/second")
if [ "$first" = "$second" ]; then
    echo "FAIL: both charge suites built into the same directory"
    exit 1
fi
echo "PASS: charge host build directories are isolated"
