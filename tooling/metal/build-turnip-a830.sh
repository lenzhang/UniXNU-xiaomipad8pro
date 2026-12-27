#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the native arm64e Metal bundle and Turnip driver. See tooling/metal/UPSTREAM.
# --check-inputs verifies the standalone inputs without building or creating output.
# --icd-only builds the same driver for pairing with either frontend series.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/probe.sh"
. "$D/tooling/pipeline/ccache.sh"
P=$D/tooling/metal/turnip-a830
O=${TURNIP_BUILD_DIR:-$D/out/turnip-a830}
MODE=${1:-}
case $#:$MODE in
  0:|1:--check-inputs|1:--icd-only) ;;
  *) echo 'usage: build-turnip-a830.sh [--check-inputs | --icd-only]' >&2; exit 2 ;;
esac
ICD_ARCH=${TURNIP_ICD_ARCH:-arm64e}
case $ICD_ARCH:$MODE in
  arm64e:*|arm64:--icd-only) ;;
  *) echo 'TURNIP_ICD_ARCH must be arm64e or arm64 (ICD-only)' >&2; exit 2 ;;
esac

# TURNIP_TREE is shorthand for the three independent source paths.
SRC=${TURNIP_MESA_DIR:-${TURNIP_TREE:+$TURNIP_TREE/.cache/mesa-work}}
U=${TURNIP_FRONTEND_DIR:-${TURNIP_TREE:+$TURNIP_TREE/drivers/AdrenoMetal}}
BIND=${TURNIP_BIND_HELPER:-${TURNIP_TREE:+$TURNIP_TREE/scripts/macho-weak-self-binds.py}}
: "${SRC:?set TURNIP_MESA_DIR or TURNIP_TREE}" "${BIND:?set TURNIP_BIND_HELPER or TURNIP_TREE}"
ABI_PIN=579e8dd84644fcb6ef959c5dbd811fbfafc6a3fec1379a4001768775d69a39d0
BRIDGE_PIN=86511c20ad8fb46dda210d80779e2f0fdd6c11ae8118108ff8bb7a6395532bfe
MESA_PIN=72651a5e60ee3c5451b725c30b661cbfd24fe86dd16cbb478ace837262ea304d
FRONTEND_PIN=8a4ba45165a4899dac857d22336ce85cd42717145867116792fb7b4dcf08c718
BIND_PIN=082c17fcf1e6fab29c42383050eb456f891fada0beedd2a945b94400775abdbb

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
require_digest() {
  if [ "$1" != "$2" ]; then
    echo "$3 SHA-256 mismatch: expected $2, got $1" >&2
    exit 1
  fi
}
[ -f "$SRC/meson.build" ] || { echo "no Mesa meson.build under TURNIP_MESA_DIR" >&2; exit 1; }
SRC=$(cd "$SRC" && pwd -P)
BIND=$(cd "$(dirname "$BIND")" && pwd -P)/$(basename "$BIND")
BIND_ID=$(sha "$BIND")
require_digest "$BIND_ID" "${TURNIP_BIND_HELPER_SHA256:-$BIND_PIN}" TURNIP_BIND_HELPER
MESA_DIGEST=$(python3 -B "$D/tooling/kernel/build-kernel.py" --hash-tree "$SRC")
require_digest "$MESA_DIGEST" "${TURNIP_MESA_DIR_SHA256:-$MESA_PIN}" TURNIP_MESA_DIR
if [ "$MODE" = --icd-only ]; then
  U=''
else
  : "${U:?set TURNIP_FRONTEND_DIR or TURNIP_TREE}" "${PIANO_METAL_BRIDGE:?set PIANO_METAL_BRIDGE to the arm64e bridge archive}"
  [ -f "$U/NativeBridgeMetalFrontend.mm" ] || { echo "no frontend source under TURNIP_FRONTEND_DIR" >&2; exit 1; }
  U=$(cd "$U" && pwd -P)
  BRIDGE=$(cd "$(dirname "$PIANO_METAL_BRIDGE")" && pwd -P)/$(basename "$PIANO_METAL_BRIDGE")
  BRIDGE_ID=$(sha "$BRIDGE")
  require_digest "$BRIDGE_ID" "${PIANO_METAL_BRIDGE_SHA256:-$BRIDGE_PIN}" PIANO_METAL_BRIDGE
  FRONTEND_ID=$(python3 -B "$D/tooling/kernel/build-kernel.py" --hash-tree "$U")
  require_digest "$FRONTEND_ID" "${TURNIP_FRONTEND_DIR_SHA256:-$FRONTEND_PIN}" TURNIP_FRONTEND_DIR
