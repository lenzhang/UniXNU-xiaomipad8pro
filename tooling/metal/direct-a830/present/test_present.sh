#!/bin/bash
# SPDX-License-Identifier: MIT
# Host verification of the direct presenter, this directory. No tablet and no IOKit: Apple Silicon, Xcode's Metal toolchain.
#
#   tooling/metal/direct-a830/present/test_present.sh
#
# 1. DirectScanoutKernels.metal -> .air -> .metallib with the direct compiler's own flags (input.cpp), both kernels in both files.
# 2. The kernels through the direct translator to an A830 binary when DIRECT_A830_RUNNER is a built piano-direct-metal-compute
#    (compile only: MSL -> AIR -> PhysicalStorageBuffer64 SPIR-V -> ir3). Skipped with a line when it is not set.
# 3. DirectScanoutTests.cpp on every arch of DIRECT_PRESENT_ARCHES (arm64 and arm64e): the planner, the half codes against exact
#    arithmetic and the display driver's own header, and the metallib on this Mac's GPU against the CPU reference.
# 4. The same under the Address and Undefined Behavior sanitizers.
#    With them, DirectSurfaceTests.mm: real IOSurfaces through DirectSurface.inc and through the display's layout header.
# 5. Mutation checks: each kernel mutation and each planner mutation is built and must fail the tests on its own ground. A mutation
#    the tests take, or one that fails for another reason, fails this script.
#
# Environment: DIRECT_PRESENT_OUT (default out/present under the repository's root), DIRECT_A830_RUNNER,
# DIRECT_PRESENT_HALF_CODES_HEADER (the display driver's NativeHalfCodes.h: searched for in the tree when not set),
# DIRECT_PRESENT_ARCHES (default "arm64 arm64e").
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out=${DIRECT_PRESENT_OUT:-$root/out/present}
arches=${DIRECT_PRESENT_ARCHES:-arm64 arm64e}
mkdir -p "$out"
kernels=$here/DirectScanoutKernels.metal
tests=$here/DirectScanoutTests.cpp
planner=$here/DirectScanoutPlanner.cpp

fail() { echo "FAIL $*" >&2; exit 1; }   # stderr: compile_kernels runs inside a command substitution

# ---- 1. the kernels: .air and .metallib --------------------------------------------------------------------------------------
# The direct compiler's own flags (input.cpp): MSL 3.1, no fast math.
compile_kernels() {   # SOURCE DIRECTORY: prints the directory's DirectScanoutKernels.metallib path
  xcrun -sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -fno-fast-math -c "$1" -o "$2/DirectScanoutKernels.air"
  xcrun -sdk macosx metallib "$2/DirectScanoutKernels.air" -o "$2/DirectScanoutKernels.metallib"
  [ -s "$2/DirectScanoutKernels.air" ] && [ -s "$2/DirectScanoutKernels.metallib" ] || fail "no .air or .metallib from $1"
  echo "$2/DirectScanoutKernels.metallib"
}
library=$(compile_kernels "$kernels" "$out")
air=$out/DirectScanoutKernels.air
file "$air" | grep -q 'LLVM bitcode' || fail "$air is not LLVM bitcode"
file "$library" | grep -q 'MetalLib' || fail "$library is not a MetalLib"
for symbol in direct_scanout_opaque_bgra8 direct_scanout_rgba16f_to_bgrx8; do
  for built in "$air" "$library"; do
    xcrun -sdk macosx metal-nm "$built" | grep -qw "$symbol" || fail "$symbol is not in $built"
  done
done
echo "kernels: .air is LLVM bitcode, .metallib a MetalLib, both kernels in both ($air, $library)"

