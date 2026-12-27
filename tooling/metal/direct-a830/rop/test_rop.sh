#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds and runs the standalone Gen8 raster-operand PM4 tests: arm64 and
# arm64e, plain and under -fsanitize=address,undefined. Needs clang and the
# repository tree. The AdrenoPM4 kit is compiled as C and linked in.
#
#   tooling/metal/direct-a830/rop/test_rop.sh
#   DIRECT_A830_MESA_GIT=/path/to/mesa.git tooling/metal/direct-a830/rop/test_rop.sh
#
# With a Mesa git cache holding the pinned revision, the register, field and
# enum table the binary prints is compared with the register XML. Without one
# that step reports SKIP.
#
# Last, the tests are rebuilt against every source mutant of the module in
# rop_mutants.py; a mutant that still passes is a rule the tests do not pin
# and fails the script. ROP_SKIP_MUTANTS=1 skips that step. ROP_OUT picks the
# build directory.
set -euo pipefail
unset "${!GIT_@}"

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out=${ROP_OUT:-/tmp/piano-direct-rop}
kit="$root/package/PianoA830/kits/AdrenoPM4"
module="$here/DirectRopStatePm4.cpp"
revision=cecc0e96d7193c72356a31abb0cc589e4fc0415e
xmls="src/freedreno/registers/adreno/a6xx.xml src/freedreno/registers/adreno/a6xx_enums.xml src/freedreno/registers/adreno/adreno_common.xml"
mkdir -p "$out"

sdk=$(xcrun --sdk macosx --show-sdk-path)
warn=(-Wall -Wextra -Werror -Wshadow -std=c++20 -ffp-contract=off)
common=(-I "$here" -I "$kit" -isysroot "$sdk")
failed=0

# build_and_run NAME ARCH TAG MODULE FLAGS...
build_and_run() {
  local name=$1 arch=$2 tag=$3 source=$4
  shift 4
  local bin="$out/rop-tests-$name" log="$out/$name.log" kit_object="$out/AdrenoPM4-$arch-$tag.o"
  if [ ! -f "$kit_object" ]; then
    # The kit is C and is built for the same subtype with the same flags.
    if ! xcrun clang -target "$arch-apple-macos14.0" -std=c11 -Wall -Wextra -Werror "$@" \
        -c "$kit/AdrenoPM4.c" -o "$kit_object" > "$out/$name.build.log" 2>&1; then
      echo "FAIL $name (kit build)"; cat "$out/$name.build.log"; failed=1; return
    fi
  fi
  if ! xcrun clang++ -target "$arch-apple-macos14.0" "${warn[@]}" "${common[@]}" "$@" \
      "$source" "$here/DirectRopTests.cpp" "$kit_object" -o "$bin" \
      >> "$out/$name.build.log" 2>&1; then
    echo "FAIL $name (build)"; cat "$out/$name.build.log"; failed=1; return
  fi
  if "$bin" > "$log" 2>&1; then
    echo "PASS $name: $(grep '^RESULT tests' "$log")"
    grep '^RESULT bit flips' "$log" | sed "s/^/     $name /"
  else
    echo "FAIL $name"; cat "$log"; failed=1
  fi
}

for arch in arm64 arm64e; do
  build_and_run "$arch" "$arch" plain "$module" -O2
  build_and_run "$arch-asan" "$arch" asan "$module" -O1 -g -fsanitize=address,undefined \
      -fno-sanitize-recover=all -fno-omit-frame-pointer
done

# Register, field and enum table against the pinned Mesa XML.
mesa_git=${DIRECT_A830_MESA_GIT:-}
if [ -n "$mesa_git" ] && git --git-dir="$mesa_git" cat-file -e "$revision^{commit}" 2>/dev/null; then
  mkdir -p "$out/xml"
  for xml in $xmls; do
    git --git-dir="$mesa_git" show "${revision}:$xml" > "$out/xml/$(basename "$xml")"
  done
  if "$out/rop-tests-arm64" --registers | python3 "$here/check_rop_xml.py" "$out/xml" \
      > "$out/xml.log" 2>&1; then
    echo "PASS xml: $(cat "$out/xml.log")"
  else
    echo "FAIL xml"; cat "$out/xml.log"; failed=1
  fi
else
  echo "SKIP xml: no Mesa git cache with $revision (set DIRECT_A830_MESA_GIT)"
fi

# Source mutants: every one must make the tests fail.
if [ "${ROP_SKIP_MUTANTS:-0}" != 1 ]; then
  count=$(python3 "$here/rop_mutants.py" count)
  mkdir -p "$out/mutants"
  survived=0
  for ((i = 0; i < count; ++i)); do
    mutant="$out/mutants/DirectRopStatePm4-$i.cpp"
    python3 "$here/rop_mutants.py" apply "$module" "$i" > "$mutant"
    if xcrun clang++ -target arm64-apple-macos14.0 "${warn[@]}" "${common[@]}" -O2 \
        "$mutant" "$here/DirectRopTests.cpp" "$out/AdrenoPM4-arm64-plain.o" \
        -o "$out/mutants/rop-tests-$i" > "$out/mutants/$i.build.log" 2>&1 &&
        "$out/mutants/rop-tests-$i" > "$out/mutants/$i.log" 2>&1; then
      echo "SURVIVED mutant $i"; survived=1
    fi
  done
  if [ "$survived" = 0 ]; then
    echo "PASS mutants: $count of $count source mutants fail the tests"
  else
    echo "FAIL mutants: a source mutant passed the tests"; failed=1
  fi
fi

[ "$failed" = 0 ] || exit 1
