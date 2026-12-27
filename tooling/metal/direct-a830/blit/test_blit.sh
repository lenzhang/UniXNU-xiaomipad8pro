#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds and runs the standalone Gen8 blit PM4 tests: arm64 and arm64e, plain
# and under -fsanitize=address,undefined. Needs clang and the repository tree.
# The AdrenoPM4 kit is compiled as C and linked in.
#
#   tooling/metal/direct-a830/blit/test_blit.sh
#   DIRECT_A830_MESA_GIT=/path/to/mesa.git tooling/metal/direct-a830/blit/test_blit.sh
#
# With a Mesa git cache holding the pinned revision, the opcode, event and
# field table the binary prints is compared with adreno_pm4.xml. Without one
# that step reports SKIP. BLIT_OUT picks the build directory.
set -euo pipefail
unset "${!GIT_@}"

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out=${BLIT_OUT:-/tmp/piano-direct-blit}
kit="$root/package/PianoA830/kits/AdrenoPM4"
regs="$root/package/PianoA830/adreno830"
revision=cecc0e96d7193c72356a31abb0cc589e4fc0415e
xml_path=src/freedreno/registers/adreno/adreno_pm4.xml
mkdir -p "$out"

sdk=$(xcrun --sdk macosx --show-sdk-path)
warn=(-Wall -Wextra -Werror -Wshadow -std=c++20)
common=(-I "$here" -I "$kit" -I "$regs" -isysroot "$sdk")
failed=0

build_and_run() {
  local name=$1 arch=$2
  shift 2
  local bin="$out/blit-tests-$name" log="$out/$name.log" kit_object="$out/AdrenoPM4-$name.o"
  # The kit is C and is built for the same subtype with the same flags.
  if ! xcrun clang -target "$arch-apple-macos14.0" -std=c11 -Wall -Wextra -Werror "$@" \
      -c "$kit/AdrenoPM4.c" -o "$kit_object" > "$out/$name.build.log" 2>&1; then
    echo "FAIL $name (kit build)"; cat "$out/$name.build.log"; failed=1; return
  fi
  if ! xcrun clang++ -target "$arch-apple-macos14.0" "${warn[@]}" "${common[@]}" "$@" \
      "$here/DirectBlitPm4.cpp" "$here/DirectBlitTests.cpp" "$kit_object" -o "$bin" \
      >> "$out/$name.build.log" 2>&1; then
    echo "FAIL $name (build)"; cat "$out/$name.build.log"; failed=1; return
  fi
  if "$bin" > "$log" 2>&1; then
    echo "PASS $name: $(grep '^RESULT' "$log")"
    grep '^fuzz' "$log" | sed "s/^/     $name /"
  else
    echo "FAIL $name"; cat "$log"; failed=1
  fi
}

for arch in arm64 arm64e; do
  build_and_run "$arch" "$arch" -O2
  build_and_run "$arch-asan" "$arch" -O1 -g -fsanitize=address,undefined \
      -fno-sanitize-recover=all -fno-omit-frame-pointer
done

# Opcode table against the pinned Mesa XML.
mesa_git=${DIRECT_A830_MESA_GIT:-}
if [ -n "$mesa_git" ] && git --git-dir="$mesa_git" cat-file -e "$revision^{commit}" 2>/dev/null; then
  git --git-dir="$mesa_git" show "$revision:$xml_path" > "$out/adreno_pm4.xml"
  if "$out/blit-tests-arm64" --opcodes | python3 "$here/check_opcodes.py" "$out/adreno_pm4.xml" \
      > "$out/xml-table.log" 2>&1; then
    echo "PASS xml: $(cat "$out/xml-table.log")"
  else
    echo "FAIL xml"; cat "$out/xml-table.log"; failed=1
  fi
else
  echo "SKIP xml: no Mesa git cache with $revision (set DIRECT_A830_MESA_GIT)"
fi

[ "$failed" = 0 ] || exit 1
