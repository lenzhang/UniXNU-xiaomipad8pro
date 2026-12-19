#!/bin/bash
# Build the libcdsprpc Darwin port (the NPU lane's S4): the dylib (src/remote_darwin.c + rpcmem_darwin.c +
# transport_ioconnect.c + the dspqueue port, src/dspqueue_darwin.c + dspqueue_rpc_stub.c, over the
# PianoFastrpc user client), the piano-fastrpc-hello CLI, the piano-fastrpc-dspqueue probe, and the host
# tests (tests/fastrpc_port_host.cpp: the fake user client, the remotectl wire byte-exact, the shell's
# mod_table rules over the calculator skel's own source, the calculator round trip, the mapped args, the
# buffer registrations and the session controls the queue needs, the error paths; tests/dspqueue_host.cpp:
# the queue against a fake DSP that answers its RPCs and plays the other end of the queue). Products in
# out/fastrpc/. Host-only: without the tablet the dylib still builds and the tests run against the fakes;
# the CLIs answer "driver is absent".
#   environment: CC/CXX (host compilers, default cc/c++)
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
F=$D/tooling/native/fastrpc
O=$D/out/fastrpc
mkdir -p "$O"
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}

echo "== libcdsprpc.dylib"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -dynamiclib -O2 \
    -I "$F/include" -I "$F/src" \
    -install_name @rpath/libcdsprpc.dylib \
    -o "$O/libcdsprpc.dylib" \
    "$F/src/remote_darwin.c" "$F/src/rpcmem_darwin.c" "$F/src/transport_ioconnect.c" \
    "$F/src/dspqueue_darwin.c" "$F/src/dspqueue_rpc_stub.c" \
    -framework IOKit -framework CoreFoundation

echo "== piano-fastrpc-hello"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 \
    -I "$F/include" \
    -o "$O/piano-fastrpc-hello" "$D/tooling/native/piano-fastrpc-hello/piano-fastrpc-hello.c" \
    -L "$O" -lcdsprpc -rpath @loader_path -framework IOKit

echo "== piano-fastrpc-dspqueue"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 \
    -I "$F/include" -I "$F/llama-shim/htp_iface" -I "$D/tooling/native/piano-fastrpc-hello" \
    -o "$O/piano-fastrpc-dspqueue" "$D/tooling/native/piano-fastrpc-dspqueue/piano-fastrpc-dspqueue.c" \
    "$F/llama-shim/htp_iface/htp_iface_stub.c" \
    -L "$O" -lcdsprpc -rpath @loader_path -framework IOKit

echo "== host tests"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/remote_darwin.c" -o "$O/remote_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/rpcmem_darwin.c" -o "$O/rpcmem_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/transport_ioconnect.c" -o "$O/transport_ioconnect.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/src" -c "$F/src/dspqueue_darwin.c" -o "$O/dspqueue_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/src" -c "$F/src/dspqueue_rpc_stub.c" -o "$O/dspqueue_rpc_stub.o"
# The DSP calculator skel's source, built for the host: the fake shell calls it like the CDSP shell does.
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -c "$F/tests/calculator_skel.c" -o "$O/calculator_skel_host.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/llama-shim/htp_iface" -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$O/htp_iface_stub_host.o"
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror -O2 \
    -I "$F/include" -I "$F/src" "$F/tests/fastrpc_port_host.cpp" "$F/tests/dspqueue_host.cpp" \
    "$O/remote_darwin.o" "$O/rpcmem_darwin.o" "$O/transport_ioconnect.o" \
    "$O/dspqueue_darwin.o" "$O/dspqueue_rpc_stub.o" \
    "$O/calculator_skel_host.o" "$O/htp_iface_stub_host.o" \
    -o "$O/fastrpc_port_host" -framework IOKit -framework CoreFoundation
"$O/fastrpc_port_host"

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
