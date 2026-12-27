#!/bin/bash
# SPDX-License-Identifier: MIT
# Offline only. Run as bash host.sh. No driver or GPU.
# products.metal through the production translator and the SPIR-V interpreter, with the matrix and
# simdgroup suites and the golden output table.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
recipe="$here/../../build-air.sh"
root=/Volumes/extssd2tb/scratch/opus-build-1225/thermal-105
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
export DIRECT_A830_TRANSLATOR_GIT=${DIRECT_A830_TRANSLATOR_GIT:-"$HOME/scratch/direct-a830-caches/translator.git"}
test -d "$DIRECT_A830_TRANSLATOR_GIT"
command -v llvm-as >/dev/null
job=$(mktemp -d "$root/slim-matrix.XXXXXXXX")
trap 'rm -rf "$job"' EXIT
export TMPDIR="$job/" CARGO_TARGET_DIR="$job/target" CARGO_NET_OFFLINE=true
export CARGO_BUILD_JOBS=4 CARGO_PROFILE_TEST_DEBUG=0 CARGO_INCREMENTAL=0 RUST_TEST_THREADS=4
# The production staging prefix with its real $0, stopped before it builds an archive.
stage=$(sed '/^mkdir -p "\$out\/air"/,$d' "$recipe")
grep -q '^mkdir -p "\$out/air"' "$recipe"
nice -n 19 bash -c "$stage" "$recipe" "$job" arm64 "$job/unused.a"
crate="$job/translator/crates/metal2vulkan"
fixtures="$crate/src/tests/simd_matrix_forms"
strict="-fno-fast-math -ffp-contract=off"
for form in "strict27 15.0 $strict" "strict28 26.0 $strict" "fast27 15.0 -ffast-math" "fast28 26.0 -ffast-math"; do
    read -r name target flags <<< "$form"
    # shellcheck disable=SC2086
    nice -n 19 xcrun -sdk macosx metal $flags "-mmacosx-version-min=$target" -c "$here/products.metal" -o "$fixtures/$name.air"
done
cp "$here/products.rs" "$crate/src/tests/"
printf '\nmod products { include!("products.rs"); }\n' >> "$crate/src/tests/engine_simd_matrix_forms.rs"
nice -n 19 cargo +nightly-2026-11-15 test --offline --manifest-path "$crate/Cargo.toml" --lib \
    -- --nocapture engine_simd engine_agx lower::simd golden_hashes_match_the_table 2>&1 | tee "$job/tests.log"
# A missing name filter or assembler must not turn zero examples into a pass.
if grep -q 'SKIPPED:' "$job/tests.log"; then exit 1; fi
test "$(grep -c 'engine_simd_matrix_forms::products::.* \.\.\. ok' "$job/tests.log")" = "$(grep -c '^#\[test\]' "$here/products.rs")"
grep -q 'golden_hashes_match_the_table ... ok' "$job/tests.log"
