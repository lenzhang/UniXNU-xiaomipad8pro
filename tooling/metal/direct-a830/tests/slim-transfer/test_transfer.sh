#!/bin/bash
# SPDX-License-Identifier: MIT
# Runs this directory's cases in the bundle host harness (c179/direct/test-bundle-host.sh) as if they lay among its own.
#
# usage: test_transfer.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [CASE ...]     default: every case here, in its default modes
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../../.." && pwd)
[ "$#" -ge 3 ] || { sed -n '5p' "$0" >&2; exit 2; }
bundle=$(cd "$1" && pwd)
build=$(cd "$2" && pwd)
mkdir -p "$3"
out=$(cd "$3" && pwd)
shift 3
if [ "$#" -eq 0 ]; then
    for file in "$here"/*.inc; do
        name=dm-$(basename "$file" .inc)
        set -- "$@" "$name"
        for mode in $(sed -n 's|^// DM_DEFAULT_MODES: *||p' "$file"); do set -- "$@" "$name$mode"; done
    done
fi
# The harness reads its cases beside itself: a view of the tree with these among them.
view=$(mktemp -d "$out/view.XXXXXX")
trap 'rm -rf "$view"' EXIT
direct=$view/tooling/metal/c179/direct
mkdir -p "$direct/cases"
ln -s "$root/package" "$view/package"
for entry in k27 pipeline; do ln -s "$root/tooling/$entry" "$view/tooling/$entry"; done
for entry in direct-a830 turnip-a830; do ln -s "$root/tooling/metal/$entry" "$view/tooling/metal/$entry"; done
for entry in "$root"/tooling/metal/c179/direct/*; do
    [ "${entry##*/}" = cases ] || ln -s "$entry" "$direct/"
done
ln -s "$root"/tooling/metal/c179/direct/cases/* "$here"/*.inc "$direct/cases/"
bash "$direct/test-bundle-host.sh" "$bundle" "$build" "$out" "$@"