fi
ABI=$D/package/PianoA830/adreno830/NativeAdrenoABI.h
abi_version() {   # the kernel interface's version: NativeAdrenoAbiVersion in a header is its one definition
  python3 "$D/tooling/k27/plugin-name.py" --header "$1" --abi
}
CHECKOUT_VERSION=   # empty only without a checkout header: an override is then the one version there is
if [ -f "$ABI" ]; then probe_output CHECKOUT_VERSION "ABI version this checkout's kernel speaks" abi_version "$ABI"; fi
ABI_OVERRIDE=${PIANO_A830_ABI:-}
if [ ! -f "$ABI" ]; then
  ABI_OVERRIDE=${ABI_OVERRIDE:-${ADRENO830_TREE:+$ADRENO830_TREE/NativeAdrenoABI.h}}
fi
if [ -n "$ABI_OVERRIDE" ]; then
  ABI=$ABI_OVERRIDE
  require_digest "$(sha "$ABI")" "${PIANO_A830_ABI_SHA256:-$ABI_PIN}" PIANO_A830_ABI
fi
probe_output ABI_VERSION "ABI version of the Metal bundle" abi_version "$ABI"
[ "$ABI_VERSION" = "${CHECKOUT_VERSION:-$ABI_VERSION}" ] || {
  echo "$ABI is ABI version $ABI_VERSION, this checkout's kernel speaks $CHECKOUT_VERSION" >&2; exit 1; }
BUNDLE_NAME=$(python3 "$D/tooling/k27/plugin-name.py" --header "$ABI" --bundle)
if [ "$MODE" = --check-inputs ]; then echo 'Metal inputs verified'; exit 0; fi

# Source and build directories must be disjoint before rsync stages Mesa.
python3 -B - "$O" "$SRC" ${U:+"$U"} <<'PYTHON'
from pathlib import Path
import sys
out, *sources = [Path(path).resolve() for path in sys.argv[1:]]
if any(out.is_relative_to(source) or source.is_relative_to(out) for source in sources):
    sys.exit('TURNIP_BUILD_DIR must be disjoint from the verified source directories')
PYTHON
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
SDK=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p "$O/abi" "$O/plugin"
O=$(cd "$O" && pwd -P)

put() {   # put SRC DEST: copy only when different, so an unchanged input keeps its time and nothing rebuilds
  cmp -s "$1" "$2" || cp "$1" "$2"
}
stale() {   # stale OUT IN...: OUT is missing or older than one of IN
  local out=$1; shift
  [ -e "$out" ] || return 0
  for i in "$@"; do [ "$i" -nt "$out" ] && return 0; done
  return 1
}
apply_patch_file() {
  local input=$1; shift
  LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null "$@" < "$input" || {
    echo "patch did not apply: $(basename "$input")" >&2
    return 1
  }
}

# 1. Stage the native ABI, compatibility definitions and the dormant virtgpu ABI.
put "$ABI" "$O/abi/NativeAdrenoABI.kernel.h"
put "$P/NativeAdrenoABICompat.h" "$O/abi/NativeAdrenoABICompat.h"
put "$P/DroidVMVirtgpuABI.h" "$O/abi/DroidVMVirtgpuABI.h"
put "$P/frontend/NativeAdrenoDirectShared.h" "$O/abi/NativeAdrenoDirectShared.h"
{ echo "/* Generated by tooling/metal/build-turnip-a830.sh from the kernel ABI and compatibility definitions. */"
  echo '#include "NativeAdrenoABI.kernel.h"'
  probe_match "OwnedCoherent in the ABI header" grep -q NativeAdrenoParamsOwnedCoherent "$ABI" || echo '#include "NativeAdrenoABICompat.h"'
  # Keep the legacy private tag name for source compatibility with the staged Mesa series.
  probe_match "GpuPrivate in the ABI header" grep -q NativeAdrenoParamsGpuPrivate "$ABI" || echo 'enum { NativeAdrenoParamsGpuPrivate = 4, NativeAdrenoBoAllocGpuPrivate = 4 };'
} > "$O/abi/NativeAdrenoABI.h.new"
put "$O/abi/NativeAdrenoABI.h.new" "$O/abi/NativeAdrenoABI.h"
rm -f "$O/abi/NativeAdrenoABI.h.new"

