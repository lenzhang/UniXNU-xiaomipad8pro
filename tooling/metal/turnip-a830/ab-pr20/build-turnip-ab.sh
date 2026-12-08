#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-process A/B of PR #20 (Mesa 0024 GMEM autotune, 0025 fence watcher, 0026 async BO reclaim)
# on the nam2-r4a standalone Turnip recipe, which needs no seed staging:
#   A (control) = the recipe unchanged: the pinned Droid-VM Mesa, the 23 VM patches, the 22-patch Piano series
#   B           = the same + 0024, 0025, 0026 from tooling/metal/turnip-a830/mesa, appended after the series in that order
# The recipe's own `LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1` applies every patch; a hunk that does not
# apply at fuzz 0 fails the build before anything is configured (see `replay` for the per-hunk log).
# Diagnostic variants (variants/*.patch): each is A (the 45 recipe patches) + ONE extra patch applied after 0090, built into its own
# work directory and arm directory (D-ibsize, E-indexzero for the part-8 fault FAR 0x8dd00000000). A itself is never changed.
# The source recipe is only read. Nothing here touches a tablet, an image or the installed driver.
#
# usage: build-turnip-ab.sh stage | build A | build B | build D | build E | replay | inspect | vdiff | clean
#   stage    copy the recipe script and its inputs to $TURNIP_AB_OUT/recipe, add the three PR patches, derive the B script
#   build    run one recipe script (A: byte-identical copy of build-turnip-r4a.sh; B: the copy with its patch list extended)
#   replay   apply 0024, 0025, 0026 verbosely to a copy of A's Mesa tree and diff it against B's tree
#   inspect  record arch, signature, sha256, CDHash, size and otool -L of both dylibs; write SHA256SUMS
#   build D|E  the variant build: A's recipe + variants/D-ibsize.patch (MAX_IB_DWORDS 0x01ffff) or variants/E-indexzero.patch
#              (INDEX_VULKAN/INDEX_DX size 0 when the index buffer address is 0); run `build A` first
#   vdiff    diff -ru of A's Mesa tree against each built variant tree (one hunk per file edit) -> $TURNIP_AB_OUT/variant-diffs.txt
#   clean    delete the Mesa trees and meson build directories, keep the dylibs, stamps and logs
# env:   TURNIP_AB_RECIPE  (stage) the nam2-r4a checkout: PINS, inputs/, scripts/build-turnip-r4a.sh, scripts/macho-weak-self-binds.py,
#                         and a git object store that holds the Mesa pin, as the recipe's `git fetch` fallback is not wanted here
#        TURNIP_AB_OUT     build root (default <checkout>/out/turnip-pr20-ab): recipe copy, Mesa/meson work directories, logs
#        TURNIP_AB_ARMS    where A-control/ and B-pr20/ (the dylib and its SHA256SUMS) go (default <checkout>/out)
#        NAM2_MESON_BIN    the recipe's own override: a bin directory with meson 1.12.1, mako 1.4.3, PyYAML 6.0.3, packaging 26.3
#        NAM2_MESA_JOBS    compile jobs of one build (the recipe's own override; default hw.ncpu)
set -euo pipefail
D=$(cd "$(dirname "$0")/../../../.." && pwd -P)
OUT=${TURNIP_AB_OUT:-$D/out/turnip-pr20-ab}
ARMS=${TURNIP_AB_ARMS:-$D/out}
SRC=${TURNIP_AB_RECIPE:-}
R=$OUT/recipe
PINS=(A-control:inputs/turnip/R4A.sha256 B-pr20:inputs/turnip/QUALIFIED.sha256 D-ibsize: E-indexzero:)
V=$(cd "$(dirname "$0")" && pwd -P)/variants

usage() { sed -n '/^# usage:/,/^#   clean/p' "$0" | cut -c3-; exit "${1:-0}"; }
case ${1:-} in
    -h|--help) usage 0 ;;
    stage|build|replay|inspect|vdiff|clean) ;;
    *) usage 2 >&2 ;;
esac
mkdir -p "$OUT"

