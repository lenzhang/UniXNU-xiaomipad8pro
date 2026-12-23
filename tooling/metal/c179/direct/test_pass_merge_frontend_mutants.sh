#!/bin/bash
# SPDX-License-Identifier: MIT
# Source mutants of render pass continuation in the frontend (pass_merge_frontend_mutants.py). Each
# one must fail its bundle host case. A mutant that still passes is a rule no case pins. The mutants
# go into a scratch copy of the repository that RUN builds, never into the tree; the copy is restored
# from the tree and every named case runs green before this ends.
# Usage: test_pass_merge_frontend_mutants.sh COPY RUN...
#   COPY  root of a scratch copy of this repository: RUN builds the bundle from it
#   RUN   command that builds the bundle from COPY and runs the bundle host cases appended as its
#         last arguments; it exits 0 only if all of them pass and prints "FAIL ..." for a failing one
set -uo pipefail

usage="usage: test_pass_merge_frontend_mutants.sh COPY RUN..."
here=$(cd "$(dirname "$0")" && pwd)
copy=$(cd "${1:?$usage}" && pwd) || exit 1
shift
[ "$#" -gt 0 ] || { echo "$usage" >&2; exit 2; }
target="$copy/tooling/metal/c179/direct"
[ -d "$target" ] || { echo "$copy is not a copy of this repository" >&2; exit 2; }
list() { python3 "$here/pass_merge_frontend_mutants.py" "$@"; }
files=()
while IFS= read -r f; do files+=("$f"); done < <(list list | cut -f2 | sort -u)
cases=()
while IFS= read -r c; do cases+=("$c"); done < <(list list | cut -f4 | sort -u)
out=$(mktemp -d "${TMPDIR:-/tmp}/pass-merge-frontend-mutants.XXXXXX") || exit 1

restore() { local f; for f in "${files[@]}"; do cp "$here/$f" "$target/$f"; done; }
trap 'restore; rm -rf "$out"' EXIT

count=$(list count) || exit 1
survived=0; failed=0
for ((i = 0; i < count; ++i)); do
  restore
  IFS=$'\t' read -r _ file name case_name < <(list list | sed -n "$((i + 1))p")
  if ! list apply "$here/$file" "$name" > "$target/$file"; then
    echo "ERROR mutant $i ($name): its text is not in $file once"; failed=1; continue
  fi
  if "$@" "$case_name" > "$out/$i.log" 2>&1; then
    echo "SURVIVED mutant $i: $name"; survived=1; continue
  fi
  # Only a case verdict kills a mutant: a build that fails says nothing about the rule.
  verdict=$(grep -m 1 '^FAIL ' "$out/$i.log" | cut -c 1-150)
  if [ -z "$verdict" ]; then
    echo "ERROR mutant $i ($name): no case verdict (build failure?)"; tail -5 "$out/$i.log"; failed=1
  else
    echo "mutant $i: $name fails on [$verdict]"
  fi
done

restore
if "$@" "${cases[@]}" > "$out/restore.log" 2>&1; then
  echo "restored: the tree's own sources pass ${cases[*]}"
else
  echo "FAIL the restored copy does not pass ${cases[*]}"; tail -5 "$out/restore.log"; failed=1
fi

if [ "$survived" = 0 ] && [ "$failed" = 0 ]; then
  echo "PASS mutants: $count of $count frontend mutants fail their bundle case"
else
  echo "FAIL mutants: a frontend mutant passed its case or did not build"
fi
[ "$failed" = 0 ] && [ "$survived" = 0 ]
