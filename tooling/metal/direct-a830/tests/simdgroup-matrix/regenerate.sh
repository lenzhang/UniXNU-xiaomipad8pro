#!/bin/bash
# SPDX-License-Identifier: MIT
# Writes the two fixtures of the translator's simdgroup-matrix forms test into OUT_DIR:
#   forms.ll   the AIR `xcrun metal` writes for forms.metal (llvm-dis text, source path neutral)
#   cases.ref  every case's inputs and the bytes this Mac's GPU leaves (mac-reference.mm)
#   regenerate.sh OUT_DIR
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: regenerate.sh OUT_DIR}
mkdir -p "$out"
work=$(mktemp -d "${TMPDIR:-/tmp}/simd-matrix-forms.XXXXXX")
trap 'rm -rf "$work"' EXIT
llvm_dis=${LLVM_DIS:-}
for candidate in "$llvm_dis" /opt/homebrew/opt/llvm/bin/llvm-dis /usr/local/opt/llvm/bin/llvm-dis "$(command -v llvm-dis || true)"; do
  if [ -n "$candidate" ] && [ -x "$candidate" ]; then llvm_dis=$candidate; break; fi
done
[ -x "$llvm_dis" ] || { echo 'regenerate.sh: llvm-dis not found (set LLVM_DIS)' >&2; exit 2; }
cp "$here/forms.metal" "$work/forms.metal"
(cd "$work" && xcrun -sdk macosx metal -c -o forms.air forms.metal)
(cd "$work" && "$llvm_dis" forms.air -o forms.ll)
# The front end records the absolute source path; keep the file name only.
sed -E 's|^(![0-9]+ = !\{!")[^"]*/forms\.metal("\})$|\1forms.metal\2|' "$work/forms.ll" > "$out/forms.ll"
if grep -n -E '/(Users|var|private|tmp)/' "$out/forms.ll"; then echo 'regenerate.sh: a host path is left in forms.ll' >&2; exit 1; fi
xcrun clang++ -std=c++20 -fobjc-arc -O2 -Wall -Werror "$here/mac-reference.mm" \
  -framework Foundation -framework Metal -o "$work/mac-reference"
"$work/mac-reference" "$here/forms.metal" "$out/cases.ref"