# ---- 2. the direct translator (compile only) ----------------------------------------------------------------------------------
if [ -n "${DIRECT_A830_RUNNER:-}" ]; then
  [ -x "$DIRECT_A830_RUNNER" ] || fail "DIRECT_A830_RUNNER is not an executable"
  mkdir -p "$out/tmp"
  for entry in direct_scanout_opaque_bgra8 direct_scanout_rgba16f_to_bgrx8; do
    for shape in "64 1 1" "16 4 1" "8 8 1"; do
      report=$(TMPDIR="$out/tmp" "$DIRECT_A830_RUNNER" --compile "$kernels" $entry $shape --emit-spirv "$out/$entry.spv" 2>&1) ||
        fail "the direct translator refused $entry on $shape: $report"
      echo "  $report"
      echo "$report" | grep -q 'addressing=physical64' || fail "$entry is not translated to physical 64-bit addressing"
      echo "$report" | grep -q ' wave=64$' || fail "$entry is not one wave of 64 lanes"
      echo "$report" | grep -q 'shared_bytes=0 ' || fail "$entry uses threadgroup memory"
      if command -v spirv-val >/dev/null; then
        spirv-val --target-env vulkan1.2 "$out/$entry.spv" || fail "$entry's SPIR-V does not validate"
      fi
    done
  done
  echo "direct translator: both kernels compile to an A830 binary on 64x1x1, 16x4x1 and 8x8x1 (physical64, one wave, no shared memory)"
else
  echo "SKIP direct translator: DIRECT_A830_RUNNER is not set (the kernels were not compiled through the A830 toolchain here)"
fi

# ---- the display driver's header, for the comparison of every code ------------------------------------------------------------
header=${DIRECT_PRESENT_HALF_CODES_HEADER:-}
if [ -z "$header" ]; then
  for candidate in "$root/tooling/metal/c179/GopFramebuffer/NativeHalfCodes.h" \
                   "$root/tooling/metal/turnip-a830/scanout/GopFramebuffer/NativeHalfCodes.h" \
                   "$root/tooling/metal/nam-ssbo-range/source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/scanout/GopFramebuffer/NativeHalfCodes.h"; do
    if [ -f "$candidate" ]; then header=$candidate; break; fi
  done
fi
define=()
if [ -n "$header" ] && ! cmp -s "$header" "$here/DirectHalfCodes.h"; then
  define=(-DDIRECT_PRESENT_HALF_CODES_HEADER="\"$header\"")
  echo "half codes: compared with $header"
elif [ -n "$header" ]; then
  echo "note: the half-code header found is this directory's own copy: every code is derived, not compared a second time"
else
  echo "note: no NativeHalfCodes.h found: every code is derived, none compared with the display driver's header"
fi

# ---- 3. the tests on every arch -----------------------------------------------------------------------------------------------
warnings=(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)
build() {   # BINARY PLANNER-SOURCE ARCH [MORE FLAGS...]: the tests and that planner as Objective-C++
  local binary=$1 planner_source=$2 arch=$3
  shift 3
  xcrun --sdk macosx clang++ -arch "$arch" -x objective-c++ -std=c++20 "${warnings[@]}" -I "$here" "$@" \
    "$tests" "$planner_source" -framework Metal -framework Foundation -o "$binary"
}
for arch in $arches; do
  binary="$out/direct-scanout-tests-$arch"
  build "$binary" "$planner" "$arch" -O2 -fobjc-arc ${define[@]+"${define[@]}"}
  "$binary" "$library"
done

# ---- 4. the sanitizers --------------------------------------------------------------------------------------------------------
for arch in $arches; do
  sanitized="$out/direct-scanout-tests-$arch-sanitized"
  build "$sanitized" "$planner" "$arch" -O1 -g -fobjc-arc -fsanitize=address,undefined \
    -fno-sanitize-recover=undefined -fno-omit-frame-pointer ${define[@]+"${define[@]}"}
  "$sanitized" "$library"
  echo "$arch sanitizers: no AddressSanitizer or UndefinedBehaviorSanitizer report"
done

