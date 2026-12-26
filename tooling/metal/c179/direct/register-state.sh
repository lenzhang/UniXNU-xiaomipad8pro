#!/bin/bash
# SPDX-License-Identifier: MIT
# The command streams of the compositor scenes (CompositorCostHost.mm: desktop, weather, capture) from two bundles: every
# command finds the registers it found before (tools/register_state_diff.py). For a step that must not change what the GPU
# does: how the engine encodes state, not which.
#
# usage: register-state.sh BEFORE.bundle AFTER.bundle TREE      TREE as for compositor-cost.sh
#        REGISTER_STATE_KEEP=DIR keeps the recorded streams there (SCENE.before, SCENE.after)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
[ "$#" = 3 ] || { sed -n '3,10p' "$0" >&2; exit 2; }
before=$(cd "$1" && pwd) && after=$(cd "$2" && pwd) && tree=$(cd "$3" && pwd) || exit 2
out=$(mktemp -d "${TMPDIR:-/tmp}/register-state.XXXXXX") || exit 1
trap 'rm -rf "$out"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
. "$here/compositor-host.sh"
prepare before "$before" & a=$!
prepare after "$after" & b=$!
wait "$a" && wait "$b" || exit 1

compare() { # SCENE
    local scene=$1 side bundle
    for side in before after; do
        bundle=$before; [ "$side" = before ] || bundle=$after
        run "$side" "$bundle" "$scene" 4 3 COMPOSITOR_COST_NO_IDLE=1 PIANO_PHASE3_HOST_IB_TREE_OUT="$out/$scene.$side" || return 1
    done
    [ -z "${REGISTER_STATE_KEEP:-}" ] || cp "$out/$scene.before" "$out/$scene.after" "$REGISTER_STATE_KEEP/" || return 1
    python3 -B "$here/tools/register_state_diff.py" "$out/$scene.before" "$out/$scene.after" | sed "s/^/$scene: /"
}
pids=()
for scene in desktop weather capture; do compare "$scene" & pids+=($!); done
rc=0
for pid in "${pids[@]}"; do wait "$pid" || rc=1; done
exit "$rc"
