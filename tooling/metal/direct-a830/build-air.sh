#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
out=$1
arch=$2
archive=$3
# BEGIN NAM metadata
nam_source=${4:-}
# END NAM metadata
revision=624bab3918de5b978e1101517abca2b4fa426565
toolchain=nightly-2026-11-15
repo=${DIRECT_A830_TRANSLATOR_GIT:-"$out/translator.git"}
lineage="$here/../nam-ssbo-range/source/bridge-inputs/patches"
patches=(
  "$here/../translator-rebase/fork/0010-translator-Ignore-undeclared-function-constant-values.patch"
  "$lineage/air-generic-private-pointers-installed.patch"
  "$lineage/fork-0016-specialized-name-links.patch"
  "$lineage/fork-0018-specialized-linked-functions-closed-before-linking.patch"
  "$lineage/stitching-link-installed.patch"
  "$lineage/stitching-link-tests-installed.patch"
  "$lineage/stitching-signature-relax-installed.patch"
  "$lineage/stitching-signature-relax-tests-installed.patch"
  "$lineage/stitching-signature-relax-realpair-tests-installed.patch"
  "$lineage/air-mps-linked-pipeline-installed.patch"
  "$lineage/bridge-0010-core-image-kernel-libraries.patch"
  "$lineage/bridge-0012-srgb-extended-range-blend-rounded-model.patch"
  "$lineage/fork-0015-unattached-color-reads.patch"
  "$lineage/bridge-0004-fold-constant-global-field-loads.patch"
  "$lineage/macos-0002-lowering-access.patch"
  "$lineage/translator-device-buffer-descriptor-range.patch"
  "$lineage/translator-device-buffer-use-range.patch"
  "$lineage/bridge-0008-llvm-bitreverse.patch"
  "$here/air/0012-translator-Keep-fallback-function-constants-undefined.patch"
  "$here/air/0013-translator-loop-unroll-request-to-OpLoopMerge.patch"
  "$lineage/air-buffer-table-vector-offsets-installed.patch"
  # S47 02-fix-port-dropped-rebase2-1216
  "$here/air/0030-translator-array-buffer-element-layout.patch"
  "$here/air/0031-translator-array-buffer-surface.patch"
  "$here/air/0032-translator-air-inline-asm.patch"
  "$here/air/0033-wave3-independent-function-handles.patch"
  "$here/air/0034-macos-0003-gmark-deferred.patch"
  # S47 01-fix-translator-cargo-red-1216: three test/data companions for applied behaviour patches.
  # 0035 is the bless the line never ran: the raster-order patch compiled fetch_ordered on
  # swiftshader where the table held a refusal, and 0013's DontUnroll LoopControl moved every
  # atomics cell -- output changed under an unchanged key, the bump covered by the SEMANTICS_VERSION
  # 1938 sed below; the patch is the ignored bless test's own output on this lane. 0036 carries
  # bridge-0008's BASES count 31->32 (bitreverse); the fork line keeps that hunk in
  # recover-c178.patch, which this line does not stage. 0037 adds fork-0015's unattached_reads to
  # the encoding test's strip list. Test code and test data only: the library bytes are unchanged.
  "$here/air/0035-translator-bless-golden-hashes-after-raster-order-and-loop-unroll.patch"
  "$here/air/0036-translator-Test-bases-count-includes-bitreverse.patch"
  "$here/air/0037-translator-Test-inputs-encoding-strips-unattached-reads.patch"
  # S47 01-fix-m2v-air-e0609-next-1216: port of the lineage's
  # stitching-link-diagnostics-c179.patch (the RETIRED pending row): stitching-link-tests-installed's
  # assert_call_refusal reads the `reason` field, so the field must exist before the air test target
  # builds (else stitching_tests.rs:174 fails with E0609). Contextual hunks, identical +/- content;
  # verified applying on the 0030-0034 stack. The unlanded port-later branch carries the same rebase
  # as its air/0040 -- a land run keeps exactly one.
  "$here/air/0041-stitching-link-diagnostics-c179.patch"
  # S47 01-fix-land-port-later-ab-1216 batch A (formerly air/0065-0068 on
  # claude/02-fix-port-dropped-later-a-1216). 0062 is re-anchored after 0033's
  # table.rs test: the old hunk's anchor (the set/words test's closing brace)
  # is occupied by 0033's added test on this line; the test body is unchanged.
  # S47 01-fix-laterab-ca-varying-1216: bridge-0001-optional-constant-output-members is retired
  # (RETIRED.txt) and its test companion 0038 leaves with it. The patch suppresses the
  # NeedsInput FunctionConstant refusal this line answers by zeroing the constant
  # (render/GraphicsSpecialization.rs:198-221), so a vertex output member fed by an unset
  # constant compiles as undef, its varying dies, ir3 emits no output for the slot the
  # fragment reads, and link_pass refuses with fragment varying has no vertex producer.
  "$lineage/bridge-0009-patch-with-no-control-points.patch"
  "$here/air/0060-tests-patch-with-no-control-points.patch"
  "$lineage/air-maps-function-groups.patch"
  # translator-opencl-image-reflection stays applied: an OpenCL barrier backport
  # job may touch nearby lines, so it is never retired (01-fix-land-port-later-ab).
  "$lineage/translator-opencl-image-reflection.patch"
  "$here/air/0061-tests-opencl-image-reflection.patch"
  "$lineage/wave2-specialized-function-handles.patch"
  "$here/air/0062-tests-specialized-function-handles.patch"
  # S47 01-fix-land-port-later-ab-1216 batch B (formerly air/0074-0075 on
  # claude/02-fix-port-dropped-later-b-r2-1216, renumbered after this line's
  # highest). stitching-link-diagnostics-c179 itself is air/0041 (landed earlier by 01-fix-m2v-air-e0609-next-1216)
  # (contextual hunks, identical +/- content); its reason field must be staged
  # before the air test target builds (stitching-link-tests-installed's
  # assert_call_refusal reads it). The loop's validation-fixtures include keeps
  # rate-map-tests' two fixtures applied wherever the array order ends up.
  "$lineage/reflection-rate-map-installed.patch"
  "$lineage/reflection-sizeless-rate-map-installed.patch"
  "$lineage/fork-0021-turnip-dont-care-stores.patch"
  "$here/air/0063-tests-fork-0021.patch"
  "$lineage/reflection-rate-map-tests-installed.patch"
  # S47 02-fix-port-dropped-rebase3-1216
  # S47 02-fix-port-dropped-rebase3-1216: the metallib trio and the threadgroup zero-fill pair,
  # rebased for the Direct stage. Nothing here has to apply earlier than next's entries: the trio
  # touches only metal2vulkan-air/src/{bitcode,container} and the pair only metal2vulkan/src/{lower,
  # memory,spirv/interp,tests}, files no entry above them reaches (0013's tests/mod.rs hunk sits at
  # line 75, the pair's at 155). The numbers follow next's highest (0041).
  "$here/air/0042-air-legacy-metallib.patch"
  "$here/air/0043-app-0001-mtlb-22.patch"
  "$here/air/0044-app-0002-fat-slice-unwrap.patch"
  "$lineage/translator-threadgroup-zero-fill.patch"
  "$lineage/translator-threadgroup-explicit-zero-operands.patch"
  # The pair moves 114 golden-hash cells (six rows across the committed profiles), so the table is
  # re-blessed here instead of left stale under the bumped version -- the treatment 0035 gives the
  # raster-order and loop-unroll output. The bless test's own output on this lane.
  "$here/air/0048-translator-bless-golden-hashes-after-threadgroup-zero-fill.patch"
  # The GL front-end group (air-gld-prefix, gl-coreir-prefix-policy as air/0045, the abi set,
  # final15) keeps its own order: air-gld-prefix renames the air.* call prefix that 0045's enum
  # layout and final15's gl_prefix_enabled read, and 0045's hunks anchor on the FunctionGroups the
  # Direct stage replaced with VisibleFunctionReferences.
  "$lineage/air-gld-prefix.patch"
  "$here/air/0045-gl-coreir-prefix-policy.patch"
  "$lineage/gl-frontend-abi-flat-installed.patch"
  "$lineage/gl-frontend-abi-module-installed.patch"
  "$here/air/0046-gl-frontend-abi-tests-installed.patch"
  "$here/air/0047-gl-frontend-abi-module-merged-lists-installed.patch"
  "$lineage/final15-system-options-translator.patch"
  "$here/air/0064-translator-reflection-sizeless-pointee.patch"
  "$here/air/0065-translator-packed-vector-array-pointee.patch"
  "$here/air/0066-translator-reflection-specialized-adce-reads.patch"
  # W-159 (cap-simdgroup-matrix-1223): bfloat-result 8x8 products and matrix blocks through
  # pointers loaded from memory (Tint's argument buffers) lower instead of refusing; its
  # interpreter test compares tests/simdgroup-matrix/forms.metal with an Apple GPU byte for byte.
  # Only crates/metal2vulkan{,-air}/** paths, so the include filter below applies all of it.
  "$here/air/0067-translator-simdgroup-matrix-bf16-results-and-loaded-pointer-blocks.patch"
  # S47 01-fix-lineage-test-hunks-1216: 0010's test companion. The fork recipe git-am's 0010 and
  # 0011 together; the Direct line carried only the behaviour patch, leaving the two canon tests
  # expecting the typed FunctionConstantIndex error the `continue` replaced.
  "$here/../translator-rebase/fork/0011-translator-Test-ignoring-undeclared-function-constant-values.patch"
)
standalone_patch="$here/render/standalone-stage.patch"
ordered_attachment_patch="$lineage/translator-framebuffer-raster-order-groups.patch"
patch_ids=$(shasum -a 256 "${patches[@]}" "$standalone_patch" "$ordered_attachment_patch" | cut -d ' ' -f1 | paste -sd ' ' -)
source_id="$revision $(shasum -a 256 "$0" | cut -d ' ' -f1) $patch_ids"
# BEGIN NAM metadata
source_id="$revision $(sed '/^# BEGIN NAM metadata$/,/^# END NAM metadata$/d' "$0" | shasum -a 256 | cut -d ' ' -f1) $patch_ids"
# END NAM metadata
mkdir -p "$out"
if [ ! -f "$out/translator/Cargo.toml" ] ||
   [ "$(cat "$out/translator-revision" 2>/dev/null || true)" != "$source_id" ]; then
  if [ -z "${DIRECT_A830_TRANSLATOR_GIT:-}" ]; then
    if [ ! -d "$repo" ]; then git init --bare "$repo"; fi
    if ! git -C "$repo" cat-file -e "$revision^{commit}"; then
      git -C "$repo" fetch --depth=1 https://github.com/steelbrain/metal2vulkan.git "$revision"
    fi
  fi
  stage=$(mktemp -d "$out/translator.XXXXXXXX")
  trap 'rm -rf "$stage"' EXIT
  git -C "$repo" archive "$revision" | tar -x -C "$stage"
  /usr/bin/patch -s -f -F 0 -V never -r /dev/null -d "$stage" -p1 -i "${patches[0]}"
  # The installed patch anchors this insertion after c179's bounded-slot
  # constant. In the pinned upstream tree the preceding constant is POINTER_BYTES.
  sed -e "s|^ /// Above this many possible slots, use the existing whole-cell analysis\\.$| /// The store size of a pointer (the AIR datalayout's \`p:64\`).|" \
      -e 's/^ const MAX_BOUNDED_SLOTS: u64 = 32;$/ const POINTER_BYTES: i64 = 8;/' "${patches[1]}" |
    /usr/bin/patch -s -f -F 0 -V never -r /dev/null -d "$stage" -p1
  # Direct links the AIR compiler without the Vulkan runtime. A lineage patch's
  # cache hunk is anchored to the installed compiler's semantics version (git
  # takes the first pattern that matches, so the exclude precedes the includes)
  # and the closing sed below sets the Direct line's version. The docs include
  # lets a ported patch's own test read the ledger row it adds (docs are not
  # compiled; only shader-perf4-api and shader-perf4 carry a docs hunk). The refusal-surface reach table goes with the
  # docs ledger (0032 adds InlineAsm to both; refusal_surface.py --check reads them together). The
  # reflection-fixtures include keeps reflection-rate-map-tests-installed's two rate_map fixtures
  # applied wherever the array order ends up (01-fix-land-port-later-ab batch B).
  git -C "$stage" init -q
  for ((i = 2; i < ${#patches[@]} - 1; ++i)); do
    git -C "$stage" apply --exclude='crates/metal2vulkan/src/cache/mod.rs' \
      --include='crates/metal2vulkan/**' --include='crates/metal2vulkan-air/**' \
      --include='docs/**' --include='scripts/refusal-surface/reach.tsv' \
      --include='crates/metal2vulkan-validation/fixtures/public/reflection/**' "${patches[i]}"
  done
  git -C "$stage" apply --exclude='crates/metal2vulkan/src/cache/mod.rs' "${patches[i]}"
  git -C "$stage" apply "$standalone_patch"
  # The raster-order patch's own test hunk sits outside lower/fragment/: name the other paths the
  # patch really touches (its unit test, the fixture-expectation ledger, the API docs) so they
  # apply too. The cache hunk stays out by design (the sed below sets this line's version).
  git -C "$stage" apply \
    --include='crates/metal2vulkan/src/lower/fragment/**' \
    --include='crates/metal2vulkan/src/tests/engine_fragment.rs' \
    --include='crates/metal2vulkan/tests/public_fixture_expectations_engine.tsv' \
    --include='docs/API.md' \
    "$ordered_attachment_patch"
  # The threadgroup zero-fill pair changes translated output (a zeroinitializer threadgroup global
  # gains its zero-fill barrier), so the staged semantics version moves with the port: one above
  # whatever this line already closes at (1938 here, the cargo-red lane's bump), i.e. 1939. The
  # pair's own cache hunks (1926->1928->1929 on the NAM line) are excluded at apply like every
  # other cache hunk, so this sed is the only place the Direct line's version is set. 0067 turns
  # two refusals into translations (a bfloat-result product, a block through a loaded pointer),
  # an output change under an unchanged key: 1940.
  sed 's/^pub const SEMANTICS_VERSION: u32 = 1922;$/pub const SEMANTICS_VERSION: u32 = 1940;/' \
    "$stage/crates/metal2vulkan/src/cache/mod.rs" > "$stage/cache-version"
  mv "$stage/cache-version" "$stage/crates/metal2vulkan/src/cache/mod.rs"
  rm -rf "$stage/.git"
  if [ -d "$out/translator" ]; then rm -rf "$out/translator"; fi
  mv "$stage" "$out/translator"
  printf '%s\n' "$source_id" > "$out/translator-revision"
  trap - EXIT
fi

mkdir -p "$out/air" "$out/rt" "$out/gfx" "$(dirname "$archive")"
rsync --checksum "$here/rt/air.rs" "$out/rt/air.rs"
gfx_source=$(mktemp "$out/gfx/air.XXXXXXXX")
cp "$here/gfx/air.rs" "$gfx_source"
TMPDIR="$out/gfx" /usr/bin/patch -s -f -F 0 -V never -r /dev/null "$gfx_source" < "$here/render/graphics-texel-buffer.patch"
if cmp -s "$gfx_source" "$out/gfx/air.rs"; then
  rm "$gfx_source"
else
  mv "$gfx_source" "$out/gfx/air.rs"
fi
rsync --checksum "$here/air/"Cargo.{toml,lock} "$out/air/"
rsync --checksum "$here/air/air.rs" "$out/air/compute.rs"
rsync --checksum "$here/air/LibraryCache.rs" "$out/air/"
rsync --checksum "$here/render/"{air.rs,GraphicsSpecialization.rs} "$out/air/"
# BEGIN NAM metadata
if [ -n "$nam_source" ]; then
  # Build the NAM entry points from a separate crate root so the original
  # AIR archive remains available for the existing shader cache identity.
  mkdir -p "$out/nam-air"
  rsync --checksum "$out/air/"{air.rs,compute.rs,GraphicsSpecialization.rs,Cargo.toml,Cargo.lock} "$out/nam-air/"
  rsync --checksum "$nam_source" "$out/nam-air/NAMLibraryAir.rs"
  printf '\ninclude!("NAMLibraryAir.rs");\n' >> "$out/nam-air/air.rs"
fi
# END NAM metadata
export PATH="$PATH:$HOME/.cargo/bin"
SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export SDKROOT
export MACOSX_DEPLOYMENT_TARGET=14.0
export CARGO_TARGET_DIR="$out/target-$arch"

cargo_home=${CARGO_HOME:-"$HOME/.cargo"}
rust_sysroot=$(rustc "+$toolchain" --print sysroot)
rustflags=("--remap-path-prefix=$out=/piano-direct-air"
           "--remap-path-prefix=$cargo_home=/cargo"
           "--remap-path-prefix=$rust_sysroot=/rust")
target=aarch64-apple-darwin
args=()
if [ "$arch" = arm64e ]; then
  target=arm64e-apple-darwin
  spec="$here/../c179/bridge-inputs/$target.json"
  args=('-Zbuild-std=std,panic_unwind' -Zjson-target-spec)
  rustflags+=(-Zpointer-authentication=-init-fini)
else
  spec=$target
fi
CARGO_ENCODED_RUSTFLAGS=$(printf '%s\x1f' "${rustflags[@]}")
export CARGO_ENCODED_RUSTFLAGS=${CARGO_ENCODED_RUSTFLAGS%$'\x1f'}
# BEGIN NAM metadata
if [ -n "$nam_source" ]; then
  # Single codegen unit for the NAM wrapper crate so every #[no_mangle] C entry
  # point shares one archive object with the compiler callbacks and is retained
  # by libpiano_a830_direct.dylib without perturbing cache-identity.
  cargo "+$toolchain" rustc --locked --release --manifest-path "$out/nam-air/Cargo.toml" \
    ${args[@]+"${args[@]}"} --target "$spec" -- -C codegen-units=1
else
# END NAM metadata
cargo "+$toolchain" build --locked --release --manifest-path "$out/air/Cargo.toml" \
  ${args[@]+"${args[@]}"} --target "$spec"
# BEGIN NAM metadata
fi
# END NAM metadata
built="$CARGO_TARGET_DIR/$target/release/libpiano_a830_air.a"
# Cargo's -C extra-filename (unit_id) hash keeps the absolute package URL of
# path dependencies outside the workspace even under trim-paths. The archive
# stores those member names and the Direct build tag hashes the archive bytes,
# so the linked dylib would differ between build paths. Zero the unit-hash
# token in the inline member-name table: the archive then hashes identically.
normalized=$(mktemp "$archive.XXXXXXXX")
trap 'rm -f "$normalized"' EXIT
python3 - "$built" "$normalized" <<'PY'
import os, re, stat, sys
path, normalized = sys.argv[1:]
with open(path, 'rb') as source:
    data = bytearray(source.read())
    mode = stat.S_IMODE(os.fstat(source.fileno()).st_mode)
assert data[:8] == b'!<arch>\n', path
off = 8
while off < len(data) - 60:
    hdr = data[off:off + 60]
    if hdr[58:60] != b'`\n':
        break
    size = int(hdr[48:58])
    name_field = hdr[:16].decode().strip()
    if name_field.startswith('#'):
        num, m = (int(x) for x in name_field[1:].split('/'))
        region = data[off + 60:off + 60 + m]
        fixed = re.sub(rb'(?<=-)[0-9a-f]{16}(?=\.)', b'0' * 16, bytes(region))
        data[off + 60:off + 60 + m] = fixed
    off += 60 + size + (size & 1)
with open(normalized, 'wb') as output:
    output.write(data)
    os.fchmod(output.fileno(), mode)
PY
if ! cmp -s "$normalized" "$archive"; then
  mv -f "$normalized" "$archive"
fi
