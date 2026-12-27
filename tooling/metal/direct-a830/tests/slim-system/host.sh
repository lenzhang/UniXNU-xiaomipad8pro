#!/bin/bash
# SPDX-License-Identifier: MIT
# Offline only. Run as bash host.sh. No driver or GPU.
# tables.metal and written AIR through the production translator and the SPIR-V interpreter, with the suites of the
# pointers, constant tables and resource lists 0083 touches, and the golden output table.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
recipe="$here/../../build-air.sh"
root=/Volumes/extssd2tb/scratch/opus-build-1225/thermal-105
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$HOME/.cargo/bin:$PATH"
export DIRECT_A830_TRANSLATOR_GIT=${DIRECT_A830_TRANSLATOR_GIT:-"$HOME/scratch/direct-a830-caches/translator.git"}
test -d "$DIRECT_A830_TRANSLATOR_GIT"
command -v llvm-as >/dev/null
job=$(mktemp -d "$root/slim-system.XXXXXXXX")
trap 'rm -rf "$job"' EXIT
export TMPDIR="$job/" CARGO_TARGET_DIR="$job/target" CARGO_NET_OFFLINE=true
export CARGO_BUILD_JOBS=4 CARGO_PROFILE_TEST_DEBUG=0 CARGO_INCREMENTAL=0 RUST_TEST_THREADS=4
# The production staging prefix with its real $0, stopped before it builds an archive.
stage=$(sed '/^mkdir -p "\$out\/air"/,$d' "$recipe")
grep -q '^mkdir -p "\$out/air"' "$recipe"
nice -n 19 bash -c "$stage" "$recipe" "$job" arm64 "$job/unused.a"
crate="$job/translator/crates/metal2vulkan"
bash "$here/add.sh" "$crate"
# A name that matches nothing, or a missing assembler, must not turn zero examples into a pass.
nice -n 19 cargo +nightly-2026-11-15 test --offline --manifest-path "$crate/Cargo.toml" --lib \
    -- --nocapture held:: lists:: products:: constants:: waits:: engine_matmul2d engine_pointer_cells engine_handles engine_buffer_table \
    constant_blob_footprint engine_function_constant golden_hashes_match_the_table 2>&1 | tee "$job/tests.log"
if grep -q 'SKIPPED:' "$job/tests.log"; then exit 1; fi
test "$(grep -cE '::(held|lists|products|constants|waits)::.* \.\.\. ok' "$job/tests.log")" = \
    "$(cat "$here"/{held,lists_textures,lists_buffers,products,constants,waits}.rs | grep -c '^#\[test\]')"
grep -q 'golden_hashes_match_the_table ... ok' "$job/tests.log"
