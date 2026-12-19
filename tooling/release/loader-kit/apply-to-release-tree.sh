#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Put the loader step into a release tree in ONE sitting (host only): cherry-pick the loader commits of this branch, then name the
# step (register-loader-step.py). Between the two the compose gate would apply to every step from the placeholder BOOT_LOGO_STEP
# up, which is why this is one script; on any failure the tree is returned to where it was.
#
#   apply-to-release-tree.sh N [RELEASE_TREE]        (default ~/scratch/wt-s36p55; N = the package step, already registered there)
#
# The commits are those of this branch that touch compose, derive or check-fd-patch (git log, oldest first); the release tree
# fetches them from this repository. Needs a clean release tree.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd)
N=${1:?step number}; TREE=${2:-$HOME/scratch/wt-s36p55}
BASE=${LOADER_BASE:-5f3167593}
COMMITS=$(git -C "$REPO" log --reverse --format=%h "$BASE"..HEAD -- tooling/release/compose-step36p16.py tooling/release/derive-step36p16-installers.py tooling/switch/check-fd-patch.py | tr '\n' ' ')
[ -n "$COMMITS" ] || { echo "no loader commits between $BASE and HEAD" >&2; exit 2; }
[ -z "$(git -C "$TREE" status --porcelain)" ] || { echo "$TREE is not clean" >&2; exit 2; }
START=$(git -C "$TREE" rev-parse HEAD)
undo() { git -C "$TREE" cherry-pick --abort >/dev/null 2>&1; git -C "$TREE" reset -q --hard "$START"; echo "returned $TREE to ${START:0:9}" >&2; exit 1; }
git -C "$TREE" fetch -q "$REPO" HEAD || undo
echo "cherry-pick $COMMITS onto $(git -C "$TREE" log --oneline -1 | cut -c1-70)"
# shellcheck disable=SC2086
git -C "$TREE" cherry-pick $COMMITS > /tmp/loader-apply.$$.log 2>&1 || { tail -5 /tmp/loader-apply.$$.log >&2; undo; }
python3 -I "$HERE/register-loader-step.py" "$N" --repo "$TREE" --apply || undo
rm -f /tmp/loader-apply.$$.log
git -C "$TREE" log --oneline -$(( $(echo $COMMITS | wc -w) + 1 )) | cut -c1-110
