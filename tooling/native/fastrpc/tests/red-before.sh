#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# red-before.sh: the dspqueue step's "red before / green after" for every piece, reproducible from the tree.
#
# Each mutant puts ONE old behaviour back into a throw-away copy of the current sources and runs the CURRENT host
# tests on it: the tests must go red (a failed check, a crash or a hang counts; a build error does not, it is a
# broken mutant). The unmutated copy must stay green first. Nothing in the tree is touched; the copies live in a
# fresh temporary directory (set KEEP=1 to keep it).
# A mutant is a port one (this library), a kext one (tests/fastrpc_host.cpp of package/PianoFastrpc) or a proc one, for the
# cases that it names of the kext's process suite (tests/process-suite.sh there).
#   usage: tests/red-before.sh            (a few minutes; needs only the host compilers)
#   environment: CC/CXX (default cc/c++), JOBS mutants at a time (default 4), ONLY an extended regular expression that a
#                mutant's name must match in full (default: all; the last line then counts the selected ones), KEEP=1 prints the work directory's name at the end
# Exit 0: the baseline is green and every mutant is red. Exit 1 otherwise (the first problem is named).
set -uo pipefail
D=$(cd "$(dirname "$0")/../../../.." && pwd)
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}
T=$(mktemp -d "${TMPDIR:-/tmp}/red-before.XXXXXX") || exit 1
bad=0
if [ "${KEEP:-0}" != 1 ]; then trap 'rm -rf "$T"' EXIT; fi
have_kext=0
if compgen -G "$D/package/PianoFastrpc/*.cpp" >/dev/null; then have_kext=1; fi

