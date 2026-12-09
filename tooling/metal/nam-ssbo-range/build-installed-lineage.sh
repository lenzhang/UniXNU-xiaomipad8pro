#!/bin/bash
# Build NativeAdrenoMetal for the INSTALLED lineage with the A830 bound replay by default.
#
# usage: build-installed-lineage.sh LINEAGE_TREE WORK_DIR
#
# LINEAGE_TREE is the translator tree the installed NativeAdrenoMetal (sha256 5b611f03...) was built from (tree digest
# 3918bba5...); it is read, never written. A copy of it in WORK_DIR/translator takes
# source/bridge-inputs/patches/render-icb-a830-bound-replay-installed.patch and then
# source/bridge-inputs/patches/kept-token-mutex-drop-installed.patch and the three gl-frontend-abi-*-installed.patch
# files (the AIR shapes Apple's OpenGL front end writes; each applied with -F 0), the bridge is built by
# the recipe of build-final7.sh (the one build-final8d.sh ends in) over a scratch copy of bridge-manifest.json whose
# translator entry names the copy, and source/relink-plugin.sh links the frontend series beside it. Nothing is written
# into this tree. The result is WORK_DIR/build/{NativeAdrenoMetal,nam-gl-compiler,libnative_metal_bridge.a,SHA256SUMS}.
#
# The bridge builder verifies the manifest's digests, and the manifest names the pristine checkout: the scratch copy
# answers it with the patched copy's digest. relink-plugin.sh refuses the public frontend base (its digest is not the
# pinned one: the public snapshot lacks AGENTS.md): the link runs through a scratch copy of the script that reports the
# refusal instead of stopping. Cargo names each path dependency's symbols after the dependency's absolute path, so a
# build of the same tree from another directory gives the same code under other symbol names: compare tree digests and
# code, or build from the directory the reference was built in.
set -euo pipefail

scope=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$scope/../../.." && pwd)
tree=$(cd "${1:?usage: build-installed-lineage.sh LINEAGE_TREE WORK_DIR}" && pwd)
mkdir -p "${2:?usage: build-installed-lineage.sh LINEAGE_TREE WORK_DIR}"
work=$(cd "$2" && pwd)
patches=("$scope/source/bridge-inputs/patches/render-icb-a830-bound-replay-installed.patch"
         "$scope/source/bridge-inputs/patches/kept-token-mutex-drop-installed.patch"
         "$scope/source/bridge-inputs/patches/gl-frontend-abi-module-installed.patch"
         "$scope/source/bridge-inputs/patches/gl-frontend-abi-flat-installed.patch"
         "$scope/source/bridge-inputs/patches/gl-frontend-abi-tests-installed.patch")
helper=$repo/tooling/kernel/build-kernel.py
file=crates/metal2vulkan-runtime/src/render/executions.rs
[ -f "$tree/$file" ] || { echo "not a translator tree: $tree" >&2; exit 1; }
hash_tree() { python3 -B "$helper" --hash-tree "$1"; }

rm -rf "$work/translator"
cp -Rc "$tree" "$work/translator"
# /usr/bin/patch backs each file up as .orig even with -V never, over the lineage's own stale backup of the same name
# (the tree digest covers it): that backup is held aside and put back, so the copy is the lineage tree plus the patches
# alone. Each patch changes the one file its header names.
stale=$work/stale-orig
hunks=0
for patch in "${patches[@]}"; do
    target=$(sed -n '1s|^--- a/||p' "$patch")
    [ -f "$work/translator/$target" ] || { echo "$patch: no $target in the copy" >&2; exit 1; }
    rm -f "$stale"
    [ -f "$work/translator/$target.orig" ] && mv "$work/translator/$target.orig" "$stale"
    LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$work/translator" < "$patch"
    if [ -f "$stale" ]; then mv -f "$stale" "$work/translator/$target.orig"; else rm -f "$work/translator/$target.orig"; fi
    hunks=$(( hunks + $(grep -c '^@@' "$patch") ))
