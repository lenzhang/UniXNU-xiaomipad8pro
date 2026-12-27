#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
set -euo pipefail
cd "$(dirname "$0")"
build=$(mktemp -d "$PWD/.host.XXXXXX")
trap 'rm -rf "$build"' EXIT
export TMPDIR="$build"
# Exercise the actual shared entry point, before or after composition.
sed -n '/^IOReturn NativeUfsSharedBlock::doAsyncReadWrite (/,/^}/p' \
  ../../NativeUfs/NativeUfs.cpp > "$build/SharedCall.inc"
flags=(-std=c++17 -UNDEBUG -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable
       -Wno-unused-parameter -DNATIVE_UFS_SM8750=1 -DNATIVE_UFS_UNVERIFIED_ROOT=1 -I"$build")
if grep -q 'ufsWriteShared (' "$build/SharedCall.inc"; then
  flags+=(-DCOMPOSED_CALL)
fi
for mode in plain sanitized; do
  opt=(-O2)
  if [[ "$mode" = sanitized ]]; then
    opt=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
  fi
  nice -n 19 clang++ "${flags[@]}" "${opt[@]}" SharedWrite.cpp -o "$build/$mode"
  nice -n 19 "$build/$mode"
done