copy_port() {   # a copy of the port's include/src/tests under $1
    mkdir -p "$1" && cp -R "$D/tooling/native/fastrpc/include" "$D/tooling/native/fastrpc/src" "$D/tooling/native/fastrpc/tests" "$D/tooling/native/fastrpc/llama-shim" "$1/" &&
    mkdir -p "$1/../piano-fastrpc-hello" && cp "$D"/tooling/native/piano-fastrpc-hello/hello_module.h "$1/../piano-fastrpc-hello/"
}
copy_kext() {   # a copy of the kext's sources and its host test under $1
    mkdir -p "$1" && cp -R "$D/package/PianoFastrpc/." "$1/"
}
build_port() {  # $1: the port copy; builds $1/port_host (no -Werror: a mutant may leave an unused name)
    local F=$1 f
    for f in remote_darwin rpcmem_darwin transport_ioconnect dspqueue_darwin dspqueue_rpc_stub import_darwin; do
        "$CC_BIN" -std=c11 -O1 -w -I "$F/include" -I "$F/src" -I "$D/package/PianoFastrpc" -c "$F/src/$f.c" -o "$F/$f.o" || return 1
    done
    "$CC_BIN" -std=c11 -O1 -w -c "$F/tests/calculator_skel.c" -o "$F/calculator_skel_host.o" || return 1
    "$CC_BIN" -std=c11 -O1 -w -I "$F/include" -I "$F/llama-shim/htp_iface" -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$F/htp_iface_stub.o" || return 1
    "$CXX_BIN" -std=c++20 -O1 -w -I "$F/include" -I "$F/src" -I "$D/package/PianoFastrpc" "$F/tests/fastrpc_port_host.cpp" "$F/tests/dspqueue_host.cpp" \
        "$F"/*.o -o "$F/port_host" -framework IOKit -framework CoreFoundation
}
build_kext() {  # $1: the kext copy, $2: the one file that differs from the objects in it (none: build all); builds $1/kext_host
    local P=$1 f units="Plan Wire Pool Files Vfs Dma host"
    case ${2:-} in
        PianoFastrpc?*.c|PianoFastrpcDma.cpp) f=${2#PianoFastrpc}; units=${f%.c*} ;;
        PianoFastrpcPool.h) ;;      # every unit includes it
        ?*) units="Dma host" ;;     # a header; a source file the suite reads as text, from the directory it was compiled in
    esac
    for f in $units; do
        case $f in
            Dma) "$CXX_BIN" -std=c++20 -O1 -w -I "$P" -DPF_DMA_HOST_TEST -c "$P/PianoFastrpcDma.cpp" -o "$P/Dma.o" || return 1 ;;
            # -I .../tests: the suite includes the port's cdsprpc_darwin.h by a path relative to the tree's own tests dir
            host) "$CXX_BIN" -std=c++20 -O1 -w -I "$P" -I "$D/package/PianoSensors" -I "$D/package/PianoFastrpc/tests" \
                      -c "$P/tests/fastrpc_host.cpp" -o "$P/host.o" || return 1 ;;
            *) "$CC_BIN" -std=c11 -O1 -w -I "$P" -DPF_VFS_HOST_TEST -c "$P/PianoFastrpc$f.c" -o "$P/$f.o" || return 1 ;;
        esac
    done
    "$CXX_BIN" "$P"/{Plan,Wire,Pool,Files,Vfs,Dma,host}.o -o "$P/kext_host"
}
run_process() { # $1: the kext copy, $2: the cases (none: all), $3: log. 0 green, 1 red, 2 it does not build
    CASES=${2//+/ } PF_CDSP_DIR=$D/package/PianoCdsp "$1/tests/process-suite.sh" "$1/process" -w > "$3" 2>&1
    local rc=$?
    [ $rc -eq 1 ] && head -4 "$3" | cut -c1-170 | sed 's/^/      /'
    return $rc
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
if [ "$have_kext" = 1 ]; then
    copy_kext "$T/kext-base" && build_kext "$T/kext-base" || { echo "FAIL: the baseline kext copy does not build"; exit 1; }
    if run_test "$T/kext-base/kext_host" "$T/kext-base.log"; then echo "   kext tests green: $(tail -1 "$T/kext-base.log")"; else echo "FAIL: the baseline kext tests are red"; exit 1; fi
    if run_process "$T/kext-base" "" "$T/process-base.log"; then echo "   process tests green: $(tail -1 "$T/process-base.log")"; else echo "FAIL: the baseline process tests are red"; exit 1; fi
else
    echo "SKIP: kext and process suites (no PianoFastrpc kernel sources)"
fi

# name | kind | file (under the copy) | perl substitution | what the old code did   ('|' separates the fields)
mutants=(
"K1|kext|PianoFastrpcFiles.c|s/p64\(k->out\[0\]\.p \+ 8, span->dsp_vaddr\);/p64(k->out[0].p + 8, span->dsp_vaddr & 0xffffffffu);/|apps_mem.request_map64 answered the DSP's address truncated to 32 bits (D2's 0x80000606)"
"K2|kext|PianoFastrpcFiles.c|s/if \(k->method == 3\) return apps_mem_unmap64\(c, k\);/if (k->method == 3) return PF_OK;/|apps_mem.request_unmap64 was a no-op that leaked the pool span"
"K3|kext|PianoFastrpcWire.c|s/if \(structure_bytes != need \+ 8\) return 0;/return 0;/|the wait option on an invoke was not recognised"
"K4|kext|PianoFastrpcFiles.c|s/PfHeapMap \*span = ops->alloc\(c->fs.ctx, length\);/PfHeapMap *span = NULL;/|reverse heap growth had no memory outside the control arena"
"K5|kext|PianoFastrpcFiles.c|s/while \(c->heap\) \{/while (0) {/|the end of a process did not return its reverse heap"
"K11|kext|PianoFastrpcWire.c|s/PF_DSP_ATTRIBUTE_COUNT - 1;/PF_DSP_ATTRIBUTE_COUNT;/|the capability request advertised one extra DSP word"
"K12|kext|PianoFastrpcWire.c|s/attrs\[attribute_id\]/attrs[attribute_id + 1]/|the capability returned its neighbour's value"
"K13|kext|FastrpcSmmu.h|s/io.wr\(s2crOffset\(g\), p.bank\);/io.wr(s2crOffset(g), 1u << 16);/|the streams bypassed translation, so a buffer had to be one run below 4 GiB"
"K14|kext|PianoFastrpcPool.c|s/    if \(bytes > budget->limit - budget->used\) return 0;\n//|parallel DMA reservations could exceed the wired memory budget"
"K15|kext|PianoFastrpcPool.c|s/iova_mark\(space, first, blocks, 1\);/iova_mark(space, first, 1, 1);/|only a buffer's first address block was taken, so two buffers could share one"
"K16|kext|PianoFastrpcDma.cpp|s/if \(synced\) \{\n        pf_iova_free/if (true) {\n        pf_iova_free/|an address was reused before the SMMU confirmed that its translation was gone"
"K23|kext|FastrpcSmmu.h|s/1ull << 11 . 1ull << 10/1ull << 10/|a page's TLB entry was global and could answer another bank's lookup"
"K24|kext|FastrpcSmmu.h|s/return owned\(p, rootPa, io\);/return nullptr;/|two drivers that took the same bank in the same second both went on"
"K25|kext|FastrpcSmmu.h|s/ 7u << 15;/ 0u;/|sign extension faulted every DSP address with bit 31 set"
"K26|kext|FastrpcSmmu.h|s/if \(!bankSync\(p, io\)\) return [^;]*;//|the bank was enabled without waiting for its TLB"
"K27|kext|FastrpcSmmu.h|s/if \(!onlyOurs\(smr\)\) \{[^}]*\}//|a stream-match group shared with another device was moved to the DSP's bank"
"K28|kext|PianoFastrpcDma.cpp|s/(        pf_dma_unconfirmed\(\);\n)        return;\n/\$1/|pages the SMMU may still map were unwired"
"K29|kext|FastrpcSmmu.h|s/    io.wr\(cb \+ kFsr, f.fsr\);\n//|one stray access stayed recorded, and the bank terminated every later one"
"K30|kext|FastrpcSmmu.h|s/1u << 5 . kSctlrHupcf/1u << 5/|a recorded fault stopped the bank until the driver looked"
"K31|kext|FastrpcSmmu.h|s/~\(kSctlrHupcf . 1u << 12\)/~(1u << 12)/|an SMMU without the optional HUPCF was refused"
"K32|kext|FastrpcSmmu.h|s/    if \(const char \*lost = bankChanged\(p, io\)\) return lost;\n//|a bank another driver took after the plan was overwritten"
"K33|kext|FastrpcSmmu.h|s/    if \(const char \*lost = groupsChanged\(p, io\)\) return lost;\n//|the bank was programmed although a group was already lost"
"K34|kext|FastrpcSmmu.h|s/(a bank register does not read back\";\n)    if \(const char \*lost = groupsChanged\(p, io\)\) return lost;\n/\$1/|a group another driver took while the bank was programmed was overwritten"
"K35|kext|FastrpcSmmu.h|s/    io.wr\(p.cb\(\) \+ kSctlr, 0\);\n//|a failed start left the bank on"
"K36|kext|FastrpcSmmu.h|s/if \(!bankOurs\(p, rootPa, io\) .. foreignRoute\(p, io\)\) return;/if (!bankOurs(p, rootPa, io)) return;/|a bank another stream uses was switched off, which sends that stream to untranslated memory"
"K37|kext|FastrpcSmmu.h|s/    if \(io.rd\(kScr0\)[^\n]*\n//|stream matches were written in the wrong layout under extended stream IDs"
"K38|kext|PianoFastrpcDma.cpp|s/    cleanTable\(entry, [^\n]*\n//|the SMMU walked a table entry that was still in the CPU's cache"
"K39|kext|PianoFastrpcDma.cpp|s/    returnBudget\(bytes, true\);\n//|a failed allocation kept its budget charge"
"K40|kext|PianoFastrpcDma.cpp|s/    for \(uint32_t i = 0; i < pages; \+\+i\) if \(!pagePa[^\n]*\n//|a table page without an address became an entry for address 0"
"K41|kext|PianoFastrpcDma.cpp|s/Fault f = takeFaultLocked\(\);\n    IOLockUnlock/Fault f;\n    IOLockUnlock/|an unmap left the fault of a late write-back in place"
"K42|kext|PianoFastrpcPool.h|s/PF_IOVA_BASE 0x40000000ull/PF_IOVA_BASE 0ull/; s/PF_IOVA_BLOCKS 512u/PF_IOVA_BLOCKS 2048u/|buffers sat on addresses that the display and USB cover with global pages"
"K43|proc:lateAnswers|PianoFastrpcProcess.cpp|s/        pf_dma_check_fault\(\);\n//|a failed invoke did not look for the fault behind it"
"K44|proc:lifecycle|PianoFastrpcProcess.cpp|s/takeSpan\(p, p->zones.files, size/takeSpan(p, p->zones.payloads, size/|a library file was mapped on a page that had held an invoke payload"
"K45|kext|PianoFastrpcPool.c|s/base, bytes - file_bytes, file_bytes\);/base, 0, bytes);/|library files and payloads shared one pool, and the DSP read a file through old cache lines"
"K46|kext|PianoFastrpcPool.c|s/off < p->first .. off \+ len/off + len/|a span could go back to the zone that did not own it"
"K47|kext|PianoFastrpcUserClient.cpp|s/PF_PAYLOAD_ZONE_BYTES - inlineBytes/PF_POOL_BYTES - inlineBytes/|inline arguments were bounded by the whole arena"
"K48|kext|PianoFastrpcPool.c|s/return base \? base : (iova_take\(space, blocks, 1\));/static PfIova above; uint64_t at = base ? base : \$1; if (at) return at; at = iova_take(\&above, blocks, align); return at ? at + PF_IOVA_BYTES : 0;/; s/(void pf_iova_free[^\n]*\n)/\$1    if (base >= PF_IOVA_BASE + PF_IOVA_BYTES) return;\n/|when the safe range was full, the next buffer went to 0x80000000 and up"
"K49|kext|PianoFastrpcDma.cpp|s/    \} else \+\+gFacts.no_address;/    }/|a full address range looked like any other failed allocation in the state text"
"K50|kext|PianoFastrpcDma.cpp|s/bytes && fits && pf_dma/bytes \&\& pf_dma/|a request larger than the range was refused only after all its pages were wired"
"K51|proc:noAddress|PianoFastrpcProcess.cpp|s/return ENOMEM;(\n        \}\n        client->buffers)/return 0;\$1/|a client was told that it has a buffer when no address was left"
"D1|proc:together|PianoFastrpcProcess.cpp|s/const int rc = newProcess\(&client->process\);/if (gProcesses) {client->process = gProcesses; ++gProcesses->refs;} const int rc = client->process ? 0 : newProcess(&client->process);/|every client shared one DSP process"
"D2|proc:unconfirmed|PianoFastrpcProcess.cpp|s/if \(ask && !rc && !status\) p->gone = true;/if (ask) p->gone = true;/|a process's id and memory went back although the DSP had not confirmed its end"
"D3|proc:deaths|PianoFastrpcProcess.cpp|s/    if \(!m->driver\) leaveBusyLocked\(p\);/    leaveBusyLocked(p);/; s/    if \(m->driver\) leaveBusyLocked\(p\);\n//|INIT_RELEASE passed a mapping of the same process that was on its way"
"D4|proc:together|PianoFastrpcPlan.h|s/\(client_id \+ 1\) \* PF_TID_BASE \+ slot/PF_TID_BASE + slot/|two processes used the same DSP thread ids"
"D5|proc:siege|PianoFastrpcProcess.cpp|s/return m->kind == PF_MESSAGE_RELEASE \? gRoot : m->process;/return m->process;/; s/    if \(place\) \{\n/    if (place \&\& !release) {\n/; s/if \(!hasPlace\(m->kind\)\) freeSpan/if (m->kind != PF_MESSAGE_THREAD) freeSpan/|a process with a full arena could not be ended"
"D6|proc:lateCreate|PianoFastrpcProcess.cpp|s/!p->gone && !p->createOpen && !p->releasing && gChannelUp/!p->gone \&\& !p->releasing \&\& gChannelUp/|INIT_RELEASE went out while INIT_CREATE was unanswered, and the DSP made the process afterwards"
"D7|proc:unconfirmed|PianoFastrpcProcess.cpp|s/if \(!buffer.registered\) continue;/if (!buffer.registered) continue; if (!buffer.remoteBytes) continue;/|a dead client's buffers went back while its DSP process could still write to them"
"D8|proc:lateAnswers|PianoFastrpcProcess.cpp|s/const bool keep = m->sent && /const bool keep = false \&\& /|the payload of a call that ran out of time went back before the DSP's late answer"
"D9|proc:lateNotice|PianoFastrpcProcess.cpp|s/        \+\+gFacts.exit_notices;\n/        ++gFacts.exit_notices;\n        for (PfProcess *q = gProcesses; q; q = q->next) if (q->id == pf_get32(data + 12)) failProcessLocked(q, ECONNRESET);\n/|the late notice of an old process's end ended the new owner of its id"
"D10|proc:siege|PianoFastrpcProcess.cpp|s/if \(!hasPlace\(kind\)\) return static/if (kind != PF_MESSAGE_THREAD) return static/; s/if \(!hasPlace\(m->kind\)\) IOFreeType/if (m->kind != PF_MESSAGE_THREAD) IOFreeType/|the end of a process needed free memory"
"D11|proc:restartBeforeSend|PianoFastrpcProcess.cpp|s/const int rc = ended \? 0 : /const int rc = /; s/    if \(ended\) return ended;\n//|a message made for a process of the old DSP was sent to the restarted one"
"D12|proc:unconfirmed|PianoFastrpcProcess.cpp|s/    if \(m->kind == PF_MESSAGE_RELEASE && !m->sent\) p->releasing = false;\n//|an INIT_RELEASE that did not get out was never asked again"
"D13|proc:unconfirmed|PianoFastrpcProcess.cpp|s/p = p->next\) p->createOpen = p->releasing = false;/p = p->next) {}/|a process whose end was open when the DSP restarted kept its memory until the next boot"
"D14|proc:lateAnswers|PianoFastrpcProcess.cpp|s/        if \(freeAnsweredLocked\(\)\) continue;\n//|a late answer did not give the call's memory back"
"D15|proc:lateAnswers|PianoFastrpcProcess.cpp|s/        rules.args\[i\].memory->retain\(\);\n        m->pins\[i\] = rules.args\[i\].memory;\n//|a buffer could go while a call that the DSP still worked on was mapped to it"
"D16|proc:replaced|PianoFastrpcProcess.cpp|s/(int pf_uc_end_process.*?)    endClientProcess\(client\);\n/\$1/s|a client could not get a new process for its dead one"
"D17|proc:buffers|PianoFastrpcProcess.cpp|s/        if \(!dead\) return EBUSY;\n//|a buffer went back while a live process had it registered"
"D18|proc:lifecycle+replaced|PianoFastrpcProcess.cpp|s/!client->closed && !client->process && handle > PF_MAX_STATIC_HANDLE \? ECONNRESET :\s*//|a handle of an ended process was sent to the next one"
"D19|proc:unconfirmedMemory|PianoFastrpcProcess.cpp|s/    gFacts.dma_uncertain = 1;\n//|new processes started although the SMMU had not confirmed an unmap"
"D20|proc:siege|PianoFastrpcProcess.cpp|s/uint32_t id = release \? p->id : place \?/uint32_t id = place \&\& !release ?/; s/    if \(!place\) while/    if (release) id = 2 * PF_CLIENTS + 1; if (!place + release) while/|the end of a process waited for a free message id"
"D21|proc:wedged|PianoFastrpcProcess.cpp|s/    for \(PfMessage \*m : gMessages\) if \(m && m->process == p && !m->driver\) endMessageLocked\(m, p->error\);\n//|a call without a time limit outlived its process when the DSP answered nothing"
"D22|proc:wedged|PianoFastrpcProcess.cpp|s/if \(!rules.client\) \{/if (true) {/|a killed client could not exit until the DSP answered its call"
"D23|proc:capabilities|PianoFastrpcProcess.cpp|s/gChannelUp = gServing = gCapabilitiesKnown = false;/gChannelUp = gServing = false;/|a restarted DSP was described by the capabilities of the one before"
"D24|proc:fullDriver+siege|PianoFastrpcProcess.cpp|s/    if \(place\) \{\n/    if (place \&\& !release) {\n/; s/pf_pool_alloc\(&p->zones/pf_pool_alloc(\&memory(m)->zones/; s/if \(!hasPlace\(m->kind\)\) freeSpan/if (m->kind != PF_MESSAGE_THREAD) freeSpan/|unanswered capability queries held the page that the end of a process needed"
"D25|proc:manyQueries|PianoFastrpcProcess.cpp|s/    if \(gAsking\) \{/    if (false) {/|every thread that wanted the capabilities asked the DSP itself"
"D26|proc:busyTable|PianoFastrpcProcess.cpp|s/ : place \? PF_CLIENTS \+ p->id : / : /; s/    if \(!place\) while/    if (!release) while/; s/last = client \?/last = !m->driver ?/|a process's listener waited for a message id that other clients' calls held"
"D27|proc:busyTable|PianoFastrpcProcess.cpp|s/client \? kLastId - kRequests : kLastId/kLastId/|unanswered calls left no message id for another process's requests"
"D28|proc:unsent|PianoFastrpcProcess.cpp|s/    if \(notSent\(rc\)\) \{IOSleep/    if (notSent(rc) \&\& ++p->failures < 3) {IOSleep/|a process ended because its NEXT2 was not sent three times"
"D29|proc:unsent|PianoFastrpcProcess.cpp|s/    if \(notSent\(rc\)\) p->askAt = [^\n]*\n//|an INIT_RELEASE that was not sent went again without a pause"
"D30|proc:sameId|PianoFastrpcProcess.cpp|s/(            leaveTableLocked\(m\);\n)(            if \(!m->late\) continue;\n)/\$2\$1/|the listener of an ended process held the message id of the next owner's"
"D31|proc:ownCalls|PianoFastrpcProcess.cpp|s/m->driver \? kReleaseSlots : 1\)/m->driver ? kReleaseSlots : 0)/|a client's calls took the thread id of its process's listener"
"D32|proc:siege|PianoFastrpcProcess.cpp|s/\(place \? 0 : m->driver/(place \&\& !release ? 0 : m->driver/|the end of a process waited for a thread id of the DSP's root process"
"D33|proc:siege|PianoFastrpcProcess.cpp|s/    if \(place\) \{\n/    if (release) {\n/; s/if \(!hasPlace\(m->kind\)\) freeSpan/if (m->kind != PF_MESSAGE_RELEASE) freeSpan/|a process's listener needed free room in the arena"
"D34|proc:siege|PianoFastrpcProcess.cpp|s/if \(!hasPlace\(kind\)\) return static/if (kind != PF_MESSAGE_RELEASE) return static/; s/if \(!hasPlace\(m->kind\)\) IOFreeType/if (m->kind != PF_MESSAGE_RELEASE) IOFreeType/|a process's listener needed free memory"
"D35|proc:lateCreate|PianoFastrpcProcess.cpp|s/(    rc = call\(p, handle, pf_sc\(0, 0, 0\), nullptr, 0, &status\);\n)    if \(rc\) return rc;\n/\$1/|the thread made another call although its last one was unanswered, over that one's message"
"D36|proc:wireShape|PianoFastrpcProcess.cpp|s/pf_ctx_make\(id, sequence, PF_USER_PD\)/((uint64_t)sequence << 16) + ((uint64_t)id << 4) + PF_USER_PD/; s/gMessages\[pf_ctx_id\(context\)\]/gMessages[(uint32_t)(context >> 4) \& 0xffu]/|piano-fastrpc-frame=1 put a four-bit context id on the wire"
"D37|proc:wireShape|PianoFastrpcPlan.h|s/return \(client_id \+ 1\) \* PF_TID_BASE \+ slot \+ 1;/return client_id;/|piano-fastrpc-frame=2 sent the bare client id as every message's thread id"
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
"P11|port|src/remote_darwin.c|s/        keepDlerror\(\"open\", [^\n]*\n//|the DSP loader's text beside a refused open was thrown away"
"P12|port|src/remote_darwin.c|s/text\[n\] >= 0x20 && text\[n\] < 0x7f \? text\[n\] : '\?'/text[n]/|bytes of the loader's text that do not print went into the log as they were"
"P13|port|src/remote_darwin.c|s/gDlerror\[0\] = 0;//g|an old loader text stood beside a later call that no loader refused"
"P14|port|src/remote_darwin.c|s/const int last = known/const int last = 0 \&\& known/|the last close left the DSP process, its memory and its power vote"
"P15|port|src/remote_darwin.c|s/(static void replaceDeadLocked\(int rc\) \{\n)/\$1    return;\n/|a client without an open module could not get a new process for its dead one"
"P16|port|src/dspqueue_darwin.c|s/    if \(nErr == AEE_ENOSUCHMAP\)\n      nErr = AEE_SUCCESS;\n//|closing the last queue failed because its process had ended with it"
"P17|port|src/remote_darwin.c|s/    forgetMaps\(\);\n\}/}/|the registrations of an ended process stood in the way of the next one's"
"P18|port|src/remote_darwin.c|s/return rc == ECONNRESET \? AEE_ECONNRESET : rc;/return rc;/|a dead DSP process looked like any failed call"
"P19|port|src/remote_darwin.c|s/return closeHandle\(h, 0\);/return closeHandle(h, 1);/|a 32-bit close ended the process (the reference's does not)"
"P20|port|src/remote_darwin.c|s/last_ends && !gOpenCount && !gOpening;/last_ends \&\& !gOpenCount;/|closing the last module ended the process under an open that was on its way"
)
# One mutant; the result is the exit status and the text is printed in the list's order.
one() {
    local name kind file expr desc W target bin
    IFS='|' read -r name kind file expr desc <<< "$1"
    echo "== $name: $desc"
    W="$T/$name"
    if [ "$kind" = port ]; then
        copy_port "$W/fastrpc" || { echo "   BROKEN MUTANT: copy"; return 1; }
        target="$W/fastrpc/${file}"
        mutate "$target" "$expr" || { echo "   BROKEN MUTANT: the edit did not apply to $file"; return 1; }
        build_port "$W/fastrpc" || { echo "   BROKEN MUTANT: it does not build"; return 1; }
        bin="$W/fastrpc/port_host"
    else
        mkdir -p "$W/kext" && cp -R "$T/kext-base/." "$W/kext/" || { echo "   BROKEN MUTANT: copy"; return 1; }
        target="$W/kext/$file"
        mutate "$target" "$expr" || { echo "   BROKEN MUTANT: the edit did not apply to $file"; return 1; }
        if [ "$kind" != kext ]; then
            run_process "$W/kext" "${kind#proc:}" "$W/run.log"
            case $? in
                0) echo "   NOT RED: the tests passed with the old behaviour back ($name)"; return 1 ;;
                1) echo "   red, as it must be ($name)"; return 0 ;;
                *) echo "   BROKEN MUTANT: it does not build"; return 1 ;;
            esac
        fi
        build_kext "$W/kext" "$file" || { echo "   BROKEN MUTANT: it does not build"; return 1; }
        bin="$W/kext/kext_host"
    fi
    if run_test "$bin" "$W/run.log"; then
        echo "   NOT RED: the tests passed with the old behaviour back ($name)"
        return 1
    fi
    echo "   red, as it must be ($name)"
}
if [ -n "${ONLY:-}" ]; then
    all=("${mutants[@]}"); mutants=()
    for m in "${all[@]}"; do [[ ${m%%|*} =~ ^(${ONLY})$ ]] && mutants+=("$m"); done
    [ ${#mutants[@]} -gt 0 ] || { echo "FAIL: ONLY='$ONLY' selects no mutant"; exit 1; }
fi
if [ "$have_kext" = 0 ]; then
    all=("${mutants[@]}"); mutants=()
    for m in "${all[@]}"; do
        case "$m" in *'|port|'*) mutants+=("$m") ;; esac
    done
    echo "SKIP: $((${#all[@]} - ${#mutants[@]})) kernel-only mutants"
    [ ${#mutants[@]} -gt 0 ] || exit 0
fi
jobs=${JOBS:-4}
for ((at = 0; at < ${#mutants[@]}; at += jobs)); do
    pids=()
    for ((k = at; k < at + jobs && k < ${#mutants[@]}; ++k)); do
        one "${mutants[$k]}" > "$T/mutant.$k.txt" 2>&1 &
        pids+=($!)
    done
    for ((k = 0; k < ${#pids[@]}; ++k)); do
        wait "${pids[$k]}" || bad=1
        cat "$T/mutant.$((at + k)).txt"
    done
done

[ "${KEEP:-0}" = 1 ] && echo "work directory: $T"
if [ $bad -ne 0 ]; then echo "red-before: PROBLEM (see above)"; exit 1; fi
echo "red-before: baseline green, all ${#mutants[@]} mutants red"