done
echo "lineage tree $(hash_tree "$tree")"
echo "patched tree $(hash_tree "$work/translator")"

python3 -B - "$scope/source/bridge-inputs/bridge-manifest.json" "$work/translator" "$work/bridge-manifest.json" "$helper" <<'PY'
import hashlib, json, pathlib, subprocess, sys
repo_manifest, translator, output, helper = map(pathlib.Path, sys.argv[1:5])
base = repo_manifest.parent
data = json.loads(repo_manifest.read_text())
data['translator'] = {'path': str(translator),
                      'sha256': subprocess.check_output(['python3', '-B', str(helper), '--hash-tree', str(translator)], text=True).strip()}
for name in ('native_metal', 'target_spec', 'cargo_lock'):
    data[name]['path'] = str((base / data[name]['path']).resolve())
for entry in data['patches']:
    path = (base / entry['path']).resolve()
    assert hashlib.sha256(path.read_bytes()).hexdigest() == entry['sha256'], path
    entry['path'] = str(path)
output.write_text(json.dumps(data, indent=1) + '\n')
PY

export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export LLVM_AS=/opt/homebrew/opt/llvm/bin/llvm-as CARGO_NET_OFFLINE=true CARGO_INCREMENTAL=0
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
export TMPDIR="$work/temp"
mkdir -p "$TMPDIR" "$work/build"
PYTHONPATH="$repo/tooling/kernel" python3 -B "$scope/source/tooling/metal/build-metal-bridge.py" \
    "$work/bridge-manifest.json" "$work/build/libnative_metal_bridge.a"

link=$work/relink-tree
mkdir -p "$link/source"
ln -sfn "$scope/source/build" "$link/source/build"
ln -sfn "$scope/host" "$link/host"
python3 -B - "$scope/source/relink-plugin.sh" "$link/source/relink-plugin.sh" <<'PY'
import pathlib, sys
src, dst = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
text = src.read_text()
for old, new in (
    ('O=$S/build\n', 'O=${SCRATCH_OUT:?}\n'),
    ('BRIDGE=${BRIDGE:-$S/out/libnative_metal_bridge-c180.a}\n', 'BRIDGE=${BRIDGE:?}\n'),
    ('EXE=${EXE:-$S/NativeAdrenoMetal}\n', 'EXE=${EXE:-$O/NativeAdrenoMetal}\n'),
    ('FRONTEND_ID=$(python3 -B "$S/tooling/kernel/build-kernel.py" --hash-tree "$U")\n',
     'FRONTEND_ID=$(python3 -B "${HASH_TREE_HELPER:?}" --hash-tree "$U")\n'),
    ('[ "$FRONTEND_ID" = "$FRONTEND_PIN" ] || { echo "FRONTEND_DIR digest mismatch" >&2; exit 1; }\n',
     '[ "$FRONTEND_ID" = "$FRONTEND_PIN" ] || echo "scratch: FRONTEND_DIR digest $FRONTEND_ID is not the pinned $FRONTEND_PIN; building on" >&2\n'),
):
    assert text.count(old) == 1, old
    text = text.replace(old, new)
dst.write_text(text)
PY
mkdir -p "$work/plugin"
env -u NMB_FRAME_ROWS SCRATCH_OUT="$work/plugin" BRIDGE="$work/build/libnative_metal_bridge.a" EXE="$work/build/NativeAdrenoMetal" \
    HASH_TREE_HELPER="$helper" bash "$link/source/relink-plugin.sh"
rm -rf "$work/plugin" "$link"

cd "$work/build"
codesign --verify --strict NativeAdrenoMetal
shasum -a 256 NativeAdrenoMetal nam-gl-compiler libnative_metal_bridge.a > SHA256SUMS
cat SHA256SUMS
codesign -dvvv NativeAdrenoMetal 2>&1 | grep -E '^(CDHash|Signature)='
echo "installed lineage + ${#patches[@]} patches, $hunks hunks: $PWD/NativeAdrenoMetal"