# 2. Restore the verified Mesa source before applying the local patch series.
# The series is 0001-0019, then 0021 (device-generated commands on Darwin A830, DGC stays default off: TU_DARWIN_DGC=0),
# 0022 (the device teardown frees the GPU VA holes with their tree links gone), 0023 (a pipeline command stream whose
# device is NULL refuses to grow), 0024 (native ABI v3 purgeable BOs), 0025 (GMEM autotuning), 0026 (WAIT_ANY fence
# watching), 0027 (asynchronous BO-cache reclaim), 0028 (native VM readiness and BO retirement), and 0029
# (progressive sub-stream BO sizing), followed by 0030 (resident BO reuse) 0031 (CS reserve retirement), 0032 (Direct Metal session),
# 0033 (WindowServer prefers sysmem), 0034 (the per-surface fence's write manifest, Method 19),
# 0035 (A830 degenerate-primitive rasterization), 0036 (the kernel's page of completed fences), 0037 (small BOs at the top of the
# GPU window, no command buffer across a multiple of 4 GiB), 0038 (the BO cache's budget by what the connection is), 0039 (where a
# command buffer begins and that the CP may leave its buffers, for the kernel's four rings) and 0040 (the CP can leave a dispatch
# behind a barrier).
# 0020 (the CB continuation) stays out. The glob applies them in
# numeric order; a missing or duplicate number is a staged-series mistake, so check both before applying.
PATCHES=("$P"/mesa/*.patch)
[[ ${#PATCHES[@]} -eq 39 ]] || { echo "expected 39 Mesa patches under $P/mesa, got ${#PATCHES[@]}" >&2; exit 1; }
PATCH_NUMBERS=
for p in "${PATCHES[@]}"; do
  number=${p##*/}; number=${number%%-*}
  case " $PATCH_NUMBERS " in
    *" $number "*) echo "duplicate Mesa patch number: $number" >&2; exit 1 ;;
  esac
  PATCH_NUMBERS="$PATCH_NUMBERS $number"
done
MESA_ID=$( { echo "$MESA_DIGEST"; cat "${PATCHES[@]}"; } | shasum -a 256 | cut -d' ' -f1)
if [ "$(cat "$O/mesa.stamp" 2>/dev/null)" != "$MESA_ID" ] || [ "$0" -nt "$O/mesa.stamp" ]; then
  rm -f "$O/mesa.stamp"
  rsync -a --checksum --delete --exclude .git "$SRC/" "$O/mesa/"
  for p in "${PATCHES[@]}"; do apply_patch_file "$p" -p1 -d "$O/mesa"; done
  echo "$MESA_ID" > "$O/mesa.stamp"
  echo "mesa: $SRC + ${#PATCHES[@]} patch(es) -> $O/mesa"
fi

# 3. Meson in a venv of the VM build's versions (its configure log: meson 1.12.1; mako 1.4.3, PyYAML 6.0.3, packaging 26.3).
if [ ! -x "$O/venv/bin/meson" ]; then
  "${PYTHON315:-/opt/homebrew/opt/python@3.15/bin/python3.15}" -m venv "$O/venv"
  "$O/venv/bin/pip" install -q --disable-pip-version-check meson==1.12.1 mako==1.4.3 PyYAML==6.0.3 packaging==26.3
fi

# 4. Turnip, with the VM's cross file and options (UniXNU-turnip build-turnip-macos-piano.py) but this ABI directory.
tool() { xcrun --sdk macosx --find "$1"; }
FLAGS="['-target', '$ICD_ARCH-apple-macos14.0', '-isysroot', '$SDK', '-fstack-protector-strong']"
LINK_FLAGS=$FLAGS
if [ "$ICD_ARCH" = arm64 ]; then
  # The same weak lookup rewrite consumes the chained import table for both subtypes.
  LINK_FLAGS="${FLAGS%]}, '-Wl,-fixup_chains']"
