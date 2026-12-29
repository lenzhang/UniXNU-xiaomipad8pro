#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the neural-engine helper as it is installed: piano-aned-helper with its two children, piano-ane-dsp (the DSP's matrix
# and vector units, through the FastRPC port of tooling/native/fastrpc) and piano-ane-cpu (the system's own CPU runtime in a
# process without rights). arm64 macOS; all three belong in one folder. The DSP's side is ../dsp-skel/build-skel.sh.
# usage: build-anehelper.sh OUT_DIR [WHAT]
#   WHAT: installed (default) - the three programs; tools - ane_client_probe, ane_sweep and anegraph_run, for a tablet's tests;
#   helper, cpu, dsp - one of the three, OUT_DIR is then the file (tooling/userland/stage.py).
#   ANEHELPER_DEFINES: more compiler definitions (-DPIANO_ANE_TEST_OPTIONS: options, for a proof boot).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-anehelper.sh OUT_DIR [installed|tools|helper|cpu|dsp]}" what="${2:-installed}"
case $out in /*) ;; *) out="$PWD/$out" ;; esac
rpc=../../fastrpc
cd "$here"
# The cache's version stamp: a hash of every helper source and the skeleton's ABI header, so a new build's cache
# folder never shares entries with an older one (anecache.h).
version="$( { printf 'piano-ane-build 1\n'; for f in $(LC_ALL=C ls *.c *.h | LC_ALL=C sort); do printf '%s\0' "$f"; cat "$f"; done; cat ../dsp-skel/npu_skel_abi.h; } | shasum -a 256 | awk '{print $1}')"
flags=(-arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK "-DPIANO_ANE_BUILD_VERSION=\"$version\"" ${ANEHELPER_DEFINES:-})

helper() {
    xcrun clang "${flags[@]}" -I ../../../../package/PianoAne -o "$1" anehelper_main.c anegate.c anecore.c anestore.c aneworker.c anecpu.c anecut.c aneport.c \
        anereader.c anegraph_flat.c anegraph.c anemil.c anehwx.c anecache.c -framework CoreFoundation -framework IOKit -lcompression
}
cpu() { xcrun clang "${flags[@]}" -o "$1" anecpu_child.c -framework CoreFoundation -framework IOSurface; }
# The port is linked in: the child needs no library of ours beside it.
dsp() {
    xcrun clang "${flags[@]}" -I ../dsp-skel -I $rpc/include -I $rpc/src -I ../../../../package/PianoFastrpc -o "$1" anedsp_child.c anenpu.c aneprobe.c anegraph_cpu.c anegraph_flat.c anecache.c \
        $rpc/src/remote_darwin.c $rpc/src/rpcmem_darwin.c $rpc/src/transport_ioconnect.c -framework Accelerate -framework CoreFoundation -framework IOKit
}
sign() { codesign -s - -f "$@" 2>/dev/null; }

case $what in
helper|cpu|dsp) mkdir -p "$(dirname "$out")"; "$what" "$out"; sign "$out" ;;
installed)
    mkdir -p "$out"
    helper "$out/piano-aned-helper"; cpu "$out/piano-ane-cpu"; dsp "$out/piano-ane-dsp"
    sign "$out/piano-aned-helper" "$out/piano-ane-cpu" "$out/piano-ane-dsp"
    (cd "$out" && shasum -a 256 piano-aned-helper piano-ane-cpu piano-ane-dsp) ;;
tools)
    mkdir -p "$out"
    # The plain executor, for comparisons: the helper answers no request with it.
    xcrun clang "${flags[@]}" -o "$out/anegraph_run" tests/anegraph_run.c anegraph_cpu.c anegraph.c anemil.c anehwx.c anecache.c -framework Accelerate -framework CoreFoundation
    xcrun clang -arch arm64 -fobjc-arc -O1 -Wall -o "$out/ane_client_probe" tests/ane_client_probe.m -framework Foundation -framework IOSurface
    # The coverage sweep: every network, Vision request and Core ML request path, engine against the system's CPU runtime.
    xcrun clang -arch arm64 -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=26.0 -o "$out/ane_sweep" tests/ane_sweep.m \
        -framework Foundation -framework CoreML -framework Vision -framework CoreText -framework CoreGraphics -framework ImageIO -framework CoreVideo
    sign "$out/anegraph_run" "$out/ane_client_probe" "$out/ane_sweep"
    (cd "$out" && shasum -a 256 anegraph_run ane_client_probe ane_sweep) ;;
*) echo "build-anehelper: $what?" >&2; exit 2 ;;
esac
