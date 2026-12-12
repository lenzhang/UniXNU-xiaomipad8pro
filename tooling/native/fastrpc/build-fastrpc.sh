#!/bin/bash
# Build the libcdsprpc Darwin port (the NPU lane's S4): the dylib (src/remote_darwin.c + rpcmem_darwin.c +
# transport_ioconnect.c over the PianoFastrpc user client), the piano-fastrpc-hello CLI, and the host tests
# (tests/fastrpc_port_host.cpp: the fake user client, the remotectl wire byte-exact, the shell's mod_table
# rules over the calculator skel's own source, the calculator round trip, the mapped args, the error
# paths). Products in out/fastrpc/. Host-only: without the tablet the dylib still builds and the tests run
# against the fake; the CLI answers "driver is absent".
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
    -I "$F/include" \
    -install_name @rpath/libcdsprpc.dylib \
    -o "$O/libcdsprpc.dylib" \
    "$F/src/remote_darwin.c" "$F/src/rpcmem_darwin.c" "$F/src/transport_ioconnect.c" "$F/src/dspqueue_stub.c" \
    -framework IOKit -framework CoreFoundation

echo "== piano-fastrpc-hello"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 \
    -I "$F/include" \
    -o "$O/piano-fastrpc-hello" "$D/tooling/native/piano-fastrpc-hello/piano-fastrpc-hello.c" \
    -L "$O" -lcdsprpc -rpath @loader_path -framework IOKit

echo "== host tests"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/remote_darwin.c" -o "$O/remote_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/rpcmem_darwin.c" -o "$O/rpcmem_darwin.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/transport_ioconnect.c" -o "$O/transport_ioconnect.o"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -c "$F/src/dspqueue_stub.c" -o "$O/dspqueue_stub.o"
# The DSP calculator skel's source, built for the host: the fake shell calls it like the CDSP shell does.
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 -c "$F/tests/calculator_skel.c" -o "$O/calculator_skel_host.o"
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror -O2 \
    -I "$F/include" "$F/tests/fastrpc_port_host.cpp" \
    "$O/remote_darwin.o" "$O/rpcmem_darwin.o" "$O/transport_ioconnect.o" "$O/dspqueue_stub.o" \
    "$O/calculator_skel_host.o" \
    -o "$O/fastrpc_port_host" -framework IOKit -framework CoreFoundation
"$O/fastrpc_port_host"

echo "== the CLI without the driver (expected: 'driver is absent', exit 2)"
set +e
"$O/piano-fastrpc-hello"
rc=$?
set -e
if [ "$rc" != "2" ]; then
    echo "Error: the CLI's no-driver path answered rc=$rc, expected 2" >&2
    exit 1
fi

echo "fastrpc build: dylib + CLI + tests green in $O"
