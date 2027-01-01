#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the tools of this folder into one folder for the tablet: thin arm64, macOS 14+, signed ad hoc.
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
for tool in smallwork smallwork_best pages newmem; do
  xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wno-unused-result -Werror "$H/$tool.c" -o "$O/$tool"
  codesign --force --sign - --identifier "com.unixnu.piano.$tool" --pagesize 4096 "$O/$tool" 2>/dev/null
  codesign --verify --strict "$O/$tool"
done
install -m 0755 "$H/run.sh" "$H/newmem.sh" "$O/"
echo "$O: run.sh, newmem.sh, smallwork, smallwork_best, pages, newmem"