fi
c_bin="'$(tool clang)'"; cpp_bin="'$(tool clang++)'"
if [ -n "$piano_ccache" ]; then
  c_bin="['$piano_ccache', '$(tool clang)']"; cpp_bin="['$piano_ccache', '$(tool clang++)']"
fi
{ printf "[binaries]\nc = %s\ncpp = %s\nobjc = %s\nar = '%s'\nstrip = '%s'\npkg-config = '/usr/bin/false'\n" \
    "$c_bin" "$cpp_bin" "$c_bin" "$(tool ar)" "$(tool strip)"
  printf "[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n"
  printf "[properties]\nneeds_exe_wrapper = true\n[built-in options]\n"
  for k in c_args cpp_args objc_args; do echo "$k = $FLAGS"; done
  for k in c_link_args cpp_link_args objc_link_args; do echo "$k = $LINK_FLAGS"; done
} > "$O/cross.ini.new"
put "$O/cross.ini.new" "$O/cross.ini"; rm -f "$O/cross.ini.new"
# The on-disk shader cache (Mesa's disk_cache, the ir3 object cache) is compiled in: shader-cache=enabled. Turnip keys it on the build id
# it reports in its pipeline-cache UUID, so the id must change whenever the compiler can: it is the hash of the verified Mesa tree with
# the whole patch series (MESA_ID), the ABI headers it is built against, the architecture and every option but the checkout-dependent
# abi directory. The first 40 hex digits, as the 20 bytes Mesa's override takes. A static id (the VM build's forty '1') would serve ir3
# objects of an older compiler after any Mesa change. The ir3 directory itself is chosen at run time, by the NAM frontend before the
# first device open (tooling/metal/turnip-a830/frontend/ShaderCacheEnv.h): MESA_SHADER_CACHE_DIR where the process may write,
# MESA_SHADER_CACHE_DISABLE=true where it may not, never $HOME/.cache.
OPTS_COMMON=(-Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=darwin
      -Dplatforms=macos -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled
      -Dgles2=disabled -Dllvm=disabled -Dshared-glapi=disabled -Dxmlconfig=disabled -Dshader-cache=enabled
      -Dtools= -Dbuild-tests=false -Dvideo-codecs= -Dvulkan-layers= -Dlibunwind=disabled -Dlmsensors=disabled
      -Dvalgrind=disabled -Dexpat=disabled -Dzstd=disabled -Dbuildtype=release -Db_ndebug=true
      "-Dtu-builtin-source-id=$(printf '0%.0s' {1..64})" -Dtu-builtin-pack-header=)
BUILD_ID=$( { echo "$MESA_ID"; echo "$ICD_ARCH"; printf '%s\n' "${OPTS_COMMON[@]}"
              cat "$ABI" "$P/NativeAdrenoABICompat.h" "$P/DroidVMVirtgpuABI.h" "$P/frontend/NativeAdrenoDirectShared.h"; } | shasum -a 256 | cut -c1-40)
OPTS=("${OPTS_COMMON[@]}" "-Dtu-darwin-abi-dir=$O/abi" "-Dtu-build-id=$BUILD_ID")
for v in $(compgen -e); do   # bash's own list of the environment: a failed env or grep would leave them all set
  case $v in IR3_*|FD_MESA_*|NIR_*|MESA_SHADER_*|TU_*) unset "$v" ;; esac
done
export PATH="/opt/homebrew/opt/bison/bin:$O/venv/bin:/opt/homebrew/bin:$PATH" CC=$(tool clang) CXX=$(tool clang++) CFLAGS= CXXFLAGS= CPPFLAGS= LDFLAGS=
# Mesa's Python generators iterate sets in places: a fixed hash seed makes two cold builds byte for byte the same (the staged seed's
# identity, and data-persist=2's store with it, then survives a rebuild).
export PYTHONHASHSEED=0
OPTS_ID=$(printf '%s\n' "${OPTS[@]}" | shasum -a 256 | cut -c1-16)
# The build directory must be meson's for this checkout's $O/mesa and $O/build. Mesa's vk_error/mesa_log macros embed __FILE__, the
# source path as the compile command names it, relative to the build directory: ../mesa/src/... (src/... for generated files), the
# same from every checkout. A build directory copied from another checkout (cp -R of out/turnip-a830, as on 2026-11-12) keeps that
# checkout's source directory in its coredata; `meson configure` below (the abi-dir option names this checkout) then regenerates it
# against the other tree, every command names the sources as ../../../../../../out/turnip-a830/mesa/..., and the longer strings make
# another libvulkan_freedreno.dylib: another CDHash, another staged seed. Such a directory is set up again here.
if [ -f "$O/build/build.ninja" ] && ! python3 - "$O/build/meson-info/meson-info.json" "$O/mesa" "$O/build" <<'EOF'
import json, os, sys
info, source, build = sys.argv[1:]
try:
    d = json.load(open(info))['directories']