stage() {
    [[ -n $SRC ]] || { echo 'set TURNIP_AB_RECIPE to the nam2-r4a checkout' >&2; exit 2; }
    [[ -f $SRC/scripts/build-turnip-r4a.sh && -f $SRC/PINS && -d $SRC/inputs/abi ]] || {
        echo "TURNIP_AB_RECIPE=$SRC is not the nam2-r4a checkout" >&2; exit 2; }
    mkdir -p "$R/scripts" "$R/inputs" "$OUT/tmp"
    cp "$SRC/scripts/build-turnip-r4a.sh" "$SRC/scripts/macho-weak-self-binds.py" "$R/scripts/"
    cp "$SRC/PINS" "$R/"
    cp -R "$SRC/inputs/turnip" "$SRC/inputs/turnip-vm" "$SRC/inputs/abi" "$R/inputs/"
    mkdir -p "$R/inputs/turnip-pr20"
    cp "$D"/tooling/metal/turnip-a830/mesa/002[456]-*.patch "$R/inputs/turnip-pr20/"
    [[ $(ls "$R/inputs/turnip-pr20" | wc -l) -eq 3 ]]
    # B differs from A in its patch list only: three PR patches after 0090, and the two count guards 22->25, 45->48.
    python3 -B - "$R/scripts/build-turnip-r4a.sh" "$R/scripts/build-turnip-pr20.sh" <<'EOF'
import sys
src, dst = sys.argv[1:3]
text = open(src).read()
subs = [("# Piano's standalone Turnip stages, with the system-driver patch series after 0019.\n",
         "# Piano's standalone Turnip stages, with the system-driver patch series after 0019,\n"
         "# then PR #20's 0024, 0025, 0026 after the 22-patch series (derived by build-turnip-ab.sh).\n"),
        ("inputs/turnip/0090-*.patch)\n", "inputs/turnip/0090-*.patch inputs/turnip-pr20/*.patch)\n"),
        ("-eq 22 ]]\n", "-eq 25 ]]\n"), ("-eq 45 ]]\n", "-eq 48 ]]\n")]
for old, new in subs:
    if text.count(old) != 1:
        sys.exit(f'anchor not found exactly once: {old!r}')
    text = text.replace(old, new)
open(dst, 'w').write(text)
EOF
    # Variants D and E differ from A in the patch list only: one variants/*.patch after 0090, count guards 22->23, 45->46.
    local v
    mkdir -p "$R/inputs/turnip-var"
    for v in D-ibsize E-indexzero; do
        [[ -f $V/$v.patch ]] || { echo "missing $V/$v.patch" >&2; exit 2; }
        cp "$V/$v.patch" "$R/inputs/turnip-var/"
        python3 -B - "$R/scripts/build-turnip-r4a.sh" "$R/scripts/build-turnip-var-$v.sh" "$v" <<'EOF2'
import sys
src, dst, v = sys.argv[1:4]
text = open(src).read()
subs = [("# Piano's standalone Turnip stages, with the system-driver patch series after 0019.\n",
         "# Piano's standalone Turnip stages, with the system-driver patch series after 0019,\n"
         f"# then the diagnostic variant patch {v} after 0090 (derived by build-turnip-ab.sh).\n"),
        ("inputs/turnip/0090-*.patch)\n", f"inputs/turnip/0090-*.patch inputs/turnip-var/{v}.patch)\n"),
        ("-eq 22 ]]\n", "-eq 23 ]]\n"), ("-eq 45 ]]\n", "-eq 46 ]]\n")]
for old, new in subs:
    if text.count(old) != 1:
        sys.exit(f'anchor not found exactly once: {old!r}')
    text = text.replace(old, new)
open(dst, 'w').write(text)
EOF2
    done
    # The recipe runs `git archive $pin` in its own root and fetches the pin from GitHub when the object is missing.
    # Borrow the source checkout's object store instead (read-only through objects/info/alternates), shallow boundary included.
    local pin gitdir
    pin=$(awk '$1=="mesa" {print $2}' "$R/PINS")
    if [[ ! -d $R/.git ]]; then
        git init -q "$R"
        gitdir=$(git -C "$SRC" rev-parse --absolute-git-dir)
        mkdir -p "$R/.git/objects/info"
        printf '%s\n' "$gitdir/objects" >"$R/.git/objects/info/alternates"
        [[ -f $gitdir/shallow ]] && cp "$gitdir/shallow" "$R/.git/shallow"
        git -C "$R" update-ref "refs/tags/upstream-mesa-${pin:0:8}" "$pin"
    fi
    git -C "$R" cat-file -e "$pin^{commit}" || { echo "Mesa pin $pin is not in $SRC" >&2; exit 1; }
    echo "== A script is the source recipe: $(cmp -s "$SRC/scripts/build-turnip-r4a.sh" "$R/scripts/build-turnip-r4a.sh" && echo identical || echo DIFFERENT)"
    echo "== B script against A script:"
    diff -u "$R/scripts/build-turnip-r4a.sh" "$R/scripts/build-turnip-pr20.sh" || true
    echo "== recipe inputs: $(ls "$R/inputs/turnip-vm" | wc -l | tr -d ' ') VM patches, $(ls "$R/inputs/turnip"/*.patch | wc -l | tr -d ' ') Piano patches, $(ls "$R/inputs/turnip-pr20" | wc -l | tr -d ' ') PR patches, pin $pin"
}