# ---- 4b. the driver's IOSurface import against the display's request for the same surface, sanitized ---------------------------
xcrun --sdk macosx clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -Wno-four-char-constants -fobjc-arc -fsanitize=address,undefined \
  -fno-sanitize-recover=undefined -I "$here/.." -I "$root/package/NativeGopDisplay" "$here/DirectSurfaceTests.mm" \
  "$here/../tex/DirectTextureDescriptors.cpp" -framework Foundation -framework IOSurface -framework Metal -o "$out/direct-surface-tests"
"$out/direct-surface-tests"

# ---- 5. mutation checks -------------------------------------------------------------------------------------------------------
# A mutation is one exact replacement of text in a copy of a source; the copy is built and run, and the tests must fail with the
# tag named. A mutation the tests take, or one that fails for another reason, fails this script.
#   mutate SOURCE NAME "old text" "new text" OCCURRENCES TAG --planner-only
#   mutate KERNELS NAME "old text" "new text" OCCURRENCES TAG          (the kernels: compiled, run quick against the arm64 tests)
mutation_arch=${arches%% *}
mutant_tests=$out/direct-scanout-tests-mutants
build "$mutant_tests" "$planner" "$mutation_arch" -O2 -fobjc-arc
mutate() {
  local source=$1 name=$2 old=$3 new=$4 count=$5 tag=$6
  shift 6
  local dir="$out/mutant-$name" copy
  mkdir -p "$dir"
  copy="$dir/$(basename "$source")"
  python3 - "$source" "$copy" "$old" "$new" "$count" <<'PY' || fail "the mutation's anchor is not there"
import sys
source, target, old, new, count = sys.argv[1:6]
text = open(source).read()
found = text.count(old)
if found != int(count):
    raise SystemExit(f"FAIL the anchor occurs {found} times, not {count}")
open(target, "w").write(text.replace(old, new))
PY
  if [ "${1:-}" = --planner-only ]; then
    build "$dir/tests" "$copy" "$mutation_arch" -O1 -fobjc-arc
    set +e
    "$dir/tests" --planner-only > "$dir/run.log" 2>&1
    status=$?
    set -e
    [ "$status" -eq 1 ] || fail "mutant $name: the planner tests ended with $status, not 1"
  else
    compile_kernels "$copy" "$dir" > /dev/null
    set +e
    "$mutant_tests" --quick "$dir/DirectScanoutKernels.metallib" > "$dir/run.log" 2>&1
    status=$?
    set -e
    [ "$status" -eq 1 ] || fail "mutant $name: the kernel tests ended with $status, not 1"
  fi
  grep -q "\[$tag\]" "$dir/run.log" || { echo "mutant $name failed on:"; grep '^FAIL' "$dir/run.log" | head -5; fail "mutant $name is not caught as [$tag]"; }
  echo "mutant $name: the tests fail on [$tag]"
}

# ---- 5a. the kernels: each rule a kernel keeps is one the tests see broken ----------------------------------------------------
guard='if (gid.x >= p.width || gid.y >= p.height) return;'
mutate "$kernels" alpha-not-forced-bgra8 'pixel | 0xff000000u' 'pixel' 1 alpha
mutate "$kernels" alpha-not-forced-rgba16f 'bgrx | 0xff000000u' 'bgrx' 1 alpha
mutate "$kernels" no-column-guard "$guard" 'if (gid.y >= p.height) return;' 2 padding
mutate "$kernels" no-row-guard "$guard" 'if (gid.x >= p.width) return;' 2 padding
mutate "$kernels" scanout-shifted-one-pixel 'size_t(p.dst_stride_bytes >> 2) + at] = pixel' 'size_t(p.dst_stride_bytes >> 2) + at + 1u] = pixel' 1 pixels
mutate "$kernels" red-and-blue-exchanged \
  '(codes[rg & 0xffffu] << 16u) | (codes[rg >> 16u] << 8u) | codes[ba & 0xffffu]' \
  '(codes[ba & 0xffffu] << 16u) | (codes[rg >> 16u] << 8u) | codes[rg & 0xffffu]' 1 pixels