except (OSError, ValueError, KeyError):
    sys.exit(1)
sys.exit(0 if os.path.realpath(d['source']) == os.path.realpath(source) and os.path.realpath(d['build']) == os.path.realpath(build) else 1)
EOF
then
  echo "mesa: $O/build was configured for another source or build directory (copied from another checkout?): set up again"
  rm -rf "$O/build" "$O/options.stamp"
fi
if [ ! -f "$O/build/build.ninja" ]; then
  meson setup "$O/build" "$O/mesa" --wrap-mode=nodownload --cross-file "$O/cross.ini" "${OPTS[@]}" > "$O/configure.log" 2>&1 \
    || { tail -20 "$O/configure.log" >&2; exit 1; }
  echo "$OPTS_ID" > "$O/options.stamp"
elif [ "$(cat "$O/options.stamp" 2>/dev/null)" != "$OPTS_ID" ]; then
  meson configure "$O/build" "${OPTS[@]}" > "$O/configure.log" 2>&1 || { tail -20 "$O/configure.log" >&2; exit 1; }
  echo "$OPTS_ID" > "$O/options.stamp"
fi
ninja -C "$O/build" -j"${JOBS:-$(sysctl -n hw.ncpu)}" > "$O/build.log" 2>&1 \
  || { grep -E 'error:|FAILED' "$O/build.log" | head -40 >&2; exit 1; }
LIB=$O/build/src/freedreno/vulkan/libvulkan_freedreno.dylib
TURNIP=$O/libvulkan_freedreno.dylib
if stale "$TURNIP" "$LIB" "$0" || [ "$(cat "$O/bind.src" 2>/dev/null)" != "$BIND_ID" ]; then
  cp "$LIB" "$TURNIP.new"
  python3 "$BIND" "$TURNIP.new"
  # The weak-bind rewrite voids the linker's signature: XNU rejected the stale page in WindowServer in the VM. Ad hoc again.
  codesign -f -s - "$TURNIP.new" 2> /dev/null
  codesign -v "$TURNIP.new"
  mv "$TURNIP.new" "$TURNIP"
  printf '%s\n' "$BIND_ID" > "$O/bind.src"
fi

# The ICD's input record (tooling/metal/turnip_icd_key.py): every repository file this ICD compiles or follows (the headers staged
# into $O/abi above, NativeAdrenoDirectShared.h among them: Mesa 0032 reserves the Direct partition on its say; the Mesa patches; this
# script) and the verified external inputs. A release producer stages it beside its bundles as turnip-icd.inputs.json, and the
# release stager refuses an ICD whose record names other inputs than the release tree: a header change rebuilds the ICD.
python3 -B "$D/tooling/metal/turnip_icd_key.py" write "$TURNIP.inputs.json" --repo "$D" --abi "$ABI" \
  --mesa-digest "$MESA_DIGEST" --bind-digest "$BIND_ID" --arch "$ICD_ARCH" --icd "$TURNIP"

if [ "$MODE" = --icd-only ]; then
  python3 "$D/tooling/metal/check-bundle-paths.py" "$TURNIP" --checkout "$D" --checkout "$SRC" --checkout "$O"
  printf '%s\n' "$TURNIP"
  exit 0
fi