build() {
    local variant=$1 script name work
    case $variant in
        A) script=build-turnip-r4a.sh name=A-control ;;
        B) script=build-turnip-pr20.sh name=B-pr20 ;;
        D) script=build-turnip-var-D-ibsize.sh name=D-ibsize ;;
        E) script=build-turnip-var-E-indexzero.sh name=E-indexzero ;;
        *) usage 2 >&2 ;;
    esac
    [[ -x $R/scripts/$script || -f $R/scripts/$script ]] || { echo "run `stage` first" >&2; exit 2; }
    work=$OUT/work-$variant            # the recipe builds in "$1/turnip"
    mkdir -p "$ARMS/$name" "$OUT/tmp" "$work"
    # The environment build-nam2.sh hands to the recipe; the recipe adds its own PATH, cross file and meson options.
    export TMPDIR="$OUT/tmp/" SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
    export MACOSX_DEPLOYMENT_TARGET=14.0 PYTHONDONTWRITEBYTECODE=1 PYTHONHASHSEED=0
    echo "== $(date '+%F %T') build $variant: bash $R/scripts/$script $work $ARMS/$name/libvulkan_freedreno.dylib" >"$OUT/build-$variant.log"
    bash "$R/scripts/$script" "$work" "$ARMS/$name/libvulkan_freedreno.dylib" >>"$OUT/build-$variant.log" 2>&1
    echo "== $(date '+%F %T') done" >>"$OUT/build-$variant.log"
    grep -v -E '^\[[0-9]+/[0-9]+\] ' "$OUT/build-$variant.log"   # the log without ninja's per-edge lines
    cat "$work/turnip/mesa.stamp"
}

vdiff() {   # A's tree against each variant tree: the variant is exactly its one patch (paths relative to $OUT, timestamps dropped)
    local v
    : >"$OUT/variant-diffs.txt"
    for v in D E; do
        [[ -d $OUT/work-$v/turnip/mesa ]] || { echo "work-$v tree missing (cleaned or not built)" >&2; continue; }
        { echo "== A tree -> $v tree"
          (cd "$OUT" && diff -ru -x '*.orig' work-A/turnip/mesa work-$v/turnip/mesa 2>/dev/null | awk -F'\t' '/^(---|\+\+\+) / { print $1; next } { print }') || true
        } | tee -a "$OUT/variant-diffs.txt"
    done
}

replay() {   # the per-hunk log of the three PR patches, and proof that the recipe's silent application made the same tree
    local copy=$OUT/tmp/replay-mesa p
    rm -rf "$copy"
    cp -R "$OUT/work-A/turnip/mesa" "$copy"
    export PATCH_VERBOSE=1             # Apple's patch: one result line per hunk, with any line offset
    for p in "$R"/inputs/turnip-pr20/*.patch; do
        echo "== LC_ALL=C /usr/bin/patch -f -F 0 -V never -r /dev/null -p1 < ${p##*/}"
        LC_ALL=C /usr/bin/patch -f -F 0 -V never -r /dev/null -p1 -d "$copy" <"$p" || echo "FAILED: $p"
    done
    find "$copy" -name '*.orig' -type f -delete
    if diff -r "$copy" "$OUT/work-B/turnip/mesa"; then echo "== replay tree is identical to B's tree"; else echo "== replay tree DIFFERS from B's tree"; fi
    rm -rf "$copy"
}

inspect() {
    local entry name dylib text pins
    pins=" R4A=$(cat "$R/inputs/turnip/R4A.sha256") QUALIFIED=$(cat "$R/inputs/turnip/QUALIFIED.sha256")"
    : >"$OUT/FACTS.txt"
    for entry in "${PINS[@]}"; do
        name=${entry%%:*} dylib=$ARMS/${entry%%:*}/libvulkan_freedreno.dylib
        [[ -f $dylib ]] || { echo "$dylib missing" >&2; continue; }
        text=$(shasum -a 256 "$dylib" | awk '{ print $1 }')
        (cd "$ARMS/$name" && shasum -a 256 libvulkan_freedreno.dylib >SHA256SUMS && shasum -a 256 -c SHA256SUMS)
        {
            echo "[$name] $dylib"
            echo "sha256 $text"
            local matched=none
            for pin in $pins; do [[ ${pin#*=} == "$text" ]] && matched=${pin%%=*}; done
            echo "matches: $matched (of R4A.sha256, QUALIFIED.sha256)"
            echo "size $(stat -f %z "$dylib") bytes"
            echo "arch $(lipo -archs "$dylib"); $(file -b "$dylib")"
            vtool -show-build "$dylib" | tr -s ' \n' ' '; echo
            codesign -dvvv "$dylib" 2>&1 | grep -E '^(Identifier|Format|CodeDirectory|CDHash|Signature|Sealed Resources|TeamIdentifier)='
            codesign --verify --strict --verbose=2 "$dylib" 2>&1
            echo "otool -L:"; otool -L "$dylib" | tail -n +2
            echo
        } | tee -a "$OUT/FACTS.txt"
    done
}

clean() {
    rm -rf "$OUT"/work-{A,B,D,E}/turnip/{mesa,meson,tmp} "$OUT/tmp/replay-mesa"
    du -sh "$OUT"/*/
}

"$@"
