#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Build libpiano_npu_skel.so, the DSP side of the neural-engine helper, from the C sources of this folder, and check the
# result (check-skel.py). Works on macOS and Linux with any LLVM that has the hexagon target and an ld.lld.
# usage: build-skel.sh OUT_FILE
#   HEXAGON_CLANG, HEXAGON_LLD: the tools to use; else Homebrew's LLVM, then what PATH and the usual Linux folders have.
# The same tools give the same bytes: no path, time or build id is in the file.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-skel.sh OUT_FILE}"
case $out in /*) ;; *) out="$PWD/$out" ;; esac
[ ! -d "$out" ] || { echo "build-skel: $out is a folder; name the file to write" >&2; exit 2; }

takes_hexagon() { [ -n "$1" ] && command -v "$1" >/dev/null 2>&1 && "$1" --target=hexagon -mv73 -x c -c /dev/null -o /dev/null 2>/dev/null; }
is_lld() { [ -n "$1" ] && command -v "$1" >/dev/null 2>&1 && "$1" --version 2>/dev/null | grep -q LLD; }
first() { # TEST CANDIDATE...
    local test=$1 c; shift
    for c in "$@"; do if "$test" "$c"; then command -v "$c"; return 0; fi; done
    return 1
}
versions=(24 23 22 21 20 19 18)
clang="$(first takes_hexagon "${HEXAGON_CLANG:-}" /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang hexagon-clang clang \
    "${versions[@]/#/clang-}" $(printf '/usr/lib/llvm-%s/bin/clang ' "${versions[@]}"))" ||
    { echo "build-skel: no clang with the hexagon target (brew install llvm lld or set HEXAGON_CLANG)" >&2; exit 77; }
lld="$(first is_lld "${HEXAGON_LLD:-}" /opt/homebrew/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld /usr/local/opt/lld/bin/ld.lld \
    "$(dirname "$clang")/ld.lld" ld.lld "${versions[@]/#/ld.lld-}")" ||
    { echo "build-skel: no ld.lld (macOS: brew install lld; or set HEXAGON_LLD)" >&2; exit 1; }

tmp="$(mktemp -d)"; trap 'rm -r "$tmp"' EXIT
# clang's hexagon driver looks for "ld.lld" on its own search path: give it exactly the one found above.
mkdir "$tmp/bin"; ln -s "$lld" "$tmp/bin/ld.lld"
# The v73 instruction set, 128-byte vectors: the v79 DSP runs it. No libc: what the code needs beyond itself is what
# the DSP's own shell exports (check-skel.py holds the list).
(cd "$here" && PATH="$tmp/bin:$PATH" "$clang" -B"$tmp/bin" --target=hexagon -mv73 -mhvx -mhvx-length=128b -ffreestanding -nostdinc \
    -isystem "$("$clang" --target=hexagon -print-resource-dir)/include" -O2 -fPIC -fno-ident -shared -nostdlib -fuse-ld=lld \
    -Wl,--hash-style=sysv -Wl,--build-id=none -T hexagon_skel.lds -o "$tmp/libpiano_npu_skel.so" npu_skel.c)
python3 -I "$here/check-skel.py" "$tmp/libpiano_npu_skel.so"
mkdir -p "$(dirname "$out")"
cp "$tmp/libpiano_npu_skel.so" "$out"
chmod 0644 "$out"
