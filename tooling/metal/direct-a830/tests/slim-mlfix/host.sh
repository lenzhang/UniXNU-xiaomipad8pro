#!/bin/bash
# SPDX-License-Identifier: MIT
# Offline only. Run as bash host.sh [FILTER...]. No driver or GPU.
# The cases through the production translator and the SPIR-V interpreter, with the suites of the code
# that 0082 changes and the golden output table.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
recipe="$here/../../build-air.sh"
root=${SLIM_MLFIX_SCRATCH:-/Volumes/extssd2tb/scratch/opus-build-1225/thermal-105}
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
export DIRECT_A830_TRANSLATOR_GIT=${DIRECT_A830_TRANSLATOR_GIT:-"$HOME/scratch/direct-a830-caches/translator.git"}
test -d "$DIRECT_A830_TRANSLATOR_GIT"
grep -q '0082-translator-llvm-integer-operations-of-any-width.patch' "$recipe"
job=$(mktemp -d "$root/slim-mlfix.XXXXXXXX")
trap 'rm -rf "$job"' EXIT
export TMPDIR="$job/" CARGO_TARGET_DIR="$job/target" CARGO_NET_OFFLINE=true RUST_MIN_STACK=33554432
export CARGO_BUILD_JOBS=4 CARGO_PROFILE_TEST_DEBUG=0 CARGO_INCREMENTAL=0 RUST_TEST_THREADS=4
# The production staging prefix with its real $0, stopped before it builds an archive.
grep -q '^mkdir -p "\$out/air"' "$recipe"
nice -n 19 bash -c "$(sed '/^mkdir -p "\$out\/air"/,$d' "$recipe")" "$recipe" "$job" arm64 "$job/unused.a"
crate="$job/translator/crates/metal2vulkan"
fixtures="$crate/src/tests/simd_matrix_forms"
python3 "$here/cases.py" "$fixtures/ml-cases.txt"
python3 "$here/shapes.py" "$job/shapes.ll"
for form in "strict -fno-fast-math -ffp-contract=off" "fast -ffast-math"; do
    read -r name flags <<< "$form"
    for source in "$here/ml.metal" "$job/shapes.ll"; do
        stem=$(basename "${source%.*}")
        # shellcheck disable=SC2086
        nice -n 19 xcrun -sdk macosx metal $flags -mmacosx-version-min=26.0 -c "$source" -o "$fixtures/$name-$stem.air"
    done
done
cp "$here/cases.rs" "$fixtures/ml.rs"
printf '\n#[path = "simd_matrix_forms/ml.rs"]\nmod ml;\n' >> "$crate/src/tests/engine_simd_matrix_forms.rs"
run() { nice -n 19 cargo +nightly-2026-11-15 test --offline --manifest-path "$job/translator/crates/$1/Cargo.toml" --lib -- "${@:2}"; }
run metal2vulkan-air intrinsics 2>&1 | tee "$job/air.log"
run metal2vulkan "${@:-engine_simd}" golden_hashes_match_the_table 2>&1 | tee "$job/tests.log"
# A name filter that matches nothing must not pass.
grep -q 'test result: ok. [1-9]' "$job/air.log"
test "$(grep -c 'engine_simd_matrix_forms::ml::.* \.\.\. ok' "$job/tests.log")" = "$(grep -c '^#\[test\]' "$here/cases.rs")"
grep -q 'golden_hashes_match_the_table ... ok' "$job/tests.log"