# 5. The plugin, as the VM's build-metal-plugin-piano.sh makes it: its plugin and patched frontend over the prebuilt bridge, then this
#    repository's frontend patches (tooling/metal/turnip-a830/frontend/*.patch, applied in order after piano-frontend-patch.py).
#    With frontend patches or the abort reporter the objects are compiled without objc_msgSend selector stubs (-fno-objc-msgsend-selector-stubs): ld 27106.1
#    (ld-1267) lays the linker-made __objc_stubs out in a different order from link to link (2 outcomes in 8 links of the same
#    objects, -reproducible or not), and without them ten links in a row were byte for byte the same. The calls are the classic
#    objc_msgSend ones.
FRONTEND_PATCHES=()
for p in "$P"/frontend/*.patch; do [ -f "$p" ] && FRONTEND_PATCHES+=("$p"); done
CXX=(xcrun clang++ -target arm64e-apple-macos14.0 -isysroot "$SDK" -fobjc-arc -O2 -std=c++17 -Wno-deprecated-declarations -c
     -x objective-c++ -I "$U" -I "$P/frontend" "-ffile-prefix-map=$O/plugin=." "-ffile-prefix-map=$P=." "-ffile-prefix-map=$U=.")
if [ -n "$piano_ccache" ]; then CXX=("$piano_ccache" "${CXX[@]}"); fi
if [ ${#FRONTEND_PATCHES[@]} -gt 0 ] || [ -f "$P/abort_reporter.mm" ]; then CXX+=(-fno-objc-msgsend-selector-stubs); fi
# A change of the compile flags recompiles both objects.
printf '%s\n' "$FRONTEND_ID" "${CXX[@]}" > "$O/plugin/flags.new"
if ! cmp -s "$O/plugin/flags.new" "$O/plugin/flags"; then rm -f "$O/plugin/plugin.o" "$O/plugin/frontend.o" "$O/plugin/reporter.o"; mv "$O/plugin/flags.new" "$O/plugin/flags"
else rm -f "$O/plugin/flags.new"; fi
# The repo-owned plugin source, or, with tooling/metal/turnip-a830/plugin/*.patch (in order; plugin 0012: a
# client with no writable cache directory opens without the disk cache), a patched copy at out/turnip-a830/plugin/plugin.mm. The
# effective source's hash is kept (plugin/plugin.src): a change of it, also back to the unpatched overlay, recompiles plugin.o.
PLUGIN_SRC=$P/plugin/NativeAdrenoMetalPlugin.mm
PLUGIN_PATCHES=()
for p in "$P"/plugin/*.patch; do [ -f "$p" ] && PLUGIN_PATCHES+=("$p"); done
if [ ${#PLUGIN_PATCHES[@]} -gt 0 ]; then
  cp "$PLUGIN_SRC" "$O/plugin/plugin.mm.new"
  for p in "${PLUGIN_PATCHES[@]}"; do
    apply_patch_file "$p" "$O/plugin/plugin.mm.new"
  done
  put "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm"; rm -f "$O/plugin/plugin.mm.new"
  PLUGIN_SRC=$O/plugin/plugin.mm
else
  rm -f "$O/plugin/plugin.mm"
fi
echo "$(sha "$PLUGIN_SRC") ${#PLUGIN_PATCHES[@]}" > "$O/plugin/plugin.src.new"
if ! cmp -s "$O/plugin/plugin.src.new" "$O/plugin/plugin.src"; then rm -f "$O/plugin/plugin.o"; mv "$O/plugin/plugin.src.new" "$O/plugin/plugin.src"
else rm -f "$O/plugin/plugin.src.new"; fi
if stale "$O/plugin/plugin.o" "$PLUGIN_SRC" "$U/NativeBridgeMetalFrontend.h"; then
  "${CXX[@]}" "$PLUGIN_SRC" -o "$O/plugin/plugin.o"
fi
if [ ${#PLUGIN_PATCHES[@]} -gt 0 ]; then echo "plugin: $P/plugin/NativeAdrenoMetalPlugin.mm + ${#PLUGIN_PATCHES[@]} patch(es) -> $PLUGIN_SRC"; fi
python3 "$P/frontend/piano-frontend-patch.py" "$U/NativeBridgeMetalFrontend.mm" "$O/plugin/frontend.mm.new" 2> "$O/plugin/frontend-patch.log"
for p in ${FRONTEND_PATCHES[@]+"${FRONTEND_PATCHES[@]}"}; do
  apply_patch_file "$p" "$O/plugin/frontend.mm.new"
done
put "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm"; rm -f "$O/plugin/frontend.mm.new"
if stale "$O/plugin/frontend.o" "$O/plugin/frontend.mm" "$U/NativeBridgeMetalFrontend.h" "$U/bridge/NativeMetalObjects.h" "$P/frontend/SurfaceResidency.h" "$P/frontend/AirSignature.h"; then
  "${CXX[@]}" "$O/plugin/frontend.mm" -o "$O/plugin/frontend.o"
fi
# The abort reporter (tooling/metal/turnip-a830/abort_reporter.mm, ours: NativeSoftMetal's in the desktop's Metal clients) as a third
# object, when present; with it the plugin is always linked here.
EXTRA_OBJECTS=()
if [ -f "$P/abort_reporter.mm" ]; then
  if stale "$O/plugin/reporter.o" "$P/abort_reporter.mm"; then "${CXX[@]}" "$P/abort_reporter.mm" -o "$O/plugin/reporter.o"; fi
  EXTRA_OBJECTS=("$O/plugin/reporter.o")
else
  rm -f "$O/plugin/reporter.o"
fi
EXE=$O/plugin/NativeAdrenoMetal
if stale "$EXE" "$0" "$O/plugin/plugin.o" "$O/plugin/frontend.o" "$BRIDGE" ${EXTRA_OBJECTS[@]+"${EXTRA_OBJECTS[@]}"} ||
     [ "$(cat "$O/plugin/bridge.src" 2>/dev/null)" != "$BRIDGE_ID" ] ||
     [ "${PIANO_A830_RELINK:-0}" = 1 ]; then
  # Strip the bridge archive's debug map, which records compiler-host source and archive paths.
  # Keep the last linked product intact until the new link succeeds.
  rm -f "$EXE.new"
  xcrun ld -arch arm64e -platform_version macos 14.0 27.2 -syslibroot "$SDK" -F "$D/package/NativeSoftMetal/frameworks" \
    -bundle -dead_strip -S -o "$EXE.new" "$O/plugin/plugin.o" "$O/plugin/frontend.o" ${EXTRA_OBJECTS[@]+"${EXTRA_OBJECTS[@]}"} "$BRIDGE" \
    -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework IOGPU \
    -lobjc -lc++ -lSystem -liconv 2>&1 | { grep -v "was built for newer" || true; }
  mv "$EXE.new" "$EXE"
fi
printf '%s\n' "$BRIDGE_ID" > "$O/plugin/bridge.src"

# 6. Check the linked inputs before updating the deliverable. Rust file!() strings also need source path remapping at compile time.
if ! python3 "$D/tooling/metal/check-bundle-paths.py" "$EXE" "$TURNIP" --checkout "$D" --checkout "$SRC" --checkout "$U" --checkout "$O"; then
  echo "Metal bundle path check failed. For bridge source paths, set PIANO_METAL_BRIDGE to an archive built with Rust path remapping." >&2
  exit 1
fi
# 7. The bundle: what the VM's had (Contents/Info.plist, MacOS/NativeAdrenoMetal, MacOS/libvulkan_freedreno.dylib).
B=$O/$BUNDLE_NAME/Contents
mkdir -p "$B/MacOS"
put "$EXE" "$B/MacOS/NativeAdrenoMetal"
put "$TURNIP" "$B/MacOS/libvulkan_freedreno.dylib"
python3 - "$B/Info.plist" <<'EOF'
import plistlib, sys
data = plistlib.dumps(dict(
    CFBundleIdentifier='org.droidvm.NativeAdrenoMetal', CFBundleExecutable='NativeAdrenoMetal', CFBundlePackageType='BNDL',
    CFBundleVersion='1', CFBundleShortVersionString='1', NSPrincipalClass='NativeAdrenoMetalDevice',
    CFBundleSupportedPlatforms=['MacOSX'], LSMinimumSystemVersion='14.0'), fmt=plistlib.FMT_XML)
try:
    same = open(sys.argv[1], 'rb').read() == data
except FileNotFoundError:
    same = False
if not same:
    open(sys.argv[1], 'wb').write(data)
EOF
for f in NativeAdrenoMetal libvulkan_freedreno.dylib; do
  echo "$f: $(codesign -dv --verbose=4 "$B/MacOS/$f" 2>&1 | sed -n 's/^CDHash=//p' | head -1) $(lipo -archs "$B/MacOS/$f") $(stat -f %z "$B/MacOS/$f") bytes"
done
grep -h 'frontend edit skipped' "$O/plugin/frontend-patch.log" || true
echo "$O/$BUNDLE_NAME (Turnip on $(basename "$(dirname "$ABI")")/NativeAdrenoABI.h v$ABI_VERSION)"