mutate "$kernels" half-source-read-at-half-pitch 'size_t(p.src_stride_bytes >> 2) + pixel' 'size_t(p.src_stride_bytes >> 3) + pixel' 2 pixels

# ---- 5b. the planner: each refusal and each flip gate is one the tests see dropped ---------------------------------------------
mutate "$planner" wide-gamut-taken-as-half 'case kFourccWideGamut64: return refuse(Refusal::kWideGamut64);' \
  'case kFourccWideGamut64: bytes_per_pixel = 8; half = true; break;' 1 wide-gamut --planner-only
mutate "$planner" rows-not-proved 'if (!rows_fit(s.alloc_size, s.offset, s.bytes_per_row, row_bytes, s.height)) return refuse(Refusal::kRowsDoNotFit);' '' 1 rows --planner-only
mutate "$planner" pitch-under-a-row-taken 'if (s.bytes_per_row < row_bytes) return refuse(Refusal::kPitchTooSmall);' '' 1 pitch-small --planner-only
mutate "$planner" pitch-not-a-multiple-of-four-taken 'if (s.bytes_per_row & 3) return refuse(Refusal::kPitchMisaligned);' '' 1 pitch-4 --planner-only
mutate "$planner" planes-not-checked \
  'if (s.pixel_format == kFourccBgra8 ? s.plane_count > 1 : s.plane_count != 1) return refuse(Refusal::kPlaneCount);' '' 1 planes --planner-only
mutate "$planner" layout-not-checked 'if (s.layout != Layout::kLinear)' 'if (false)' 1 layout --planner-only
mutate "$planner" flip-with-a-blending-fetch 'if (!gate.fetch_is_opaque) return FlipBlocker::kAlpha;' '' 1 flip-alpha --planner-only
mutate "$planner" lossless-flipped-without-the-switch 'if (lossless && !gate.lossless_plane0_enabled) return FlipBlocker::kLosslessOff;' '(void)lossless;' 1 flip-lossless --planner-only
mutate "$planner" flip-without-a-lease 'if (!gate.lease_acquired) return FlipBlocker::kLease;' '' 1 flip-lease --planner-only
mutate "$planner" flip-without-the-generation 'if (!gate.generation_verified) return FlipBlocker::kGeneration;' '' 1 flip-generation --planner-only
mutate "$planner" flip-pitch-unchecked 'if (s.bytes_per_row > kFlipMaxPitch || s.bytes_per_row % kFlipRowAlign) return FlipBlocker::kStride;' '' 1 flip-pitch --planner-only
mutate "$planner" flip-offset-unchecked 'if (s.offset % kFlipRowAlign) return FlipBlocker::kAlign;' '' 1 flip-align --planner-only
mutate "$planner" offset-unchecked 'if (s.offset & 3) return refuse(Refusal::kOffsetMisaligned);' '' 1 offset --planner-only
mutate "$planner" unknown-tag-taken-as-bgra 'default: return refuse(Refusal::kUnknownFormat);' 'default: bytes_per_pixel = 4; break;' 1 format --planner-only
mutate "$planner" threadgroup-not-one-wave 'lanes != 64' 'lanes < 64' 1 shape --planner-only
mutate "$planner" grid-limits-unchecked 'if (groups_x > kMaxGroupsPerAxis || groups_y > kMaxGroupsPerAxis) return refuse(Refusal::kDispatchLimit);' '' 1 limit --planner-only
mutate "$planner" scanout-size-not-checked 'if (s.width != o.width || s.height != o.height) return refuse(Refusal::kSizeMismatch);' '' 1 size --planner-only
mutate "$planner" zero-extent-taken 'if (!s.width || !s.height) return refuse(Refusal::kZeroExtent);' '' 1 extent --planner-only

echo "test_present: PASS"
