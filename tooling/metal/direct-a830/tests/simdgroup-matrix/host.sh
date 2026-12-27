#!/bin/bash
# SPDX-License-Identifier: MIT
# Offline only. Run as bash host.sh. No reference capture, driver or GPU.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
recipe="$here/../../build-air.sh"
root=/Volumes/extssd2tb/scratch/opus-build-1225/thermal-105
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
export DIRECT_A830_TRANSLATOR_GIT=${DIRECT_A830_TRANSLATOR_GIT:-"$HOME/scratch/upstream-check/translator.git"}
test -d "$DIRECT_A830_TRANSLATOR_GIT"
command -v llvm-as >/dev/null
job=$(mktemp -d "$root/math-1227.XXXXXXXX")
trap 'rm -rf "$job"' EXIT
export TMPDIR="$job/" CARGO_TARGET_DIR="$job/target" CARGO_NET_OFFLINE=true
export CARGO_BUILD_JOBS=3 CARGO_PROFILE_TEST_DEBUG=0 CARGO_INCREMENTAL=0 RUST_TEST_THREADS=2
# Run the production staging prefix with its real $0 (path resolution and source ID).
# A local object store suppresses the fetch branch. Stop before building any archives.
stage=$(sed '/^mkdir -p "\$out\/air"/,$d' "$recipe")
grep -q '^mkdir -p "\$out/air"' "$recipe"
nice -n 19 bash -c "$stage" "$recipe" "$job" arm64 "$job/unused.a"
crate="$job/translator/crates/metal2vulkan"
tests="$crate/src/tests"
fixtures="$tests/simd_matrix_forms"
nice -n 19 xcrun -sdk macosx metal -c -o "$fixtures/forms.air" "$here/forms.metal"
nice -n 19 xcrun -sdk macosx metal -fno-fast-math -ffp-contract=off -c "$here/probes.metal" -o "$fixtures/probes.air"
nice -n 19 xcrun -sdk macosx metal -ffast-math -c "$here/probes.metal" -o "$fixtures/fast.air"
nice -n 19 xcrun -sdk macosx metal -mmacosx-version-min=15.0 -c "$here/transpose.metal" -o "$fixtures/legacy.air"
nice -n 19 xcrun -sdk macosx metal -mmacosx-version-min=26.0 -c "$here/transpose.metal" -o "$fixtures/modern.air"
nice -n 19 python3 -B "$here/test_layers.py"
nice -n 19 python3 -B "$here/dawn.py" > "$fixtures/dawn.tsv"
nice -n 19 xcrun -sdk macosx metal -c "$here/dawn.metal" -o "$fixtures/dawn.air"
nice -n 19 llvm-as "$here/windows.ll" -o "$fixtures/windows.air"
nice -n 19 xcrun clang++ -std=c++20 -Wall -Wextra -Werror -O1 -ffp-contract=off \
    -fsanitize=address,undefined -fno-sanitize-recover=all "$here/oracle.cpp" -o "$job/oracle"
nice -n 19 "$job/oracle" < "$fixtures/cases.ref" > "$fixtures/oracle.txt"
cp "$here/numeric.rs" "$tests/"
printf '\nmod numeric { include!("numeric.rs"); }\n' >> "$tests/engine_simd_matrix_forms.rs"
nice -n 19 cargo +nightly-2026-11-15 test --offline --manifest-path "$crate/Cargo.toml" \
    --lib -p metal2vulkan -p metal2vulkan-air -- --nocapture engine_simd_matrix \
    engine_simd_past_n engine_gep_index engine_metal_math engine_fast_math_order \
    engine_sample_coordinates engine_sampler_completion merged_loads_tests \
    2>&1 | tee "$job/tests.log"
# A missing name filter or assembler must not turn zero examples into a pass.
if grep -q 'SKIPPED:' "$job/tests.log"; then exit 1; fi
grep -q 'numeric::scalar_forms ... ok' "$job/tests.log"
grep -q 'numeric::runtime_transpose ... ok' "$job/tests.log"
grep -q 'numeric::dawn_f16_f32 ... ok' "$job/tests.log"
grep -q 'numeric::two_rectangular_products ... ok' "$job/tests.log"
grep -q 'numeric::signed_reductions ... ok' "$job/tests.log"
