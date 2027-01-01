#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the libcdsprpc Darwin port (the NPU lane's S4): the dylib (src/remote_darwin.c + rpcmem_darwin.c +
# transport_ioconnect.c + the dspqueue port, src/dspqueue_darwin.c + dspqueue_rpc_stub.c, over the
# PianoFastrpc user client), the piano-fastrpc-hello CLI, the piano-fastrpc-dspqueue probe, and the host
# tests (tests/fastrpc_port_host.cpp + tests/dspqueue_host.cpp, and tests/rpcmem_free_host.c).
#
# Usage:
#   build-fastrpc.sh                             build dylib + CLIs + host tests in out/fastrpc/
#   build-fastrpc.sh OUT_FILE dylib|hello|dspqueue
#                                                build one deterministic arm64 Mach-O product for stage.py
#   environment: CC/CXX (host compilers for default mode, default cc/c++)
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
F=$D/tooling/native/fastrpc
P=$D/package/PianoFastrpc

build_dylib() {
    local cc_cmd=("$@")
    local out=${cc_cmd[${#cc_cmd[@]}-1]}
    unset 'cc_cmd[${#cc_cmd[@]}-1]'
    "${cc_cmd[@]}" -std=c11 -Wall -Wextra -Werror -dynamiclib -O2 \
        -I "$F/include" -I "$F/src" -I "$P" \
        -install_name @rpath/libcdsprpc.dylib \
        -o "$out" \
        "$F/src/remote_darwin.c" "$F/src/rpcmem_darwin.c" "$F/src/transport_ioconnect.c" \
        "$F/src/dspqueue_darwin.c" "$F/src/dspqueue_rpc_stub.c" "$F/src/import_darwin.c" \
        -framework IOKit -framework CoreFoundation
}

build_hello() {
    local libdir=$1 out=$2; shift 2
    "$@" -std=c11 -Wall -Wextra -Werror -O2 \
        -I "$F/include" \
        -o "$out" "$D/tooling/native/piano-fastrpc-hello/piano-fastrpc-hello.c" \
        -L "$libdir" -lcdsprpc -rpath @loader_path -rpath /usr/local/lib -framework IOKit
}

build_dspqueue() {
    local libdir=$1 out=$2; shift 2
    "$@" -std=c11 -Wall -Wextra -Werror -O2 \
        -I "$F/include" -I "$F/llama-shim/htp_iface" -I "$D/tooling/native/piano-fastrpc-hello" \
        -o "$out" "$D/tooling/native/piano-fastrpc-dspqueue/piano-fastrpc-dspqueue.c" \
        "$F/llama-shim/htp_iface/htp_iface_stub.c" \
        -L "$libdir" -lcdsprpc -rpath @loader_path -rpath /usr/local/lib -framework IOKit
}

if [ "$#" -ge 1 ]; then
    out=${1:?usage: build-fastrpc.sh [OUT_FILE dylib|hello|dspqueue]}
    what=${2:-dylib}
    case $out in /*) ;; *) out="$PWD/$out" ;; esac
    mkdir -p "$(dirname "$out")"
    stage_cc=(xcrun clang -arch arm64 -mmacosx-version-min=14.0)
    case $what in
        dylib)
            build_dylib "${stage_cc[@]}" "$out"
            codesign -s - -f "$out" 2>/dev/null
            ;;
        hello|dspqueue)
            tmp=$(mktemp -d)
            trap 'rm -rf "$tmp"' EXIT
            build_dylib "${stage_cc[@]}" "$tmp/libcdsprpc.dylib"
            "build_$what" "$tmp" "$out" "${stage_cc[@]}"
            codesign -s - -f "$out" 2>/dev/null
            ;;
        *)
            echo "build-fastrpc.sh: unknown target $what (expected dylib, hello or dspqueue)" >&2
            exit 2
            ;;
    esac
    exit 0
fi

O=$D/out/fastrpc
mkdir -p "$O"
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}

echo "== libcdsprpc.dylib"
build_dylib "$CC_BIN" "$O/libcdsprpc.dylib"
ln -sfn libcdsprpc.dylib "$O/libcdsprpc.so"

echo "== piano-fastrpc-hello"
build_hello "$O" "$O/piano-fastrpc-hello" "$CC_BIN"

echo "== piano-fastrpc-dspqueue"
build_dspqueue "$O" "$O/piano-fastrpc-dspqueue" "$CC_BIN"

echo "== host tests"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$P" -c "$F/src/remote_darwin.c" -o "$O/remote_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$P" -c "$F/src/rpcmem_darwin.c" -o "$O/rpcmem_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$P" -c "$F/src/transport_ioconnect.c" -o "$O/transport_ioconnect.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/src" -I "$P" -c "$F/src/dspqueue_darwin.c" -o "$O/dspqueue_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/src" -I "$P" -c "$F/src/dspqueue_rpc_stub.c" -o "$O/dspqueue_rpc_stub.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/src" -I "$P" -c "$F/src/import_darwin.c" -o "$O/import_darwin.o"
# The DSP calculator skel's source, built for the host: the fake shell calls it like the CDSP shell does.
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -c "$F/tests/calculator_skel.c" -o "$O/calculator_skel_host.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/llama-shim/htp_iface" -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$O/htp_iface_stub_host.o"
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror -O2 \
    -I "$F/include" -I "$F/src" -I "$P" "$F/tests/fastrpc_port_host.cpp" "$F/tests/dspqueue_host.cpp" \
    "$O/remote_darwin.o" "$O/rpcmem_darwin.o" "$O/transport_ioconnect.o" \
    "$O/dspqueue_darwin.o" "$O/dspqueue_rpc_stub.o" "$O/import_darwin.o" \
    "$O/calculator_skel_host.o" "$O/htp_iface_stub_host.o" \
    -o "$O/fastrpc_port_host" -framework IOKit -framework CoreFoundation
"$O/fastrpc_port_host"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$P" "$F/tests/rpcmem_free_host.c" \
    -o "$O/rpcmem_free_host" -framework IOKit -framework CoreFoundation
"$O/rpcmem_free_host"

echo "== the CLIs without the driver (expected: 'driver is absent', exit 2)"
set +e
"$O/piano-fastrpc-hello"
rc=$?
"$O/piano-fastrpc-dspqueue"
rc2=$?
set -e
if [ "$rc" != "2" ] || [ "$rc2" != "2" ]; then
    echo "Error: a CLI's no-driver path answered hello rc=$rc dspqueue rc=$rc2, expected 2 and 2" >&2
    exit 1
fi

echo "fastrpc build: dylib + CLIs + tests green in $O"
