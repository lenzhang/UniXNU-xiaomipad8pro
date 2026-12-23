#!/bin/bash
# SPDX-License-Identifier: MIT
# Host smoke test: perfrows builds and its three rows run without command-buffer errors on this Mac's GPU. The
# counter signatures themselves need the tablet (analyze-gpu-profile.py --rows on the capture).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/perfrows-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
bash "$here/build.sh" "$tmp/perfrows" >/dev/null
"$tmp/perfrows" --frames 3 > "$tmp/out"
for fs in perfrows_fill_fs perfrows_tex_fs perfrows_alu_fs; do
    grep -q "errors=0 fs=$fs\$" "$tmp/out" || { echo "FAIL: row $fs"; cat "$tmp/out"; exit 1; }
done
echo "PASS perfrows: fill, tex and alu rows run"
