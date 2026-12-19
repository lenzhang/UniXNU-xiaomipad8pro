#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# red-before.sh: the dspqueue step's "red before / green after" for every piece, reproducible from the tree.
#
# Each mutant puts ONE old behaviour back into a throw-away copy of the current sources and runs the CURRENT host
# tests on it: the tests must go red (a failed check, a crash or a hang counts; a build error does not, it is a
# broken mutant). The unmutated copy must stay green first. Nothing in the tree is touched; the copies live in a
# fresh mktemp directory that is left for the OS's tmp cleaner (this script deletes nothing).
#   usage: tests/red-before.sh            (about a minute; needs only the host compilers)
#   environment: CC/CXX (default cc/c++), KEEP=1 prints the work directory's name at the end
# Exit 0: the baseline is green and every mutant is red. Exit 1 otherwise (the first problem is named).
set -uo pipefail
D=$(cd "$(dirname "$0")/../../../.." && pwd)
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}
T=$(mktemp -d "${TMPDIR:-/tmp}/red-before.XXXXXX") || exit 1
bad=0

copy_port() {   # a copy of the port's include/src/tests under $1
    mkdir -p "$1" && cp -R "$D/tooling/native/fastrpc/include" "$D/tooling/native/fastrpc/src" "$D/tooling/native/fastrpc/tests" "$D/tooling/native/fastrpc/llama-shim" "$1/" &&
    mkdir -p "$1/../piano-fastrpc-hello" && cp "$D"/tooling/native/piano-fastrpc-hello/hello_module.h "$1/../piano-fastrpc-hello/"
}
copy_kext() {   # a copy of the kext's sources and its host test under $1
    mkdir -p "$1" && cp -R "$D/package/PianoFastrpc/." "$1/"
}
build_port() {  # $1: the port copy; builds $1/port_host (no -Werror: a mutant may leave an unused name)
    local F=$1 f
    for f in remote_darwin rpcmem_darwin transport_ioconnect dspqueue_darwin dspqueue_rpc_stub; do
        "$CC_BIN" -std=c11 -O1 -w -I "$F/include" -I "$F/src" -c "$F/src/$f.c" -o "$F/$f.o" || return 1
    done
    "$CC_BIN" -std=c11 -O1 -w -c "$F/tests/calculator_skel.c" -o "$F/calculator_skel_host.o" || return 1
    "$CC_BIN" -std=c11 -O1 -w -I "$F/include" -I "$F/llama-shim/htp_iface" -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$F/htp_iface_stub.o" || return 1
    "$CXX_BIN" -std=c++20 -O1 -w -I "$F/include" -I "$F/src" "$F/tests/fastrpc_port_host.cpp" "$F/tests/dspqueue_host.cpp" \
        "$F"/*.o -o "$F/port_host" -framework IOKit -framework CoreFoundation
}
build_kext() {  # $1: the kext copy; builds $1/kext_host
    local P=$1 f
    for f in Plan Wire Pool Files; do
        "$CC_BIN" -std=c11 -O1 -w -I "$P" -c "$P/PianoFastrpc$f.c" -o "$P/$f.o" || return 1
    done
    "$CC_BIN" -std=c11 -O1 -w -I "$P" -DPF_VFS_HOST_TEST -c "$P/PianoFastrpcVfs.c" -o "$P/Vfs.o" || return 1
    # -I .../tests: the suite includes the port's cdsprpc_darwin.h by a path relative to the tree's own tests dir
    "$CXX_BIN" -std=c++20 -O1 -w -I "$P" -I "$D/package/PianoSensors" -I "$D/package/PianoFastrpc/tests" "$P/tests/fastrpc_host.cpp" \
        "$P/Plan.o" "$P/Wire.o" "$P/Pool.o" "$P/Files.o" "$P/Vfs.o" -o "$P/kext_host"
}
# run a test binary: prints what went wrong; returns 0 green, 1 red
run_test() {    # $1: binary, $2: log
    timeout 180 "$1" > "$2" 2>&1
    local rc=$?
    if [ $rc -eq 0 ]; then return 0; fi
    if [ $rc -eq 124 ]; then echo "      (hung: killed after 180 s)"; fi
    if [ $rc -gt 128 ]; then echo "      (crashed: signal $((rc - 128)))"; fi
    grep -a "^FAIL" "$2" | head -3 | cut -c1-170 | sed 's/^/      /'
    local n; n=$(grep -ac "^FAIL" "$2"); [ "$n" -gt 3 ] && echo "      ... $n failed checks"
    return 1
}
# mutate FILE PERL-EXPRESSION: the file must change, or the mutant is broken
mutate() {
    cp "$1" "$1.orig" && perl -0pi -e "$2" "$1" && ! cmp -s "$1" "$1.orig"
}

echo "== baseline: the current sources, unmutated (must be green)"
copy_port "$T/port-base/fastrpc" && build_port "$T/port-base/fastrpc" || { echo "FAIL: the baseline port copy does not build"; exit 1; }
if run_test "$T/port-base/fastrpc/port_host" "$T/port-base.log"; then echo "   port tests green: $(tail -1 "$T/port-base.log")"; else echo "FAIL: the baseline port tests are red"; exit 1; fi
copy_kext "$T/kext-base" && build_kext "$T/kext-base" || { echo "FAIL: the baseline kext copy does not build"; exit 1; }
if run_test "$T/kext-base/kext_host" "$T/kext-base.log"; then echo "   kext tests green: $(tail -1 "$T/kext-base.log")"; else echo "FAIL: the baseline kext tests are red"; exit 1; fi

# name | kind | file (under the copy) | perl substitution | what the old code did   ('|' separates the fields)
mutants=(
"K1|kext|PianoFastrpcFiles.c|s/p64\(k->out\[0\]\.p \+ 8, span->dsp_vaddr\);/p64(k->out[0].p + 8, span->dsp_vaddr & 0xffffffffu);/|apps_mem.request_map64 answered the DSP's address truncated to 32 bits (D2's 0x80000606)"
"K2|kext|PianoFastrpcFiles.c|s/if \(k->method == 3\) return apps_mem_unmap64\(c, k\);/if (k->method == 3) return PF_OK;/|apps_mem.request_unmap64 was a no-op that leaked the pool span"
"K3|kext|PianoFastrpcWire.c|s/if \(structure_bytes != need \+ 8\) return 0;/return 0;/|the wait option on an invoke was not recognised"
"K4|kext|PianoFastrpcFiles.c|s/PfHeapMap \*span = ops->alloc\(c->fs.ctx, length, 1\);/PfHeapMap *span = NULL;/|reverse heap growth relied only on the handoff arena"
"K5|kext|PianoFastrpcFiles.c|s/if \(!pd_exited\) return;/return;/|PD exit did not return the reverse heap backing"
"K6|kext|PianoFastrpcUserClient.cpp|s/const bool remoteQuiesced = closeRemote\(\);/const bool remoteQuiesced = false;/|clientClose skipped remote queue and handle teardown"
"K7|kext|PianoFastrpcUser.h|s/if \(!handles\[i - 1\].dspqueue && k < cap\)/if (false)/|the importer still owned the queue when the kernel tried to destroy it"
"K8|kext|PianoFastrpcUser.h|s/len\[1\] >= 4 && !u32\(buf\[1\]\)/len[1] >= 4/|a DSP close error made the kernel forget a live handle"
"K9|kext|PianoFastrpc.cpp|s/const int sent = !closed && channelReady\(\)/const int sent = channelReady()/|a staged wait could be sent after its client began closing"
"K10|kext|PianoFastrpcWire.c|s/ && pf_get32\(data \+ 12\) == client_id//|an unsolicited exit for another PD could release this PD's heap"
"K11|kext|PianoFastrpcWire.c|s/PF_DSP_ATTRIBUTE_COUNT - 1;/PF_DSP_ATTRIBUTE_COUNT;/|the capability request advertised one extra DSP word"
"K12|kext|PianoFastrpcWire.c|s/attrs\[attribute_id\]/attrs[attribute_id + 1]/|the capability returned its neighbour's value"
"K13|kext|PianoFastrpc.cpp|s/wired = allocateDma\(size, range\);/wired = nullptr;/|user buffers could only use the handoff arena"
"K14|kext|PianoFastrpcPool.c|s/    if \(bytes > budget->limit - budget->used\) return 0;\n//|parallel DMA reservations could exceed the wired memory budget"
"K15|kext|PianoFastrpcPool.c|s/const uint64_t control = 4 \* PF_POOL_ALIGN;/const uint64_t control = 0;/|users could consume the pool needed by their unmap RPC"
"K16|kext|PianoFastrpc.cpp|s/if \(allocation\) returnDma\(allocation, backing.bytes\);/if (allocation) allocation->release();/|the last CPU mapping freed wired pages without returning their charge"
"K17|kext|PianoFastrpcUser.h|s/if \(h.started\) out\[k\+\+\] = \{STOP_HTP, h.handle, 0\};/if (false) out[k++] = {STOP_HTP, h.handle, 0};/|normal llama exit closed HTP before stopping its imported queue"
"K18|kext|PianoFastrpcUser.h|s/return sawQueue && !otherDma && !failures && !dropped;/return sawQueue \&\& !dropped;/|a failed or unknown teardown let mapped pages be reused"
"K19|kext|PianoFastrpc.cpp|s/const bool released = acknowledged .* gPdExitNotified;/const bool released = acknowledged;/|a confirmed DSP exit returned heap but leaked user DMA"
"K20|kext|PianoFastrpc.cpp|s/pf_uc_memunmap\(owner, handle, buffer.mapFdVa, &dspStatus\)/0/|client close did not explicitly unmap the fd registration"
"K21|kext|PianoFastrpcPool.c|s/    \*late = payload;/    if (inline_timeout) *late = payload;/|confirmed PD exit could not retire an unrecorded invoke payload"
"K22|kext|PianoFastrpc.cpp|s/if \(!gRetirePool .* gPool.used_bytes\)/if (!gRetirePool)/|PD shutdown dropped the CPU mapping before the last access"
"P9|port|src/rpcmem_darwin.c|s/size > UINT32_MAX/size > 8u * 1024u * 1024u/|rpcmem still rejected the measured output tensor"
"P10|port|src/rpcmem_darwin.c|s/size > UINT32_MAX/0/|rpcmem truncated requests wider than the ABI before asking the driver"
"P8|port|src/remote_darwin.c|s/if \(req != DSPRPC_GET_DSP_INFO\)/if (1)/|the public architecture query returned unsupported without calling the transport"
"P1|port|src/remote_darwin.c|s/(int fastrpc_mmap\([^{]*\{\n)/\$1    return 0;\n/|fastrpc_mmap was a 0-answering no-op (no MEM_MAP reached the kernel)"
"P2|port|src/remote_darwin.c|s/switch \(req\) \{/switch (req ^ 0x40000000u) {/|remote_session_control answered AEE_EUNSUPPORTED for GET_URI and the rest"
"P3|port|src/dspqueue_darwin.c|s/(AEEResult dspqueue_create\([^{]*\{\n)/\$1  return AEE_EUNSUPPORTED;\n/|dspqueue_create answered AEE_EUNSUPPORTED (the old dspqueue_stub.c)"
"P4|port|src/remote_darwin.c|s/if \(t && t->invoke_wait\)/if (0 && t && t->invoke_wait)/|the queue's signal wait went through the ordinary invoke (10 s limit, the user lock held)"
"P5|port|src/remote_darwin.c|s/int nErr = m \? 0 : AEE_ENOSUCHMAP;\n    if \(m && !m->refs\) nErr = AEE_ERPC;/int nErr = 0; if (!m) {static struct PfMapRec z; m = &z; m->refs = 1;}/|a packet's buffer that was never fastrpc_mmap'd was not refused (AEE_ENOSUCHMAP)"
"P6|port|llama-shim/htp_iface/htp_iface_stub.c|s/REMOTE_SCALARS_MAKEX\(0, 2, 1, 0, 0, 0\)/REMOTE_SCALARS_MAKEX(0, 0, 1, 0, 0, 0)/|htp_iface_start went out as method 0 (the handle's open), not 2 (before 12-20)"
"P7|port|src/dspqueue_darwin.c|s/(if \(state_mapped) && closed\)/\$1)/|a failed queue init unmapped process state before DSP close was proven"
)
i=0
for spec in "${mutants[@]}"; do
    IFS='|' read -r name kind file expr desc <<< "$spec"
    i=$((i + 1))
    echo "== $name: $desc"
    W="$T/$name"
    if [ "$kind" = port ]; then
        copy_port "$W/fastrpc" || { echo "   BROKEN MUTANT: copy"; bad=1; continue; }
        target="$W/fastrpc/${file}"
        mutate "$target" "$expr" || { echo "   BROKEN MUTANT: the edit did not apply to $file"; bad=1; continue; }
        build_port "$W/fastrpc" || { echo "   BROKEN MUTANT: it does not build"; bad=1; continue; }
        bin="$W/fastrpc/port_host"
    else
        copy_kext "$W/kext" || { echo "   BROKEN MUTANT: copy"; bad=1; continue; }
        target="$W/kext/$file"
        mutate "$target" "$expr" || { echo "   BROKEN MUTANT: the edit did not apply to $file"; bad=1; continue; }
        build_kext "$W/kext" || { echo "   BROKEN MUTANT: it does not build"; bad=1; continue; }
        bin="$W/kext/kext_host"
    fi
    if run_test "$bin" "$W/run.log"; then
        echo "   NOT RED: the tests passed with the old behaviour back ($name)"
        bad=1
    else
        echo "   red, as it must be ($name)"
    fi
done

[ "${KEEP:-0}" = 1 ] && echo "work directory: $T"
if [ $bad -ne 0 ]; then echo "red-before: PROBLEM (see above)"; exit 1; fi
echo "red-before: baseline green, all ${#mutants[@]} mutants red"
