// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoFastrpc's host tests (the NPU lane's S3): the boot-argument gate (on by default; piano-cdsp=0 or
// piano-fastrpc=0 turns it off), the stage table, the compute context bank's facts (the streams and the bank<<32|physical
// arithmetic), the INIT_CREATE message of the unsigned PD (the inbuf, the pages entry, the sc with and without
// attrs, the init memory's size formula), the wire marshalling byte-exact (the metadata layout: remote args,
// invoke bufs, phy pages, the fd and crc lists, the poll word; inline args 128-aligned and copied back for
// outputs; mapped args carrying their DSP addresses; every rejection), the invoke message and the response
// (the 40/16-byte layouts, the context word's id/seq/pd fields and the PD-exit sentinel), the pool's lifetime
// (first-fit, alignment, coalescing, holds, exhaustion, high water), and the reverse file service against a
// memory backend (fopen/fread/fseek/fgets/getenv/stat/fexists through every error path, remotectl's answers,
// apps_mem's map64 with the DSP's whole 64-bit address and unmap64 giving the span back, heap growth and teardown, the
// next2 framing, the unpack's bounds), the loader's stream fallback and FD-mapped
// calculator close across connections, timed-out inline invokes with late DSP responses, and — the installed
// system, where dsp_a is no FAT volume and the staged copy of its files arrives after the driver started — the shell's
// sources and its lazy retry (the "not there yet" answers, the staged copy's rule, the bring-up's bounded wait with the open's
// own answer as its verdict, and the park that lets one client's open ask for one more run of stages 4..8).
#include "../PianoFastrpcPlan.h"
#include "../PianoFastrpcReply.h"
#include "../PianoFastrpcUser.h"
// The userland's selector numbers: identical tokens or this file does not compile (-Werror, macro redefinition).
#include "../../../tooling/native/fastrpc/include/cdsprpc_darwin.h"
#include "../PianoFastrpcWire.h"
#include "../PianoFastrpcPool.h"
#include "../PianoFastrpcFiles.h"
#include "../PianoFastrpcVfs.h"
#include "vfs_shim.h"
#include "fastrpc_sysctl_text.h"
#include "SmmuStream.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <map>
#include <vector>
#include <string>
#include <initializer_list>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
#define CHECK_EQ(a, b) do { const unsigned long long va_ = (unsigned long long)(a), vb_ = (unsigned long long)(b); \
    ++checks; if (va_ != vb_) { ++failures; printf("FAIL line %d: %s == %s (%#llx != %#llx)\n", __LINE__, #a, #b, va_, vb_); } } while (0)
#define CHECK_S(a, b) do { ++checks; if (!((a) == (b))) { ++failures; printf("FAIL line %d: %s == %s (%lld != %lld)\n", \
    __LINE__, #a, #b, (long long)(a), (long long)(b)); } } while (0)

// ---- the gate and the stage table ----
static void gate(void)
{
    // On by default (S47+): the default knobs are enabled; piano-fastrpc=0 (any value but 1) turns it off.
    PfKnobs k = pf_knobs_default();
    CHECK_EQ(k.enabled, 1);
    CHECK_EQ(k.delay, 3);
    CHECK_EQ(k.smmu, 1);
    CHECK_EQ(k.trace, 1);
    CHECK_EQ(k.selfpd, 1);
    CHECK(pf_requested(&k));                           // the default is on: pf_requested sees only fastrpc's own knob
    CHECK(!pf_requested(nullptr));
    k.enabled = 2; CHECK(!pf_requested(&k));           // 2 is not the gate
    k.enabled = 0; CHECK(!pf_requested(&k));           // piano-fastrpc=0 turns it off
    // The piano-cdsp=1 half of the gate is the personality's and start's job (PianoFastrpc.cpp reads both
    // boot arguments). The gated-off path: with enabled 0 no stage runs at all.
    PfKnobs off = pf_knobs_default();
    off.enabled = 0;
    for (int stage = 0; stage <= 12; ++stage) CHECK(!pf_stage_allowed(&off, stage));
    // The default knobs are on: every stage runs.
    PfKnobs on = pf_knobs_default();
    for (int stage = PF_WAIT_DSP; stage <= PF_SERVE; ++stage) CHECK(pf_stage_allowed(&on, stage));
    on.smmu = 0;                                   // the streams must bypass already: the stage still runs
    CHECK(pf_stage_allowed(&on, PF_SMMU));
    on.selfpd = 0;
    CHECK(pf_stage_allowed(&on, PF_SHELL));        // selfpd skips inside the stage, not ahead of it
    // piano-fastrpc-stop=N truncates before stage N.
    on.stop = PF_SHELL;
    CHECK(pf_stage_allowed(&on, PF_POOL));
    CHECK(!pf_stage_allowed(&on, PF_SHELL));
    CHECK(!pf_stage_allowed(&on, PF_SERVE));
    on.stop = 1;
    CHECK(!pf_stage_allowed(&on, PF_WAIT_DSP));
    // The facts as data.
    CHECK_EQ(PF_BANK, 1);
    CHECK_EQ(PF_STREAM_PRIMARY, 0x19c1);
    CHECK_EQ(PF_STREAM_ALT1, 0x0c21);
    CHECK_EQ(PF_STREAM_ALT2, 0x0c01);
    CHECK_EQ(PF_STREAM_ALT2 | PF_STREAM_ALT2_MASK, 0x0c41);
    CHECK_EQ(PF_POOL_BYTES, 0x1900000ull);
    CHECK(!strcmp(pf_stage_name(PF_WAIT_DSP), "waiting for the CDSP"));
    CHECK(!strcmp(pf_stage_name(PF_INIT_CREATE), "INIT_CREATE"));
    CHECK(!strcmp(pf_stage_name(PF_STOPPED), "stopped"));
    CHECK(!strcmp(pf_stage_name(-3), "buffer pool"));
    CHECK(!strcmp(pf_stage_name(99), "?"));
}

// The owner of compute-cb@1 can retarget its existing masked group without
// disturbing its match. An empty SMMU can use exact entries for the same SIDs.
static void smmu(void)
{
    constexpr uint32_t kWindow = 0x100000, kSmr = 0x800, kS2cr = 0xc00;
    constexpr uint32_t kMaskedMatch = 0x80000000u | (PF_STREAM_ALT2_MASK << 16) | PF_STREAM_ALT2;
    constexpr uint16_t kAlias = PF_STREAM_ALT2 | PF_STREAM_ALT2_MASK;
    std::map<uint32_t, uint32_t> reg = {{0x20, (1u << 30) | 16}, {0x24, 8}, {0x28, 1u << 12}};
    auto read = [&](uint32_t at) {return reg[at];};
    unsigned writes = 0;
    auto write = [&](uint32_t at, uint32_t word) {reg[at] = word; ++writes;};
    auto expired = [] {return true;};
    reg[kSmr] = kMaskedMatch;
    reg[kS2cr] = 0;        // translating through another context bank
    reg[0x2000] = 1;

    auto plan = pianosensors::planSmmuStream(PF_STREAM_ALT2, kWindow, read, PF_STREAM_ALT2_MASK);
    CHECK(!plan.error && plan.reuse && !plan.keep && plan.slot == 0);
    CHECK(!pianosensors::applySmmuStream(plan, PF_STREAM_ALT2, read, write, expired));
    CHECK_EQ(reg[kSmr], kMaskedMatch);
    CHECK_EQ(reg[kS2cr], plan.bank);
    CHECK_EQ(reg[0x2000], 1);
    plan = pianosensors::planSmmuStream(kAlias, kWindow, read, PF_STREAM_ALT2_MASK);
    CHECK(!plan.error && plan.keep);
    writes = 0;
    CHECK(!pianosensors::applySmmuStream(plan, kAlias, read, write, expired));
    CHECK_EQ(writes, 0);

    reg[kSmr] = kMaskedMatch | (1u << 21);
    plan = pianosensors::planSmmuStream(kAlias, kWindow, read, PF_STREAM_ALT2_MASK);
    CHECK(plan.error);
    CHECK(pianosensors::applySmmuStream(plan, kAlias, read, write, expired));
    CHECK_EQ(writes, 0);

    reg[kSmr] = 0;
    plan = pianosensors::planSmmuStream(PF_STREAM_ALT2, kWindow, read, PF_STREAM_ALT2_MASK);
    CHECK(!plan.error && !plan.reuse);
    CHECK(!pianosensors::applySmmuStream(plan, PF_STREAM_ALT2, read, write, expired));
    CHECK_EQ(reg[kSmr], 0x80000000u | PF_STREAM_ALT2);
    plan = pianosensors::planSmmuStream(kAlias, kWindow, read, PF_STREAM_ALT2_MASK);
    CHECK(!plan.error && !plan.reuse && plan.slot != 0);
    CHECK(!pianosensors::applySmmuStream(plan, kAlias, read, write, expired));
    CHECK_EQ(reg[kSmr + 4 * plan.slot], 0x80000000u | kAlias);
}

// ---- the DSP address arithmetic (the context bank decision, as executed) ----
static void bank(void)
{
    // bank << 32 | physical, masked to 32 bits below; the carve-out's own address round-trips.
    CHECK_EQ(pf_dsp_addr(1, 0x9d201000), 0x19d201000ull);
    CHECK_EQ(pf_dsp_addr(3, 0x12345678), 0x312345678ull);
    CHECK_EQ(pf_dsp_addr(1, 0x100001000ull), 0x100001000ull);   // a sub-4 GiB mask is the caller's duty
    CHECK_EQ(pf_page_floor(0x19d20abc), 0x19d20000ull);
    CHECK_EQ(pf_page_floor(0x1000), 0x1000ull);
    CHECK_EQ(pf_page_span(0x19d20abc, 1), 0x1000ull);
    CHECK_EQ(pf_page_span(0x19d20000, 0x1000), 0x1000ull);
    CHECK_EQ(pf_page_span(0x19d20001, 0x2000), 0x3000ull);
    CHECK_EQ(pf_page_span(0x19d20000, 0), 0);
    // the scalar word's fields
    CHECK_EQ(pf_sc(6, 4, 0), 0x06040000u);
    CHECK_EQ(pf_sc(4, 2, 1), 0x04020100u);
    CHECK_EQ(pf_sc(0, 1, 1), 0x00010100u);
    CHECK_EQ(pf_sc_inbufs(pf_sc(6, 4, 0)), 4);
    CHECK_EQ(pf_sc_outbufs(pf_sc(6, 4, 0)), 0);
    CHECK_EQ(pf_sc_length(pf_sc(6, 4, 0)), 4);
    CHECK_EQ(pf_sc_method(pf_sc(6, 4, 0)), 6);
    CHECK_EQ(pf_sc_inhandles(pf_sc(1, 2, 1) | 0x30), 3);
    CHECK_EQ(pf_sc_outhandles(pf_sc(1, 2, 1) | 0x05), 5);
    // the context word: bits 7:0 pd, 15:8 id, 63:16 seq
    CHECK_EQ(pf_ctx_make(7, 0xdeadbeef, 1), 0xdeadbeef0701ull);
    CHECK_EQ(pf_ctx_id(pf_ctx_make(7, 0xdeadbeef, 1)), 7);
    CHECK_EQ(pf_ctx_seq(pf_ctx_make(7, 0xdeadbeef, 1)), 0xdeadbeefu);
    CHECK_EQ(pf_ctx_pd(pf_ctx_make(7, 0xdeadbeef, 1)), 1);
    CHECK_EQ(pf_ctx_id(PF_CTX_SENTINEL), 0xab);   // the sentinel never decodes to a real id/pd shape we use
    CHECK_EQ(PF_MSG_BYTES, 40);
    CHECK_EQ(PF_RSP_BYTES, 16);
    uint8_t notice[32] = {};
    pf_put64(notice, PF_CTX_SENTINEL);
    pf_put32(notice + 8, 4);          // status notification
    pf_put32(notice + 12, 1);         // the shared PD's client id
    pf_put32(notice + 16, 1);         // exited
    CHECK(pf_pd_exit_notice(notice, PF_PD_NOTICE_BYTES, 1));
    CHECK(pf_pd_exit_notice(notice, sizeof notice, 1));
    CHECK(!pf_pd_exit_notice(notice, PF_RSP_BYTES, 1));
    CHECK(!pf_pd_exit_notice(notice, sizeof notice, 2));
    pf_put32(notice + 16, 0);         // PD came up
    CHECK(!pf_pd_exit_notice(notice, sizeof notice, 1));
    pf_put32(notice + 16, 2);         // force-kill status alone does not prove exit
    CHECK(!pf_pd_exit_notice(notice, sizeof notice, 1));
    // the wire constants
    CHECK_EQ(PF_INIT_HANDLE, 1);
    CHECK_EQ(PF_DSP_UTILITIES_HANDLE, 2);
    CHECK_EQ(PF_LISTENER_HANDLE, 3);
    CHECK_EQ(PF_RMID_INIT_MMAP, 4);
    CHECK_EQ(PF_RMID_INIT_MUNMAP, 5);
    CHECK_EQ(PF_RMID_INIT_CREATE, 6);
    CHECK_EQ(PF_RMID_INIT_CREATE_ATTR, 7);
    CHECK_EQ(PF_RMID_INIT_MEM_MAP, 10);
    CHECK_EQ(PF_RMID_INIT_MEM_UNMAP, 11);
    CHECK_EQ(PF_USER_PD, 1);
    CHECK_EQ(PF_MODE_UNSIGNED_MODULE, 8);
    CHECK_EQ(PF_MMAP_ADD_PAGES, 0x1000);
    CHECK(!strcmp(PF_CHANNEL_NAME, "fastrpcglink-apps-dsp"));
}

// ---- the INIT_CREATE message of the unsigned PD ----
static void init_create(void)
{
    // the init memory's size: ALIGN(max(2 MiB, 4 * filelen), 1 MiB)
    CHECK_EQ(pf_init_mem_bytes(0), 2ull * 1024 * 1024);
    CHECK_EQ(pf_init_mem_bytes(1334884), 6ull * 1024 * 1024);   // 4 * 1334884 = 5.1 MiB -> 6 MiB
    CHECK_EQ(pf_init_mem_bytes(524288), 2ull * 1024 * 1024);
    CHECK_EQ(pf_init_mem_bytes(1024 * 1024), 4ull * 1024 * 1024);

    // attrs = 0: RMID 6, plain CREATE; attrs = unsigned: RMID 7 (the ATTR variant)
    PfInitCreate in = {};
    uint32_t sc = 0, rmid = 0;
    uint64_t addr[1] = {0}, size[1] = {0};
    uint8_t inbuf[24];
    in = {2, 8, 0, "piano-fastrpc", 0x100001000ull, 1334884, 0x100700000ull, 6ull * 1024 * 1024};
    CHECK_S(pf_init_create_plan(&in, &sc, addr, size, inbuf, &rmid), 0);
    CHECK_EQ(rmid, PF_RMID_INIT_CREATE_ATTR);
    CHECK_EQ(sc, pf_sc(7, 4, 0));
    CHECK_EQ(addr[0], 0x100700000ull);
    CHECK_EQ(size[0], 6ull * 1024 * 1024);
    // the 24-byte inbuf: client_id, namelen, filelen, pageslen, attrs, siglen
    CHECK_EQ(pf_get32(inbuf), 2);
    CHECK_EQ(pf_get32(inbuf + 4), 14);              // strlen("piano-fastrpc") + 1
    CHECK_EQ(pf_get32(inbuf + 8), 1334884);
    CHECK_EQ(pf_get32(inbuf + 12), 1);
    CHECK_EQ(pf_get32(inbuf + 16), 8);
    CHECK_EQ(pf_get32(inbuf + 20), 0);
    for (unsigned i = 20; i < 24; ++i) CHECK_EQ(inbuf[i], 0);

    in.attrs = 0;
    CHECK_S(pf_init_create_plan(&in, &sc, addr, size, inbuf, &rmid), 0);
    CHECK_EQ(rmid, PF_RMID_INIT_CREATE);
    CHECK_EQ(sc, pf_sc(6, 4, 0));

    // the error paths
    PfInitCreate bad_no_imem = in; bad_no_imem.imem_dsp = 0;
    CHECK_S(pf_init_create_plan(&bad_no_imem, &sc, addr, size, inbuf, &rmid), -2);
    PfInitCreate bad_no_name = in; bad_no_name.name = "";
    CHECK_S(pf_init_create_plan(&bad_no_name, &sc, addr, size, inbuf, &rmid), -3);
    char longname[PF_INIT_NAME_MAX + 2];
    memset(longname, 'x', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    PfInitCreate bad_long = in; bad_long.name = longname;
    CHECK_S(pf_init_create_plan(&bad_long, &sc, addr, size, inbuf, &rmid), -3);
    PfInitCreate bad_file = in; bad_file.file_len = PF_INIT_FILELEN_MAX + 1;
    CHECK_S(pf_init_create_plan(&bad_file, &sc, addr, size, inbuf, &rmid), -4);
    PfInitCreate bad_nofile = in; bad_nofile.file_dsp = 0;
    CHECK_S(pf_init_create_plan(&bad_nofile, &sc, addr, size, inbuf, &rmid), -4);
    CHECK_S(pf_init_create_plan(nullptr, &sc, addr, size, inbuf, &rmid), -1);
}

// ---- the wire marshalling, byte-exact ----
static void wire(void)
{
    // one inline input arg of 5 bytes: metadata 1 x 40 + fdlist 128 + crclist 256 + poll 4 = 388 -> 512 aligned;
    // the arg's bytes at 512; used = 517.
    uint8_t payload[2048];
    const uint64_t dsp = pf_dsp_addr(1, 0x9d200000);
    uint8_t text[5] = {'h', 'e', 'l', 'l', 'o'};
    PfWireArg args[1] = {{0, text, 5, 0, 0}};
    const int64_t used = pf_wire_build(payload, sizeof payload, dsp, args, 1, pf_sc(6, 1, 0));
    CHECK_S(used, 512 + 5);
    // the remote arg: pv = dsp + 512, len 5
    CHECK_EQ(pf_get64(payload), dsp + 512);
    CHECK_EQ(pf_get64(payload + 8), 5);
    // the invoke buf: num 1, pgidx 0
    CHECK_EQ(pf_get32(payload + 16), 1);
    CHECK_EQ(pf_get32(payload + 20), 0);
    // the phy page: the page floor of pv, the page span
    CHECK_EQ(pf_get64(payload + 24), dsp);          // the page floor of the pv
    CHECK_EQ(pf_get64(payload + 32), 0x1000);
    // the fd list, the crc list and the poll word are zeros
    int zeros = 1;
    for (uint64_t at = 40; at < 512; ++at) zeros = zeros && !payload[at];
    CHECK(zeros);
    // the bytes where they belong
    CHECK(!memcmp(payload + 512, "hello", 5));

    // an inline output: zeroed in the payload, read back into the caller's buffer
    uint8_t out[8];
    PfWireArg outargs[1] = {{0, out, 8, 0, 1}};
    const int64_t used2 = pf_wire_build(payload, sizeof payload, dsp, outargs, 1, pf_sc(0, 0, 1));
    CHECK_S(used2, 512 + 8);
    zeros = 1;
    for (unsigned at = 512; at < 520; ++at) zeros = zeros && !payload[at];
    CHECK(zeros);
    memset(out, 0xa5, sizeof out);
    memset(payload + 512, 0x42, 8);
    CHECK_S(pf_wire_read_outputs(payload, outargs, 1), 0);
    CHECK(!memcmp(out, "\x42\x42\x42\x42\x42\x42\x42\x42", 8));

    // two args: an input and an output, each aligned to 128
    PfWireArg two[2] = {{0, text, 5, 0, 0}, {0, out, 8, 0, 1}};
    const int64_t used3 = pf_wire_build(payload, sizeof payload, dsp, two, 2, pf_sc(6, 1, 1));
    CHECK_S(used3, 512 + 128 + 8);   // arg 1 starts at the next 128 boundary after 517
    CHECK(!memcmp(payload + 512, "hello", 5));
    CHECK_EQ(pf_get64(payload + 16), dsp + 512 + 128);   // rpra[1].pv: the second arg's slot
    CHECK_EQ(pf_get64(payload + 48 + 16), dsp);   // pages[1].addr: the pv's page floor

    // a mapped arg: the buffer's DSP address in pv and pages, nothing copied
    PfWireArg mapped[1] = {{pf_dsp_addr(1, 0x9d210000), nullptr, 0x2000, 1, 0}};
    const int64_t used4 = pf_wire_build(payload, sizeof payload, dsp, mapped, 1, pf_sc(6, 1, 0));
    CHECK_S(used4, 512);   // no body bytes
    CHECK_EQ(pf_get64(payload), pf_dsp_addr(1, 0x9d210000));
    CHECK_EQ(pf_get64(payload + 24), pf_dsp_addr(1, 0x9d210000));       // page floor of it
    CHECK_EQ(pf_get64(payload + 32), 0x2000);

    // an empty arg: num 0, pv 0
    PfWireArg empty[1] = {{0, text, 0, 0, 0}};
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, empty, 1, pf_sc(6, 1, 0)), 512);
    CHECK_EQ(pf_get64(payload), 0);
    CHECK_EQ(pf_get32(payload + 16), 0);
    CHECK_EQ(pf_get32(payload + 20), 0);

    // the rejections: counts disagree with sc, handles requested, overlaps, capacity, bank mismatch, nulls
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, args, 2, pf_sc(6, 1, 0)), -1);
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, args, 1, pf_sc(6, 1, 1)), -1);
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, args, 1, pf_sc(1, 1, 0) | 0x40), -5);
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, nullptr, 1, pf_sc(6, 1, 0)), -1);
    // consecutive slots never overlap; the check reads the placement, not the bytes, but the source
    // must cover each length (ASan: text[5] under a 200-byte arg is a stack over-read)
    uint8_t ovsrc[256] = {3};
    PfWireArg ov[2] = {{0, ovsrc, 200, 0, 0}, {0, ovsrc, 200, 0, 0}};
    CHECK(pf_wire_build(payload, sizeof payload, dsp, ov, 2, pf_sc(6, 2, 0)) > 512);
    PfWireArg big[1] = {{0, text, 2048, 0, 0}};
    CHECK_S(pf_wire_build(payload, 512, dsp, big, 1, pf_sc(6, 1, 0)), -2);
    big[0].length = UINT64_MAX;
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, big, 1, pf_sc(6, 1, 0)), -2);
    PfWireArg wrongbank[1] = {{pf_dsp_addr(2, 0x1000), nullptr, 16, 1, 0}};
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, wrongbank, 1, pf_sc(6, 1, 0)), -4);
    PfWireArg nodsp[1] = {{0, nullptr, 16, 1, 0}};
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, nodsp, 1, pf_sc(6, 1, 0)), -4);
    PfWireArg noinput[1] = {{0, nullptr, 16, 0, 0}};
    CHECK_S(pf_wire_build(payload, sizeof payload, dsp, noinput, 1, pf_sc(6, 1, 0)), -1);

    // the 40-byte message and the 16-byte response
    uint8_t msg[40];
    pf_msg_pack(msg, 1, 1042, pf_ctx_make(3, 5, 1), 6, pf_sc(6, 4, 0), pf_dsp_addr(1, 0x9d200000), 4096);
    CHECK_EQ(pf_get32(msg), 1);
    CHECK_EQ(pf_get32(msg + 4), 1042);
    CHECK_EQ(pf_get64(msg + 8), pf_ctx_make(3, 5, 1));
    CHECK_EQ(pf_get32(msg + 16), 6);
    CHECK_EQ(pf_get32(msg + 20), pf_sc(6, 4, 0));
    CHECK_EQ(pf_get64(msg + 24), pf_dsp_addr(1, 0x9d200000));
    CHECK_EQ(pf_get64(msg + 32), 4096);
    uint8_t rsp[16] = {};
    pf_put64(rsp, pf_ctx_make(3, 5, 1));
    pf_put32(rsp + 8, (uint32_t)-14);
    uint64_t ctx = 0;
    int32_t retval = 0;
    pf_rsp_parse(rsp, &ctx, &retval);
    CHECK_EQ(ctx, pf_ctx_make(3, 5, 1));
    CHECK_S(retval, -14);
}

// ---- the request builders ----
static void builders(void)
{
    uint8_t req[32], pages[16], rsp[8];
    PfWireArg args[4];
    // attach (RMID 0) and release (RMID 1): one 4-byte in arg, the client id
    uint32_t sc = pf_attach_build(req, args, 3);
    CHECK_EQ(sc, pf_sc(0, 1, 0));
    CHECK_EQ(pf_get32(req), 3);
    sc = pf_release_build(req, args, 1);
    CHECK_EQ(sc, pf_sc(1, 1, 0));
    // mmap (RMID 4): req {client, flags, vaddr=0, num=16}, pages, out rsp
    sc = pf_mmap_build(req, pages, rsp, args, 1, PF_MMAP_ADD_PAGES, pf_dsp_addr(1, 0x9d20abc), 0x2001);
    CHECK_EQ(sc, pf_sc(4, 2, 1));
    CHECK_EQ(pf_get32(req), 1);
    CHECK_EQ(pf_get32(req + 4), 0x1000);
    CHECK_EQ(pf_get64(req + 8), 0);
    CHECK_EQ(pf_get32(req + 16), 16);
    CHECK_EQ(pf_get64(pages), pf_dsp_addr(1, 0x9d20000));
    CHECK_EQ(pf_get64(pages + 8), 0x3000);   // the page span of [0x...abc, +0x2001)
    CHECK_EQ(args[0].length, 24);
    CHECK_EQ(args[1].length, 16);
    CHECK_EQ(args[2].length, 8);
    CHECK_EQ(args[2].output, 1);
    // munmap (RMID 5): req {client, vaddr, size}
    sc = pf_munmap_build(req, args, 1, 0x12345678, 0x2000);
    CHECK_EQ(sc, pf_sc(5, 1, 0));
    CHECK_EQ(pf_get32(req), 1);
    CHECK_EQ(pf_get32(req + 4), 0);
    CHECK_EQ(pf_get64(req + 8), 0x12345678);
    CHECK_EQ(pf_get64(req + 16), 0x2000);
    CHECK_EQ(args[0].length, 24);
    // mem map (RMID 10) and mem unmap (RMID 11)
    sc = pf_memmap_build(req, pages, rsp, args, 1, 4, 0, 0, 0x1000, pf_dsp_addr(1, 0x9d210000), 0x800);
    CHECK_EQ(sc, pf_sc(10, 3, 1));
    CHECK_EQ(pf_get32(req), 1);
    CHECK_EQ(pf_get32(req + 4), 4);
    CHECK_EQ(pf_get32(req + 8), 0);
    CHECK_EQ(pf_get32(req + 12), 0);
    CHECK_EQ(pf_get64(req + 16), 0x1000);
    CHECK_EQ(pf_get32(req + 24), 16);
    CHECK_EQ(pf_get32(req + 28), 0);
    CHECK_EQ(args[2].length, 0);      // the empty pages arg
    CHECK_EQ(args[3].output, 1);
    sc = pf_memunmap_build(req, args, 1, 4, 0x12345678, 0x800);
    CHECK_EQ(sc, pf_sc(11, 1, 0));
    CHECK_EQ(pf_get32(req + 4), 4);
    CHECK_EQ(pf_get64(req + 8), 0x12345678);
    CHECK_EQ(pf_get64(req + 16), 0x800);
    // the DSP capability query on the utilities handle
    uint32_t attrs[PF_DSP_ATTRIBUTE_COUNT] = {};
    uint8_t lenreq[4];
    sc = pf_getinfo_build(lenreq, args, attrs);
    CHECK_EQ(sc, pf_sc(0, 1, 1));
    CHECK_EQ(pf_get32(lenreq), 255);
    CHECK_EQ(args[0].length, 4);
    CHECK_EQ(args[1].length, 255 * sizeof(uint32_t));
    CHECK_EQ(args[1].output, 1);
    CHECK_EQ(args[1].bytes, attrs + 1);
    auto *words = reinterpret_cast<uint8_t *>(attrs + 1);
    pf_put32(words + 4 * 5, 0x400079);  // ARCH_VER is the sixth DSP word, including its ABI version bits.
    pf_put32(words + 4 * 6, 1);
    pf_put32(words + 4 * 254, 0x55aa);
    CHECK_EQ(pf_getinfo_value(attrs, 6), 0x400079);
    CHECK_EQ(pf_getinfo_value(attrs, 7), 1);
    CHECK_EQ(pf_getinfo_value(attrs, 255), 0x55aa);
}

// ---- the user client's invoke option and the mem_map selectors' wire ----
static void invoke_option(void)
{
    // The whole input structure, header first, as the user client receives it. Every arg's bytes are nonzero (a user
    // pointer, a length, an attr), so an option read from anywhere but after the n args shows.
    uint8_t s[PF_INVOKE_HEADER_BYTES + PF_INVOKE_MAX_ARGS * PF_INVOKE_ARG_BYTES + 8 + 8];
    auto fill = [&](uint32_t n) {
        memset(s, 0, sizeof s);
        pf_put32(s + 8, n);
        for (uint32_t i = 0; i < PF_INVOKE_MAX_ARGS; ++i) {
            uint8_t *a = s + PF_INVOKE_HEADER_BYTES + i * PF_INVOKE_ARG_BYTES;
            pf_put64(a, 0x16fdff3a4ull + i);            // a user stack address: its high word is 1
            pf_put64(a + 8, 4);
            pf_put32(a + 20, 1);
        }
    };
    uint32_t ms = 12345;
    // The first port's transport passes the whole fixed structure (the header and all 32 args) whatever n says:
    // never an option, for every n.
    for (uint32_t n = 0; n <= 32; ++n) {
        fill(n);
        CHECK_EQ(pf_invoke_option(16 + 32 * 24, n, s, &ms), 0);
        CHECK_EQ(ms, 12345);                        // untouched
    }
    // the option: present exactly when the structure is the header, the args and its 8 bytes, read after the args
    for (uint32_t n = 0; n <= 32; ++n) {
        const uint64_t with = 16 + (uint64_t)n * 24 + 8;
        uint8_t *const opt = s + 16 + n * 24;
        fill(n);
        pf_put32(opt, 0);
        pf_put32(opt + 4, 0);
        ms = 12345;
        CHECK_EQ(pf_invoke_option(with, n, s, &ms), 1);   // pad2 12-19: n=1 (wait_signal) answered -1 here
        CHECK_EQ(ms, 0);                            // 0: the wait has no limit
        pf_put32(opt, 4000);
        CHECK_EQ(pf_invoke_option(with, n, s, &ms), 1);
        CHECK_EQ(ms, 4000);
        pf_put32(opt + 4, 1);
        CHECK_EQ(pf_invoke_option(with, n, s, &ms), -1);   // the flags word is reserved
        CHECK_EQ(pf_invoke_option(with + 4, n, s, &ms), 0);   // a longer structure: no option
        CHECK_EQ(pf_invoke_option(with - 4, n, s, &ms), 0);   // padding after the args: no option
        CHECK_EQ(pf_invoke_option(16 + (uint64_t)n * 24 - 1, n, s, &ms), -1);   // too short for the args
    }
    // dspqueue's wait_signal exactly as the port sends it: sc MAKE(0, 6, 0, 1), one 4-byte output on the stack,
    // timeout 0 (48 bytes)
    fill(1);
    pf_put32(s + 40, 0);
    pf_put32(s + 44, 0);
    ms = 7;
    CHECK_EQ(pf_invoke_option(48, 1, s, &ms), 1);
    CHECK_EQ(ms, 0);
    fill(33);
    CHECK_EQ(pf_invoke_option(16 + 32 * 24 + 8, 33, s, &ms), -1);   // over the kernel's arg bound
    CHECK_EQ(pf_invoke_option(16 + 32 * 24 + 8, 33, s, nullptr), -1);
    fill(0);
    CHECK_EQ(pf_invoke_option(16, 0, s, nullptr), 0);
    // mem_map's request (the mainline fastrpc_req_mem_map): the fd is the buffer's handle, the flags are the
    // caller's and reach the DSP as they are (2 MAP_FD, 3 MAP_FD_DELAYED, 0x103 its extended form, 16 NOMAP), and
    // the page is the buffer's own DSP address with the asked length's span.
    for (const uint32_t flags : {2u, 3u, 0x103u, 16u}) {
        uint8_t req[32], pages[16], rsp[8] = {};
        PfWireArg args[4];
        const uint32_t sc = pf_memmap_build(req, pages, rsp, args, 1, 7, 0, flags, 0, pf_dsp_addr(PF_BANK, 0x9d210800), 0x1800);
        CHECK_EQ(sc, pf_sc(PF_RMID_INIT_MEM_MAP, 3, 1));
        CHECK_EQ(pf_get32(req), 1);                     // the forward session's client id
        CHECK_EQ(pf_get32(req + 4), 7);                 // fd: the buffer's handle
        CHECK_EQ(pf_get32(req + 8), 0);                 // offset
        CHECK_EQ(pf_get32(req + 12), flags);
        CHECK_EQ(pf_get64(req + 16), 0);                // vaddrin
        CHECK_EQ(pf_get32(req + 24), 16);               // num
        CHECK_EQ(pf_get64(pages), pf_dsp_addr(PF_BANK, 0x9d210000));
        CHECK_EQ(pf_get64(pages + 8), 0x2000);
        CHECK_EQ(args[3].output, 1);
        CHECK_EQ(args[3].length, 8);
    }
    // mem_unmap's request: the fd and the DSP's own address, with the length that was registered
    {
        uint8_t req[24];
        PfWireArg args[1];
        const uint32_t sc = pf_memunmap_build(req, args, 1, 7, 0x19d230000ull, 0x1800);
        CHECK_EQ(sc, pf_sc(PF_RMID_INIT_MEM_UNMAP, 1, 0));
        CHECK_EQ(pf_get32(req), 1);
        CHECK_EQ(pf_get32(req + 4), 7);
        CHECK_EQ(pf_get64(req + 8), 0x19d230000ull);
        CHECK_EQ(pf_get64(req + 16), 0x1800);
    }
    CHECK_EQ(PF_INVOKE_HEADER_BYTES + PF_INVOKE_MAX_ARGS * PF_INVOKE_ARG_BYTES, 784);   // the fixed structure
}

// ---- the user client's dispatch: one table entry per selector (pad2 12-19: the table base was handed to
// IOUserClient::externalMethod, which ran entry 0 (invoke) for every selector: each ALLOC answered 0xe00002c2) ----
static void dispatch_table(void)
{
    struct Entry { int id; };
    const Entry table[PF_UC_METHOD_COUNT] = {{0}, {1}, {2}, {3}, {4}, {5}, {6}, {-7}, {8}, {9}};
    for (uint32_t sel = 0; sel < PF_UC_METHOD_COUNT; ++sel) {
        const Entry *e = pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, sel);
        if (sel == PF_UC_SEL_RESERVED7) { CHECK_EQ(e == nullptr, true); continue; }
        CHECK_EQ(e == &table[sel], true);           // the selector's own entry, never the table base
        CHECK_EQ(e->id, (int)sel);
    }
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, PF_UC_METHOD_COUNT) == nullptr, true);
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, 0xffffffffu) == nullptr, true);
    CHECK_EQ(pf_uc_dispatch_entry(table, 8, PF_UC_SEL_MEM_MAP) == nullptr, true);   // a short table: never past its end
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, PF_UC_SEL_ALLOC)->id, 1);
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, PF_UC_SEL_MEM_MAP)->id, 8);
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, PF_UC_SEL_MEM_UNMAP)->id, 9);
    CHECK_EQ(PF_UC_SEL_MEM_MAP, 8u);                // the userland's numbers (cdsprpc_darwin.h)
    CHECK_EQ(PF_UC_SEL_MEM_UNMAP, 9u);
}

// ---- the Step 78 review's three: the owner's death ends the wait, a closing client keeps MEM_MAP pages, and a
// second wait-form invoke on one connection is served ----
static void owner_death_wait(void)
{
    // The slice rule. A reply (woken) never ends it by itself; a timed-out or interrupted slice ends it on the abort
    // word, the driver's stop or the owner's death; a signal's interruption (owner alive) keeps it waiting.
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_WOKEN, true, true, true), false);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, false, false, false), false);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, true, false, false), true);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, false, true, false), true);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, false, false, true), true);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_INTERRUPTED, false, false, true), true);    // the review's P1 shape
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_INTERRUPTED, false, false, false), false);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_INTERRUPTED, true, false, false), true);

    // The failing shape end to end: a dspqueue receive thread parked in an unlimited wait on an idle queue (the DSP
    // never answers); its process is killed after 3 slices, clientClose never arrives (XNU delivers it only after
    // the dying task's threads are gone). The wait must end at the first slice after the kill, as a timeout (the
    // DETACH path), not run until the loop's safety bound.
    const uint64_t ctx = 0x1234;
    PfReply reply{ctx, 0, false};
    const uint32_t abortWord = 0;
    unsigned slices = 0;
    bool killed = false;
    const int err = reply.wait([] {return true;}, [] {return false;}, [&] {
        ++slices;
        if (slices == 3) killed = true;
        if (slices > 1000) return true;                          // the test's own bound, never the driver's
        const PfSliceWake wake = killed ? PF_SLICE_INTERRUPTED : PF_SLICE_TIMED_OUT;
        return pf_wait_slice_ends(wake, abortWord != 0, false, killed);
    });
    CHECK_EQ(err, ETIMEDOUT);
    CHECK_EQ(slices, 3u);
    // A late reply still wins over the owner's death in the same slice (the reply is published under the lock).
    PfReply late{ctx, 0, false};
    CHECK_EQ(late.wait([] {return true;}, [] {return false;}, [&] {
        late.complete(ctx, 5);
        return pf_wait_slice_ends(PF_SLICE_INTERRUPTED, false, false, true);
    }), 0);
    CHECK_EQ(late.value, 5);

    // Step 79 review P1: a finite limit (a large one: 1e9 ticks away) with the owner killed after 3 slices ends at the
    // fourth slice, not at the limit; each slice is capped at the deadline; a deadline passed in a quiet slice expires
    // the wait (ETIMEDOUT), while a reply in that slice still wins.
    CHECK_EQ(pf_wait_slice_deadline(500, true, 1000000000ull), 500u);
    CHECK_EQ(pf_wait_slice_deadline(500, true, 200), 200u);
    CHECK_EQ(pf_wait_slice_deadline(500, false, 0), 500u);
    CHECK_EQ(pf_wait_slice_expired(false, true, 999, 1000), false);
    CHECK_EQ(pf_wait_slice_expired(false, true, 1000, 1000), true);
    CHECK_EQ(pf_wait_slice_expired(false, false, 5000, 0), false);
    CHECK_EQ(pf_wait_slice_expired(true, true, 0, 1000), true);
    {
        PfReply finite{ctx, 0, false};
        uint64_t now = 0;
        const uint64_t limit = 1000000000ull;
        unsigned n = 0;
        bool dead = false;
        CHECK_EQ(finite.wait([] {return true;}, [] {return false;}, [&] {
            ++n;
            if (n == 4) dead = true;
            if (n > 1000) return true;
            now = pf_wait_slice_deadline(now + 500, true, limit);
            const PfSliceWake wake = dead ? PF_SLICE_INTERRUPTED : PF_SLICE_TIMED_OUT;
            return pf_wait_slice_expired(pf_wait_slice_ends(wake, false, false, dead), true, now, limit);
        }), ETIMEDOUT);
        CHECK_EQ(n, 4u);
        CHECK(now < limit);
        PfReply quiet{ctx, 0, false};
        now = 0; n = 0;
        CHECK_EQ(quiet.wait([] {return true;}, [] {return false;}, [&] {
            ++n;
            if (n > 1000) return true;
            now = pf_wait_slice_deadline(now + 500, true, 1200);
            return pf_wait_slice_expired(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, false, false, false), true, now, 1200);
        }), ETIMEDOUT);
        CHECK_EQ(n, 3u);
        CHECK_EQ(now, 1200u);
        PfReply answered{ctx, 0, false};
        CHECK_EQ(answered.wait([] {return true;}, [] {return false;}, [&] {
            answered.complete(ctx, 7);
            return pf_wait_slice_expired(false, true, 1200, 1200);
        }), 0);
        CHECK_EQ(answered.value, 7);
    }

    // The close's buffer rule: a MEM_MAP registration (dspqueue's state and queue buffers) is kept for the PD, with
    // or without a remote-heap map; a remote-heap map alone goes back through INIT_MUNMAP; a plain buffer is freed.
    CHECK_EQ(pf_uc_release_action(0, 1), PF_UC_RELEASE_KEEP);
    CHECK_EQ(pf_uc_release_action(0xc0000000ull, 1), PF_UC_RELEASE_KEEP);
    CHECK_EQ(pf_uc_release_action(0xc0000000ull, 0), PF_UC_RELEASE_MUNMAP);
    CHECK_EQ(pf_uc_release_action(0, 0), PF_UC_RELEASE_FREE);

    // The wait-form slots: dspqueue's receive thread holds the first for the life of the process; a second and a
    // third caller are served (each with a scratch of its own), never refused, and never share the cached one.
    PfUcWaitSlots slots = {false, 0};
    CHECK_EQ(slots.acquire(), true);                 // receive thread: the cached scratch
    CHECK_EQ(slots.acquire(), false);                // second caller: its own scratch
    CHECK_EQ(slots.acquire(), false);
    CHECK_EQ(slots.inFlight, 3u);
    slots.release(false);
    CHECK_EQ(slots.cachedBusy, true);                // the receive thread still holds the cached one
    CHECK_EQ(slots.acquire(), false);
    slots.release(false);
    slots.release(false);
    slots.release(true);
    CHECK_EQ(slots.cachedBusy, false);
    CHECK_EQ(slots.inFlight, 0u);
    CHECK_EQ(slots.acquire(), true);                 // the cached scratch serves again once free
    slots.release(true);
}

// ---- a client's leftovers on the shared PD (12-20, pad2 RAM boots 1 and 4: after a SIGKILLed dspqueue client the next
// dspqueue_create answered 0x8000040e). PfUcRemoteTrack records what the client opened and created from its own
// successful invokes; clientClose replays plan() and retains unproven registrations.
static void remote_track(void)
{
    PfUcRemoteTrack t = {};
    const char dq[] = "file:///libdspqueue_rpc_skel.so?dspqueue_rpc_skel_handle_invoke&_modver=1.0&_dom=cdsp";
    const char htp[] = "file:///libggml-htp-v79.so?htp_iface_skel_handle_invoke&_modver=1.0";
    uint32_t primIn[2] = {0, 256};
    uint32_t rout[2] = {0, 0};
    uint8_t dlerr[256] = {};
    auto open = [&](const char *name, uint32_t handle, uint32_t err) {
        primIn[0] = (uint32_t)strlen(name) + 1;
        rout[0] = handle;
        rout[1] = err;
        const uint8_t *buf[4] = {(const uint8_t *)primIn, (const uint8_t *)name, (const uint8_t *)rout, dlerr};
        const uint64_t len[4] = {8, strlen(name) + 1, 8, 256};
        t.note(0, pf_sc(0, 2, 2), buf, len, 4);
    };
    auto close = [&](uint32_t handle, uint32_t err = 0) {
        uint32_t in[2] = {handle, 256};
        const uint8_t *buf[3] = {(const uint8_t *)in, (const uint8_t *)&err, dlerr};
        const uint64_t len[3] = {8, 4, 256};
        t.note(0, pf_sc(1, 1, 2), buf, len, 3);
    };
    auto create = [&](uint32_t handle, uint64_t id) {
        uint8_t in[12] = {};
        const uint8_t *buf[2] = {in, (const uint8_t *)&id};
        const uint64_t len[2] = {12, 8};
        t.note(handle, pf_sc(3, 1, 1), buf, len, 2);
    };
    auto destroy = [&](uint32_t handle, uint64_t id) {
        const uint8_t *buf[1] = {(const uint8_t *)&id};
        const uint64_t len[1] = {8};
        t.note(handle, pf_sc(4, 1, 0), buf, len, 1);
    };
    PfUcRemoteTrack::Step s[16];
    // the killed holder's shape: the dspqueue handle open, one queue created, nothing closed
    open(dq, 2966832, 0);
    create(2966832, 0x400000000ull);
    CHECK(t.nHandles == 1 && t.handles[0].dspqueue && t.nQueues == 1);
    uint32_t n = t.plan(s, 16);
    CHECK(n == 3);
    CHECK(s[0].kind == PfUcRemoteTrack::CANCEL && s[0].handle == 2966832);
    CHECK(s[1].kind == PfUcRemoteTrack::DESTROY && s[1].id == 0x400000000ull);
    CHECK(s[2].kind == PfUcRemoteTrack::CLOSE && s[2].handle == 2966832);
    close(2966832, 0x8000040eu);
    CHECK_EQ(t.nHandles, 1);
    CHECK_EQ(t.nQueues, 1);

    // A shared fake PD sees the old wait and queue even after the owning CPU client is gone.
    // A second create returns the observed DSP error until the importer, wait, queue and interface are closed.
    open(htp, 7000, 0);
    bool imported = true, waiting = true, queue = true, state = true;
    const auto nextCreate = [&] {return queue || state ? 0x8000040eu : 0;};
    CHECK_EQ(nextCreate(), 0x8000040eu);
    n = t.plan(s, 16);
    CHECK_EQ(n, 4);
    for (uint32_t i = 0; i < n; ++i) {
        PfUcCloseCall call{};
        call.build(s[i]);
        CHECK_EQ(pf_uc_release_action(0, 1), PF_UC_RELEASE_KEEP);
        if (!call.handle && call.sc == pf_sc(1, 1, 2)) {
            CHECK_EQ(call.count, 3);
            CHECK_EQ(call.args[0].length, 8);
            CHECK_EQ(call.args[1].length, 4);
            CHECK_EQ(call.args[2].length, 256);
            CHECK(call.args[1].output && call.args[2].output);
            const uint32_t h = pf_get32(call.args[0].bounce);
            CHECK_EQ(pf_get32(call.args[0].bounce + 4), 256);
            if (h == 7000) imported = false;
            if (h == 2966832 && !queue && !waiting) state = false;
        } else if (call.handle == 2966832 && call.sc == pf_sc(7, 0, 0)) {
            CHECK_EQ(call.count, 0);
            waiting = false;
        } else if (call.handle == 2966832 && call.sc == pf_sc(4, 1, 0)) {
            CHECK_EQ(call.count, 1);
            CHECK_EQ(call.args[0].length, 8);
            if (!waiting && !imported && pf_get64(call.args[0].bounce) == 0x400000000ull) queue = false;
        } else {
            CHECK(false);
        }
    }
    CHECK_EQ(nextCreate(), 0);
    close(7000);
    // a proper close leaves nothing: destroy, then the remotectl close
    destroy(2966832, 0x400000000ull);
    CHECK(t.nQueues == 0);
    close(2966832);
    CHECK(t.nHandles == 0 && t.plan(s, 16) == 0);
    // an HTP session (not a queue handle): only its close; a create-shaped call on it records no queue
    open(htp, 7000, 0);
    create(7000, 5);
    CHECK(t.nHandles == 1 && !t.handles[0].dspqueue && t.nQueues == 0);
    n = t.plan(s, 16);
    CHECK(n == 1 && s[0].kind == PfUcRemoteTrack::CLOSE && s[0].handle == 7000);
    // a failed open (dlerror code) and a handle 0 are not recorded; a repeated handle once; closing an unknown is a no-op
    open(dq, 9000, 0x80000406u);
    open(dq, 0, 0);
    open(htp, 7000, 0);
    close(4242);
    CHECK(t.nHandles == 1);
    // the queue rows go with their handle's close
    open(dq, 11, 0);
    create(11, 1);
    create(11, 2);
    close(11);
    CHECK(t.nQueues == 0 && t.nHandles == 1);
    // the tables' bounds: past them counted, never written out of range
    PfUcRemoteTrack full = {};
    t = full;
    for (uint32_t h = 1; h <= PF_UC_TRACK_HANDLES + 3; ++h) open(dq, h, 0);
    CHECK(t.nHandles == PF_UC_TRACK_HANDLES && t.dropped == 3);
    for (uint64_t q = 1; q <= PF_UC_TRACK_QUEUES + 2; ++q) create(1, q);
    CHECK(t.nQueues == PF_UC_TRACK_QUEUES && t.dropped == 5);
    CHECK(t.plan(s, 16) == 16);   // the cap holds
    // a mapped arg (nullptr) or a short reply records nothing
    t = full;
    const uint8_t *none[4] = {nullptr, nullptr, nullptr, nullptr};
    const uint64_t lens[4] = {8, 8, 8, 8};
    t.note(0, pf_sc(0, 2, 2), none, lens, 4);
    CHECK(t.nHandles == 0);

    // llama returns 0 from main with a started HTP importer, a live queue and a parked receive thread.
    // The next llama session uses the same DSP PD. Its queue init fails while any old state survives.
    bool pdQueueState = false;
    for (uint64_t session = 1; session <= 2; ++session) {
        auto nextInit = [&] {return pdQueueState ? 0x8000040eu : 0;};
        CHECK_EQ(nextInit(), 0);
        pdQueueState = true;
        t = {};
        constexpr uint32_t queueHandle = 2966832, htpHandle = 7000;
        const uint64_t queueId = 0x400000000ull + session;
        open(dq, queueHandle, 0);
        create(queueHandle, queueId);
        t.noteWait(queueHandle, pf_sc(6, 0, 1));
        open(htp, htpHandle, 0);
        uint8_t start[48] = {};
        const uint8_t *const startArgs[] = {start};
        const uint64_t startLengths[] = {sizeof start};
        pf_put64(start + 8, queueId);
        t.note(htpHandle, pf_sc(2, 1, 0), startArgs, startLengths, 1);

        // Task exit removes the CPU owner. The DSP never sees a userland stop, destroy, or close.
        bool processing = true, htpOpen = true, waiting = true, queue = true;
        CHECK_EQ(nextInit(), 0x8000040eu);
        n = t.plan(s, 16);
        CHECK_EQ(n, 5);
        uint32_t teardownFailures = 0;
        for (uint32_t i = 0; i < n; ++i) {
            PfUcCloseCall call{};
            call.build(s[i]);
            if (call.handle == htpHandle && call.sc == pf_sc(3, 0, 0) && call.count == 0) {
                processing = false;
            } else if (call.handle == 0 && call.sc == pf_sc(1, 1, 2) && call.count == 3) {
                const uint32_t target = pf_get32(call.args[0].bounce);
                if (target == htpHandle && !processing) htpOpen = false;
                else if (target == queueHandle && !queue && !waiting) pdQueueState = false;
                else ++teardownFailures;
            } else if (call.handle == queueHandle && call.sc == pf_sc(7, 0, 0) && call.count == 0) {
                waiting = false;
            } else if (call.handle == queueHandle && call.sc == pf_sc(4, 1, 0) && call.count == 1 &&
                       pf_get64(call.args[0].bounce) == queueId && !processing && !htpOpen && !waiting) {
                queue = false;
            } else {
                ++teardownFailures;
            }
        }
        CHECK_EQ(teardownFailures, 0);
        CHECK_EQ(nextInit(), 0);
        CHECK_EQ(pf_uc_release_action(0, 1, t.mayUnmap(teardownFailures)), PF_UC_RELEASE_MEMUNMAP);
        CHECK_EQ(pf_uc_release_action(0, 1, t.mayUnmap(teardownFailures + 1)), PF_UC_RELEASE_KEEP);
        t.note(htpHandle, pf_sc(3, 0, 0), nullptr, nullptr, 0);
        CHECK_EQ(t.plan(s, 16), 4);  // an explicit HTP stop needs no second stop
        t.noteWait(htpHandle, pf_sc(5, 1, 0));
        CHECK_EQ(pf_uc_release_action(0, 1, t.mayUnmap(0)), PF_UC_RELEASE_KEEP);
    }
}

// ---- IOKit's default locking (pad2 12-19 RAM boot 3, a spindump): XNU puts every external method under the
// client's read lock and IOConnectMapMemory64 / the client's death under its write lock unless the client sets
// IOUserClientDefaultLocking to false, so the parked wait form blocked the queue's next rpcmem map and SIGKILL. The
// user client must opt out in initWithTask (read right after newUserClient). A source contract: XNU is not on the host.
static void default_locking_off(void)
{
    std::string path = __FILE__;
    path = path.substr(0, path.find_last_of('/') + 1) + "../PianoFastrpcUserClient.cpp";
    FILE *f = fopen(path.c_str(), "r");
    CHECK(f != nullptr);
    if (!f) return;
    std::string text;
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, got);
    fclose(f);
    const size_t init = text.find("PianoFastrpcUserClient::initWithTask(task_t owningTask");
    const size_t end = init == std::string::npos ? init : text.find("\n}\n", init);
    CHECK(init != std::string::npos && end != std::string::npos);
    if (init == std::string::npos || end == std::string::npos) return;
    const std::string body = text.substr(init, end - init);
    CHECK(body.find("setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse)") != std::string::npos);
    // and nothing turns it back on
    CHECK(text.find("kIOUserClientDefaultLockingKey, kOSBooleanTrue") == std::string::npos);
    // (12-20) the leftovers' cleanup is wired: clientClose runs closeRemote before the buffers go, and the ordinary
    // invoke records what succeeded (remote_track tests what they do)
    const size_t close = text.find("IOReturn PianoFastrpcUserClient::clientClose() {");
    const size_t closeEnd = close == std::string::npos ? close : text.find("\n}\n", close);
    CHECK(close != std::string::npos && closeEnd != std::string::npos);
    if (close != std::string::npos && closeEnd != std::string::npos) {
        const std::string c = text.substr(close, closeEnd - close);
        const size_t cr = c.find("const bool remoteQuiesced = closeRemote();");
        const size_t rb = c.find("pf_uc_release_buffers(this, remoteQuiesced);");
        CHECK(cr != std::string::npos && rb != std::string::npos && cr < rb);
    }
    CHECK(text.find("if (!rc && !out.retval) noteRemote(self->fRemote, in, scratch);") != std::string::npos);
}

static void wait_send_order()
{
    std::string path = __FILE__;
    path = path.substr(0, path.find_last_of('/') + 1) + "../PianoFastrpc.cpp";
    FILE *f = fopen(path.c_str(), "r");
    CHECK(f != nullptr);
    if (!f) return;
    std::string text;
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, got);
    fclose(f);
    const auto send = text.find("const int sent = !closed && channelReady() ? piano_cdsp_glink_send");
    const auto lock = text.rfind("if (abort) IOLockLock(gUserLock);", send);
    const auto check = text.rfind("const bool closed = abort && __atomic_load_n(abort, __ATOMIC_ACQUIRE);", send);
    const auto unlock = text.find("if (abort) IOLockUnlock(gUserLock);", send);
    const auto wait = text.find("err = reply.wait(", send);
    CHECK(lock < check && check < send && send < unlock && unlock < wait && wait != std::string::npos);
    CHECK(text.find("wired = allocateDma(size, range);") != std::string::npos);
    CHECK(text.find("if (allocation) returnDma(allocation, backing.bytes);") != std::string::npos);
    CHECK(text.find("const bool released = acknowledged || gPdExitNotified;") != std::string::npos);
    CHECK(text.find("if (!gRetirePool || gPool.used_bytes)") != std::string::npos);
    CHECK(text.find("if (idle) releaseIdlePool();") != std::string::npos);
    const auto release = text.find("void pf_uc_release_buffers(");
    const auto unmap = text.find("pf_uc_memunmap(owner, handle, buffer.mapFdVa, &dspStatus)", release);
    const auto keep = text.find("continue;", unmap);
    const auto freeBuffer = text.find("pf_uc_free_buffer(owner, handle);", release);
    CHECK(release < unmap && unmap < keep && keep < freeBuffer && freeBuffer != std::string::npos);
}

// ---- the pool's lifetime ----
static void pool(void)
{
    PfPool p;
    pf_pool_init(&p, 0x9d200000, 0x1900000);
    CHECK_EQ(p.free[0].len, 0x1900000ull);
    // two allocations: the serve arena 128 KiB, then 4 KiB; page-rounded sizes
    uint64_t b1 = 0, b2 = 0;
    const int64_t a1 = pf_pool_alloc(&p, PF_SERVE_BYTES, &b1);
    CHECK(a1 >= 0);
    CHECK_EQ(b1, 0x20000ull);
    CHECK_EQ(a1, 0);
    const int64_t a2 = pf_pool_alloc(&p, 100, &b2);
    CHECK(a2 >= 0);
    CHECK_EQ(b2, 0x1000ull);
    CHECK_EQ(a2, 0x20000);
    CHECK(pf_pool_holds(&p, (uint64_t)a2, 0x1000));
    CHECK(pf_pool_holds(&p, (uint64_t)a1, 0x1000));       // the arena's first page is allocated
    CHECK(pf_pool_holds(&p, (uint64_t)a1, PF_SERVE_BYTES));
    CHECK(pf_pool_holds(&p, (uint64_t)a2, 0x1000));
    CHECK(!pf_pool_holds(&p, (uint64_t)a2, b2 * 2));
    CHECK_S(pf_pool_free(&p, (uint64_t)a2, b2 * 2), -1);
    CHECK_S(pf_pool_free(&p, (uint64_t)a2, UINT64_MAX), -1);
    CHECK(pf_pool_holds(&p, (uint64_t)a2, b2));
    // free both, then one big allocation takes the whole pool back
    CHECK_S(pf_pool_free(&p, (uint64_t)a2, b2), 0);
    CHECK_S(pf_pool_free(&p, (uint64_t)a1, b1), 0);
    CHECK_EQ(p.blocks, 1);
    uint64_t whole = 0;
    const int64_t a3 = pf_pool_alloc(&p, 0x1900000, &whole);
    CHECK(a3 >= 0);
    CHECK_EQ(whole, 0x1900000ull);
    CHECK(pf_pool_free(&p, (uint64_t)a3, whole) == 0);
    // exhaustion and the error paths
    CHECK_S(pf_pool_alloc(&p, 0x1900001, &whole), -3);
    CHECK_S(pf_pool_alloc(&p, 0, &whole), -2);
    pf_pool_init(&p, 0x1000, 0x1000);
    CHECK_S(pf_pool_alloc(&p, 0x2000, &whole), -3);
    CHECK_S(pf_pool_alloc(&p, 0x1000, &whole), 0);
    CHECK_S(pf_pool_alloc(&p, 0x1000, &whole), -1);
    CHECK_EQ(p.failed, 1);
    CHECK_S(pf_pool_free(&p, 0, 0x1000), 0);
    CHECK_S(pf_pool_free(&p, 0, 0x1000), -1);             // double free refused
    CHECK_S(pf_pool_free(&p, 0x500, 0x1000), -1);         // misaligned/unknown refused
    // the free-list's capacity
    pf_pool_init(&p, 0, 0x400000);
    uint64_t off[PF_POOL_MAX_BLOCKS];
    unsigned made;
    for (made = 0; made < PF_POOL_MAX_BLOCKS; ++made) {
        const int64_t a = pf_pool_alloc(&p, 0x10000, nullptr);
        if (a < 0) break;
        off[made] = (uint64_t)a;
    }
    CHECK_EQ(made, PF_POOL_MAX_BLOCKS);
    for (unsigned i = 0; i < made; ++i) CHECK(pf_pool_free(&p, off[i], 0x10000) == 0);
    CHECK_EQ(p.blocks, 1);                                 // full coalescing back to one block
    CHECK_EQ(p.used_bytes, 0);
    // the high water mark
    pf_pool_init(&p, 0, 0x100000);
    const int64_t x = pf_pool_alloc(&p, 0x80000, nullptr);
    CHECK(x >= 0);
    CHECK_EQ(p.high_water, 0x80000ull);
}

static void user_dma_growth()
{
    PfPool handoff{};
    pf_pool_init(&handoff, 0xd1000000, PF_POOL_BYTES);
    CHECK(pf_pool_alloc(&handoff, 0x1630000, nullptr) >= 0);  // the measured 22.2 MiB high water
    PfDmaBudget budget{};
    pf_dma_budget_init(&budget, 16ull << 30);
    CHECK_EQ(budget.limit, 2ull << 30);
    constexpr uint64_t model = 380ull << 20;
    const uint64_t requests[] = {9792000, 7618560, model};
    uint64_t charged = 0;
    uint64_t pa = 0x80000000;
    for (const auto request : requests) {
        const uint64_t bytes = pf_dma_allocation_bytes(request);
        CHECK(bytes >= request && bytes - request < PF_POOL_ALIGN);
        CHECK(pf_pool_alloc_user(&handoff, bytes, nullptr) < 0);
        CHECK(pf_dma_budget_charge(&budget, bytes));
        CHECK(pf_dma_range_ok({pa, bytes}));
        uint8_t req[32], pages[16], rsp[8] = {};
        PfWireArg args[4];
        CHECK_EQ(pf_memmap_build(req, pages, rsp, args, 1, 42, 0, PF_MAP_FD, 0, pf_dsp_addr(PF_BANK, pa), request),
                 pf_sc(PF_RMID_INIT_MEM_MAP, 3, 1));
        CHECK_EQ(pf_get64(pages), pf_dsp_addr(PF_BANK, pa));
        CHECK_EQ(pf_get64(pages + 8), bytes);
        pa += bytes;
        charged += bytes;
    }
    CHECK_EQ(budget.used, charged);
    CHECK_EQ(budget.high_water, charged);
    CHECK(pf_dma_budget_charge(&budget, budget.limit - charged));
    CHECK(!pf_dma_budget_charge(&budget, PF_POOL_ALIGN));
    CHECK_EQ(budget.used, budget.limit);
    pf_dma_budget_return(&budget, budget.limit - charged);  // VM could not supply the reserved run
    CHECK_EQ(budget.used, charged);
    CHECK_EQ(budget.high_water, budget.limit);
    for (const auto request : requests)
        pf_dma_budget_return(&budget, pf_dma_allocation_bytes(request));
    CHECK_EQ(budget.used, 0);

    pf_dma_budget_init(&budget, UINT64_MAX);
    CHECK_EQ(budget.limit, PF_DMA_LIMIT - PF_POOL_ALIGN);
    CHECK_EQ(pf_dma_allocation_bytes(UINT64_MAX), 0);
    CHECK_EQ(pf_dma_allocation_bytes(UINT32_MAX), 0);
    CHECK_EQ(pf_dma_allocation_bytes(PF_DMA_LIMIT - PF_POOL_ALIGN), PF_DMA_LIMIT - PF_POOL_ALIGN);
    CHECK(pf_dma_range_ok({PF_DMA_LIMIT - PF_POOL_ALIGN, PF_POOL_ALIGN}));
    CHECK(!pf_dma_range_ok({PF_DMA_LIMIT - PF_POOL_ALIGN, 2 * PF_POOL_ALIGN}));

    // User allocations can fill the data portion but must leave the management path able to unmap it.
    pf_pool_init(&handoff, 0xd1000000, 8 * PF_POOL_ALIGN);
    CHECK_EQ(pf_pool_alloc_user(&handoff, 4 * PF_POOL_ALIGN, nullptr), 0);
    CHECK(pf_pool_alloc_user(&handoff, 1, nullptr) < 0);
    for (unsigned i = 0; i < 4; ++i) CHECK(pf_pool_alloc(&handoff, 512, nullptr) >= 0);
    CHECK(pf_pool_alloc(&handoff, 512, nullptr) < 0);
}

// ---- the reverse file service against a memory backend ----
struct MemFile {const char *name; const uint8_t *bytes; uint64_t size;};
// A short file for exercising EOF and reopening across client connections.
static const uint8_t gCalculator[1520] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
static const MemFile gMemFiles[] = {
    {"libc++.so.1", (const uint8_t *)"CXXCONTENT", 10},
    {"hello_skel.so", (const uint8_t *)"HELLOSKEL", 9},
    {"libcalculator_skel.so", gCalculator, sizeof gCalculator},
};
struct MemState {
    int opens, reads, closes, fail_next;
    // the heap backend's record: what memunmap was asked to release, and whether it proves it
    int heapUnmaps, keepHeapUnmaps, heapFrees, wiredAttempts;
    uint64_t lastHeapVaddr, lastHeapOff, lastHeapBytes, wiredBytes;
    uint64_t nextPa = 0x9d230000;
    PfPool *handoff = nullptr;
    bool noWired = false;
    PfHeapMapResult mapResult = PF_HEAP_MAPPED;
};

static int memOpen(void *ctx, const char *path, void **fh, uint64_t *size) {
    MemState *s = static_cast<MemState *>(ctx);
    s->opens++;
    if (s->fail_next) {s->fail_next = 0; return 2;}
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (const MemFile &f : gMemFiles) {
        if (!strcmp(base, f.name)) {
            *fh = (void *)&f;
            *size = f.size;
            return 0;
        }
    }
    return 1;
}
static int memRead(void *ctx, void *fh, uint64_t offset, uint8_t *to, uint32_t n) {
    MemState *s = static_cast<MemState *>(ctx);
    s->reads++;
    const MemFile *f = static_cast<const MemFile *>(fh);
    if (!f || offset + n > f->size) return 5;
    memcpy(to, f->bytes + offset, n);
    return 0;
}
static void memClose(void *ctx, void *fh) {
    MemState *s = static_cast<MemState *>(ctx);
    s->closes++;
    (void)fh;
}
static const char *memGetenv(void *, const char *name) {
    return !strcmp(name, "ADSP_LIBRARY_PATH") ? "/npu" : nullptr;
}
static void memPrint(void *ctx, const char *bytes, uint32_t n) {
    MemState *s = static_cast<MemState *>(ctx);
    (void)n;
    printf("    dsp prints: %s\n", bytes);
    s->opens += 100;   // a marker: the print reached us
}
// The model has independently wired backing and the real handoff suballocator.
static PfHeapMap *memHeapAlloc(void *ctx, uint64_t bytes, int grow) {
    auto &s = *static_cast<MemState *>(ctx);
    if (grow) {
        ++s.wiredAttempts;
        if (s.noWired) return nullptr;
        const uint64_t pa = s.nextPa;
        s.nextPa += bytes;
        s.wiredBytes += bytes;
        return new PfHeapMap{nullptr, &s, pa, bytes, 0, 0};
    }
    if (!s.handoff) return nullptr;
    const int64_t off = pf_pool_alloc(s.handoff, bytes, nullptr);
    if (off < 0) return nullptr;
    return new PfHeapMap{nullptr, nullptr, s.handoff->base + (uint64_t)off, bytes, 0, 0};
}
static PfHeapMapResult memHeapMap(void *ctx, PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    s.reads += 1000;
    span->dsp_vaddr = (1ull << 32) | span->pa;
    return s.mapResult;
}
static int memHeapUnmap(void *ctx, const PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    ++s.heapUnmaps;
    s.lastHeapVaddr = span->dsp_vaddr;
    s.lastHeapOff = span->pa - 0x9d230000;
    s.lastHeapBytes = span->bytes;
    return s.keepHeapUnmaps ? PF_UNMAP_KEPT : PF_UNMAP_RELEASED;
}
static void memHeapFree(void *ctx, PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    ++s.heapFrees;
    if (span->memory) s.wiredBytes -= span->bytes;
    else CHECK_EQ(pf_pool_free(s.handoff, span->pa - s.handoff->base, span->bytes), 0);
    delete span;
}
static const PfHeapOps memHeapOps = {memHeapAlloc, memHeapMap, memHeapUnmap, memHeapFree};

/* The DSP's call blob: one in buffer = [u32 len][pad to 8][the len bytes], then the out lengths (4 bytes each).
 * These helpers are the builder side of exactly what pf_serve_unpack reads. */
static uint32_t blobLen(uint8_t *blob, uint32_t ba, uint32_t len) {
    pf_put32(blob + ba, len);
    return (ba + 4 + 7) & ~7u;              // the data start (the unpack's own alignment)
}
static uint32_t blobData(uint8_t *blob, uint32_t ba, const void *bytes, uint32_t n) {
    memcpy(blob + ba, bytes, n);            // ba is a data start
    return ba + n;
}
static uint32_t blobZeros(uint8_t *blob, uint32_t ba, uint32_t n) {
    memset(blob + ba, 0, n);
    return ba + n;
}
static uint32_t blobOutLen(uint8_t *blob, uint32_t ba, uint32_t out_len) {
    pf_put32(blob + ba, out_len);
    return ba + 4;
}
/* One serve call through a fresh shadow: staged like the kernel stages it. */
struct ServeView {uint8_t shadow[PF_SERVE_SHADOW_BYTES];};
static int32_t serve1(PfServe *c, uint32_t handle, uint32_t sc, uint32_t length, const uint8_t *blob,
                      uint8_t *shadow, PfCall *call) {
    for (uint32_t i = 0; i < length; ++i) shadow[i] = blob[i];
    return pf_serve_call(c, handle, sc, length, shadow, call);
}

/* apps_mem's two calls as the shell sends them (d2-pad2-live-20261217-1605: map64 sc 0x02010100, in 32, out 16;
 * unmap64 sc 0x03010000, in 16). map64 answers the DSP's vadsp. */
static uint64_t heapMap64(PfServe *c, uint32_t rflags, uint64_t asked, int32_t expected) {
    uint8_t m[32] = {0};
    pf_put32(m + 8, rflags);
    pf_put64(m + 24, asked);
    uint8_t blob[64] = {};
    uint32_t ba = 0;
    ba = blobLen(blob, ba, 32); ba = blobData(blob, ba, m, 32);
    ba = blobOutLen(blob, ba, 16);
    ServeView view;
    PfCall call;
    CHECK_S(serve1(c, PF_LOCAL_MEM, pf_sc(2, 1, 1), ba, blob, view.shadow, &call), expected);
    return pf_get64(call.out[0].p + 8);
}
static void heapUnmap64(PfServe *c, uint64_t vaddr, uint64_t len, uint32_t bytes, int32_t expected) {
    uint8_t u[16] = {0};
    pf_put64(u, vaddr);
    pf_put64(u + 8, len);
    uint8_t blob[64] = {};
    uint32_t ba = blobLen(blob, 0, bytes);
    ba = blobData(blob, ba, u, bytes);
    ServeView view;
    PfCall call;
    CHECK_S(serve1(c, PF_LOCAL_MEM, pf_sc(3, 1, 0), ba, blob, view.shadow, &call), expected);
}

static void serve(void)
{
    struct Named {const char *text;};
    MemState mem{};
    const PfFs fs = {&mem, memOpen, memRead, memClose, memGetenv, memPrint, &memHeapOps, nullptr, nullptr};
    PfServe c;
    pf_serve_init(&c, &fs, "/npu");
    CHECK_S(c.result, -1);
    CHECK(c.heap == nullptr);
    PfCall call;
    ServeView view;
    uint8_t blob[256];

    // the next2 framing: the prim-in values and the four mapped args over the arena
    {
        uint8_t arena[PF_SERVE_BYTES] = {0};
        const uint8_t answer[16] = {};
        PfWireArg args[4];
        pf_next2_prepare(arena, pf_dsp_addr(1, 0x9d200000), 0x55, PF_OK, answer, sizeof answer, args);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN), 0x55);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 4), PF_OK);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 8), 0x10);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 12), PF_SERVE_IN_CAPACITY);
        CHECK_EQ(args[0].dsp_addr, pf_dsp_addr(1, 0x9d200000));
        CHECK_EQ(args[1].dsp_addr, pf_dsp_addr(1, 0x9d200000 + PF_SERVE_OUT_BLOB));
        CHECK_EQ(args[1].length, 0x10);
        CHECK_EQ(args[2].dsp_addr, pf_dsp_addr(1, 0x9d200000 + PF_SERVE_PRIM_OUT));
        CHECK_EQ(args[2].output, 1);
        CHECK_EQ(args[3].length, PF_SERVE_IN_CAPACITY);
        CHECK_EQ(args[3].output, 1);
        pf_put32(arena + PF_SERVE_PRIM_OUT, 0x66);
        pf_put32(arena + PF_SERVE_PRIM_OUT + 4, PF_LOCAL_STD);
        pf_put32(arena + PF_SERVE_PRIM_OUT + 8, pf_sc(4, 1, 1));
        pf_put32(arena + PF_SERVE_PRIM_OUT + 12, 12);
        uint32_t rctx = 0, handle = 0, sc = 0, length = 0;
        pf_next2_reply(arena, &rctx, &handle, &sc, &length);
        CHECK_EQ(rctx, 0x66);
        CHECK_EQ(handle, PF_LOCAL_STD);
        CHECK_EQ(sc, pf_sc(4, 1, 1));
        CHECK_EQ(length, 12);
        CHECK_EQ(PF_NEXT2_SC, pf_sc(4, 2, 2));
    }

    // fopen("libc++.so.1", "rb"): a leading 4-byte in[0], then the name, then the mode; one out (an fd word).
    {
        uint8_t name[] = "libc++.so.1";
        uint8_t mode[] = "rb";
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobLen(blob, ba, (uint32_t)sizeof mode); ba = blobData(blob, ba, mode, (uint32_t)sizeof mode);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 3, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(call.in_count, 3);
        CHECK_EQ(call.out_count, 1);
        CHECK(!memcmp(call.in[1].p, name, sizeof name));
        CHECK(!memcmp(call.in[2].p, mode, sizeof mode));
        CHECK_EQ(pf_get32(call.out[0].p), PF_SERVE_FD_BASE);
        CHECK_EQ(mem.opens, 1);
    }
    // fread(fd, 10): the content, then EOF on the second read
    {
        uint8_t req[8];
        pf_put32(req, PF_SERVE_FD_BASE);
        pf_put32(req + 4, 10);
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 8); ba = blobData(blob, ba, req, 8);
        ba = blobOutLen(blob, ba, 8);
        ba = blobOutLen(blob, ba, 10);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(4, 1, 2), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 10);
        CHECK_EQ(pf_get32(call.out[0].p + 4), 0);
        CHECK(!memcmp(call.out[1].p, "CXXCONTENT", 10));
        pf_put32(req + 4, 4);
        ba = 0;
        ba = blobLen(blob, ba, 8); ba = blobData(blob, ba, req, 8);
        ba = blobOutLen(blob, ba, 8);       // out[0]: [n, eof]
        ba = blobOutLen(blob, ba, 4);       // out[1]: the data
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(4, 1, 2), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 0);
        CHECK_EQ(pf_get32(call.out[0].p + 4), 1);
    }
    // fseek(fd, 2, SEEK_SET), ftell, feof, flen, rewind
    {
        uint8_t req[12];
        pf_put32(req, PF_SERVE_FD_BASE);
        pf_put32(req + 4, 2);
        pf_put32(req + 8, 0);
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 12); ba = blobData(blob, ba, req, 12);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(9, 1, 0), ba, blob, view.shadow, &call), PF_OK);
        ba = 0;
        pf_put32(req, PF_SERVE_FD_BASE);
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, req, 4);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(8, 1, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 2);
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, req, 4);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(12, 1, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 0);
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, req, 4);
        ba = blobOutLen(blob, ba, 8);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(10, 1, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get64(call.out[0].p), 10);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(11, 1, 0), ba, blob, view.shadow, &call), PF_OK);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(8, 1, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 0);
    }
    // fclose frees the slot; the fd is dead afterwards
    {
        uint8_t req[4];
        pf_put32(req, PF_SERVE_FD_BASE);
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, req, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(3, 1, 0), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(mem.closes, 1);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(8, 1, 1), ba, blob, view.shadow, &call), PF_EBADPARM);
    }
    // fopen_with_env(ADSP_LIBRARY_PATH, ";", "hello_skel.so", "rb"): in[0] + the four strings
    {
        uint8_t env[] = "ADSP_LIBRARY_PATH", name[] = "hello_skel.so", mode[] = "rb", delim[] = ";";
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof env); ba = blobData(blob, ba, env, (uint32_t)sizeof env);
        ba = blobLen(blob, ba, (uint32_t)sizeof delim); ba = blobData(blob, ba, delim, (uint32_t)sizeof delim);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobLen(blob, ba, (uint32_t)sizeof mode); ba = blobData(blob, ba, mode, (uint32_t)sizeof mode);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(19, 5, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), PF_SERVE_FD_BASE);   // the fclose freed its slot: reused
        uint8_t req[4];
        pf_put32(req, PF_SERVE_FD_BASE);
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, req, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(3, 1, 0), ba, blob, view.shadow, &call), PF_OK);
    }
    // getenv: ADSP_LIBRARY_PATH answers the library path, an unknown name fails
    {
        uint8_t name[] = "ADSP_LIBRARY_PATH";
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobOutLen(blob, ba, 4);
        ba = blobOutLen(blob, ba, 16);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(16, 2, 2), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 5);   // strlen("/npu") + 1
        CHECK(!memcmp(call.out[1].p, "/npu", 5));
        uint8_t unknown[] = "NOT_SET";
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof unknown); ba = blobData(blob, ba, unknown, (uint32_t)sizeof unknown);
        ba = blobOutLen(blob, ba, 4);
        ba = blobOutLen(blob, ba, 16);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(16, 2, 2), ba, blob, view.shadow, &call), PF_EFAILED);
    }
    // stat and fexists of a dsp_a name, then a missing one (the note keeps the first missing path)
    {
        uint8_t name[] = "libc++.so.1";
        uint8_t ext[4];                      // method 31 is the extended form: in[0] carries the real id
        pf_put32(ext, 31);
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, ext, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobOutLen(blob, ba, 96);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(31, 2, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p + 24), 0100444);
        CHECK_EQ(pf_get64(call.out[0].p + 40), 10);
        uint8_t missing[] = "nope.so";
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobData(blob, ba, ext, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof missing); ba = blobData(blob, ba, missing, (uint32_t)sizeof missing);
        ba = blobOutLen(blob, ba, 96);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(31, 2, 1), ba, blob, view.shadow, &call), PF_EFAILED);
        CHECK(!strcmp(c.note, "nope.so"));
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);   // 22 is a plain method: no extension
        ba = blobLen(blob, ba, (uint32_t)sizeof missing); ba = blobData(blob, ba, missing, (uint32_t)sizeof missing);
        ba = blobOutLen(blob, ba, 1);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(22, 2, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(call.out[0].p[0], 0);
    }
    // the DSP's stdout (fputs)
    {
        const char *text = "hello from the dsp\n";
        const uint32_t n = (uint32_t)strlen(text) + 1;
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 2); ba = blobZeros(blob, ba, 2);
        ba = blobLen(blob, ba, n); ba = blobData(blob, ba, text, n);
        const unsigned opens_before = mem.opens;
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(15, 2, 0), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(mem.opens, opens_before + 100);
    }
    // remotectl: apps_std and apps_mem are named, an unknown name answers 5, close answers
    {
        uint8_t name[] = "apps_std";
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobOutLen(blob, ba, 8);
        ba = blobOutLen(blob, ba, PF_SERVE_ERROR_BYTES);
        CHECK_S(serve1(&c, PF_LOCAL_REMOTECTL, pf_sc(0, 2, 2), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), PF_LOCAL_STD);
        CHECK_EQ(pf_get32(call.out[1].p), 0);
        uint8_t unknown[] = "apps_strange";
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof unknown); ba = blobData(blob, ba, unknown, (uint32_t)sizeof unknown);
        ba = blobOutLen(blob, ba, 8);
        ba = blobOutLen(blob, ba, PF_SERVE_ERROR_BYTES);
        CHECK_S(serve1(&c, PF_LOCAL_REMOTECTL, pf_sc(0, 2, 2), ba, blob, view.shadow, &call), 5);
        CHECK_EQ(c.unknown, 1);
        CHECK_EQ(c.unknown_call, c.calls);
        CHECK_EQ(c.unknown_handle, PF_LOCAL_REMOTECTL);
        CHECK_EQ(c.unknown_method, 0);
        CHECK(!strcmp(c.note, "apps_strange"));
        uint8_t memname[] = "apps_mem";
        ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof memname); ba = blobData(blob, ba, memname, (uint32_t)sizeof memname);
        ba = blobOutLen(blob, ba, 8);
        ba = blobOutLen(blob, ba, PF_SERVE_ERROR_BYTES);
        CHECK_S(serve1(&c, PF_LOCAL_REMOTECTL, pf_sc(0, 2, 2), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), PF_LOCAL_MEM);
    }
    // apps_mem's map64: rflags must carry the apps' pages bit, the size is page-rounded, and the answer is the DSP's
    // whole 64-bit address (pad2's d2 run: the shell's fastrpc_mmap_validate refused the 32-bit truncation and
    // answered 0x80000606); unmap64 gives the span back by that address (it was a no-op that leaked the pool)
    {
        uint8_t m[32] = {0};
        pf_put32(m + 8, 0x1000);            // rflags: the application processor gives the pages
        pf_put64(m + 24, 100);              // 100 bytes -> one page
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 32); ba = blobData(blob, ba, m, 32);
        ba = blobOutLen(blob, ba, 16);
        const unsigned reads_before = mem.reads;
        CHECK_S(serve1(&c, PF_LOCAL_MEM, pf_sc(2, 1, 1), ba, blob, view.shadow, &call), PF_OK);
        CHECK_EQ(pf_get64(call.out[0].p), 0);                  // vapps
        CHECK_EQ(pf_get64(call.out[0].p + 8), 0x19d230000ull); // the DSP vaddr, bits 63:32 kept (was 0x9d230000)
        CHECK_EQ(mem.reads, reads_before + 1000);
        CHECK_EQ(c.heap_maps, 1);
        CHECK_EQ(c.heap_used, 0x1000);
        heapMap64(&c, 0, 100, PF_ENOMEMORY);                   // rflags without the apps' pages bit
        CHECK_EQ(c.heap_maps, 1);
        CHECK_EQ(c.heap_used, 0x1000);
        heapUnmap64(&c, 0x19d230000ull, 100, 16, PF_OK);        // the DSP's length is the one it asked for
        CHECK_EQ(mem.heapUnmaps, 1);
        CHECK_EQ(mem.lastHeapVaddr, 0x19d230000ull);
        CHECK_EQ(mem.lastHeapOff, 0);
        CHECK_EQ(mem.lastHeapBytes, 0x1000);                   // we release what we mapped
        CHECK_EQ(c.heap_used, 0);
        CHECK_EQ(c.heap_unmaps, 1);
        // released: never matched again; an address we never handed out releases nothing
        heapUnmap64(&c, 0x19d230000ull, 0x1000, 16, PF_ENOSUCHMAP);
        heapUnmap64(&c, 0x1234, 8, 16, PF_ENOSUCHMAP);
        CHECK_EQ(mem.heapUnmaps, 1);
        const uint64_t v2 = heapMap64(&c, 0x1000, 0x2000, PF_OK);
        CHECK_EQ(v2, 0x19d231000ull);
        CHECK_EQ(c.heap_used, 0x2000);
        heapUnmap64(&c, v2, 0x3000, 16, PF_EBADPARM);          // more than we mapped: refused, the span stays mapped
        heapUnmap64(&c, v2, 0x1000, 8, PF_EBADPARM);           // a request too short to carry the address
        CHECK_EQ(mem.heapUnmaps, 1);
        CHECK_EQ(c.heap_used, 0x2000);
        heapUnmap64(&c, v2, 0x1000, 16, PF_OK);                // the DSP's own (unrounded) length is fine too
        CHECK_EQ(mem.heapUnmaps, 2);
        CHECK_EQ(mem.lastHeapBytes, 0x2000);
        CHECK_EQ(c.heap_used, 0);
        // the backend cannot prove the unmap: kept, the span stays pinned and its slot is never matched again
        mem.keepHeapUnmaps = 1;
        const uint64_t v3 = heapMap64(&c, 0x1000, 4096, PF_OK);
        heapUnmap64(&c, v3, 4096, 16, PF_OK);
        CHECK_EQ(c.heap_unmaps_kept, 1);
        CHECK_EQ(c.heap_unmaps, 2);
        CHECK_EQ(c.heap_used, 0x1000);                         // still held
        heapUnmap64(&c, v3, 4096, 16, PF_ENOSUCHMAP);
        CHECK_EQ(mem.heapUnmaps, 3);
        mem.keepHeapUnmaps = 0;
        CHECK_EQ(c.heap_maps, 3);
    }
    // the write-mode refusals
    {
        uint8_t name[] = "libc++.so.1";
        uint8_t mode[] = "wb";
        uint32_t ba = 0;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobLen(blob, ba, (uint32_t)sizeof mode); ba = blobData(blob, ba, mode, (uint32_t)sizeof mode);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 3, 1), ba, blob, view.shadow, &call), PF_EUNSUPPORTED);
        CHECK_EQ(c.refused, 1);   // fopen(wb); the rflags refusal is ENOMEMORY, not a refusal
    }
    // the unpack's error paths: over the in capacity, bad buffer counts, handle scalars, truncation
    {
        CHECK_S(pf_serve_call(&c, PF_LOCAL_STD, pf_sc(0, 1, 0), PF_SERVE_IN_CAPACITY + 1, view.shadow, &call), PF_EBADSIZE);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 9, 0), 4, blob, view.shadow, &call), PF_EBADPARM);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 1, 0) | 0x50, 4, blob, view.shadow, &call), PF_EBADPARM);
        // a truncated in blob: the length field says more than the blob has
        memset(blob, 0, 16);
        pf_put32(blob, 999);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 1, 0), 4, blob, view.shadow, &call), PF_EBADPARM);
        // an unknown handle
        memset(blob, 0, 16);
        pf_put32(blob, 4);
        CHECK_S(serve1(&c, 9, pf_sc(0, 1, 0), 12, blob, view.shadow, &call), PF_EUNSUPPORTED);
        CHECK_EQ(c.unknown, 2);
        CHECK_EQ(c.unknown_call, c.calls);
        CHECK_EQ(c.unknown_handle, 9);
        CHECK_EQ(c.unknown_method, 0);
        // the extended method: 31 reads the real method from in[0] (zeros: method 0, refused as fopen's arity)
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(31, 1, 0), 12, blob, view.shadow, &call), PF_EBADPARM);
        // a huge out length refuses with ENOMEMORY
        uint8_t b3[8];
        pf_put32(b3, 0x20000);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 0, 1), 4, b3, view.shadow, &call), PF_ENOMEMORY);
    }
    // a backend open failure becomes PF_EFAILED and lands in the note
    {
        uint8_t name[] = "libc++.so.1";
        uint8_t mode[] = "rb";
        uint32_t ba = 0;
        mem.fail_next = 1;
        ba = blobLen(blob, ba, 4); ba = blobZeros(blob, ba, 4);
        ba = blobLen(blob, ba, (uint32_t)sizeof name); ba = blobData(blob, ba, name, (uint32_t)sizeof name);
        ba = blobLen(blob, ba, (uint32_t)sizeof mode); ba = blobData(blob, ba, mode, (uint32_t)sizeof mode);
        ba = blobOutLen(blob, ba, 4);
        CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(0, 3, 1), ba, blob, view.shadow, &call), PF_EFAILED);
    }
    // the counters
    CHECK(c.calls > 0);
    CHECK_EQ(c.opens, 2);        // fopen + fopen_with_env (the stats open through the backend directly)
    CHECK(c.reads >= 2);
    CHECK(c.missing >= 1);
    CHECK_EQ(c.bytes, 10);       // the one successful fread of 10 bytes

    // The shell can pass a fully qualified library name to fopen_with_env.
    const char *fields[] = {"", "ADSP_LIBRARY_PATH", ";", "/npu/hello_skel.so", "rb"};
    uint32_t ba = 0;
    for (const char *field : fields) {
        const auto len = (uint32_t)strlen(field) + 1;
        ba = blobLen(blob, ba, len);
        ba = blobData(blob, ba, field, len);
    }
    ba = blobOutLen(blob, ba, 4);
    CHECK_S(serve1(&c, PF_LOCAL_STD, pf_sc(19, 5, 1), ba, blob, view.shadow, &call), PF_OK);
    CHECK_EQ(pf_get32(call.out[0].p), PF_SERVE_FD_BASE);
    const int closes = mem.closes;
    pf_serve_heap_release(&c, 1);
    pf_serve_close(&c);
    CHECK_EQ(mem.closes, closes + 1);
    pf_serve_close(&c);
    CHECK_EQ(mem.closes, closes + 1);
}

// D L: the shell, earlier heap and a 9.96 MiB inline payload leave the handoff arena without a
// 10 MiB run. Grow without using that arena, then unmap and release the PD's remaining spans.
static void heap_growth()
{
    constexpr uint64_t large = 10ull * 1024 * 1024;
    PfPool handoff;
    pf_pool_init(&handoff, 0xd1000000, PF_POOL_BYTES);
    CHECK_EQ(pf_pool_alloc(&handoff, 0x9c8000, nullptr), 0);
    MemState mem{};
    mem.handoff = &handoff;
    mem.noWired = true;
    const PfFs fs = {&mem, memOpen, memRead, memClose, memGetenv, memPrint, &memHeapOps, nullptr, nullptr};
    PfServe c;
    pf_serve_init(&c, &fs, "/npu");
    const uint64_t earlier = heapMap64(&c, PF_MMAP_ADD_PAGES, 3ull * 1024 * 1024, PF_OK);
    CHECK_EQ(c.heap_used, 3ull * 1024 * 1024);
    CHECK(pf_pool_alloc(&handoff, 10443817, nullptr) >= 0);
    const uint64_t poolUsed = handoff.used_bytes;
    CHECK(pf_pool_alloc(&handoff, large, nullptr) < 0);
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    mem.noWired = false;
    const uint64_t grown = heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_OK);
    CHECK(grown != 0);
    CHECK_EQ(handoff.used_bytes, poolUsed);
    CHECK_EQ(mem.wiredBytes, large);
    heapUnmap64(&c, grown, large, 16, PF_OK);
    CHECK_EQ(mem.wiredBytes, 0);
    CHECK_EQ(handoff.used_bytes, poolUsed);
    CHECK_EQ(mem.heapFrees, 1);

    mem.mapResult = PF_HEAP_REJECTED;
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredBytes, 0);
    CHECK_EQ(mem.heapFrees, 2);
    mem.mapResult = PF_HEAP_UNCERTAIN;
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredBytes, large);
    CHECK_EQ(mem.heapFrees, 2);
    mem.mapResult = PF_HEAP_MAPPED;
    mem.keepHeapUnmaps = 1;
    heapUnmap64(&c, earlier, 3ull * 1024 * 1024, 16, PF_OK);
    CHECK_EQ(c.heap_unmaps_kept, 1);
    CHECK_EQ(handoff.used_bytes, poolUsed);
    for (unsigned i = 0; i < 40; ++i) heapMap64(&c, PF_MMAP_ADD_PAGES, 16, PF_OK);
    const int attempts = mem.wiredAttempts;
    heapMap64(&c, PF_MMAP_ADD_PAGES, PF_DMA_LIMIT, PF_ENOMEMORY);
    heapMap64(&c, PF_MMAP_ADD_PAGES, UINT64_MAX, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredAttempts, attempts);
    pf_serve_heap_release(&c, 0);
    CHECK_EQ(mem.heapFrees, 2);
    CHECK_EQ(mem.wiredBytes, large + 40 * PF_POOL_ALIGN);
    CHECK(c.heap != nullptr);
    pf_serve_heap_release(&c, 1);
    CHECK_EQ(mem.wiredBytes, 0);
    CHECK_EQ(c.heap_used, 0);
    CHECK_EQ(handoff.used_bytes, poolUsed - 3ull * 1024 * 1024);
    CHECK_EQ(mem.heapFrees, 44);
    CHECK(c.heap == nullptr);
    pf_serve_heap_release(&c, 1);
    CHECK_EQ(mem.heapFrees, 44);
    // the unserved methods: the 32-bit pair, the share and dma-handle maps
    uint8_t u[16] = {0};
    uint8_t blob[32] = {};
    uint32_t ba = blobLen(blob, 0, 16);
    blobData(blob, ba, u, 16);
    ServeView view;
    PfCall call;
    CHECK_S(serve1(&c, PF_LOCAL_MEM, pf_sc(1, 1, 0), 24, blob, view.shadow, &call), PF_EUNSUPPORTED);   // request_unmap
    CHECK_S(serve1(&c, PF_LOCAL_MEM, pf_sc(4, 1, 0), 24, blob, view.shadow, &call), PF_EUNSUPPORTED);   // share_map
    CHECK_S(serve1(&c, PF_LOCAL_MEM, pf_sc(8, 1, 0), 24, blob, view.shadow, &call), PF_EUNSUPPORTED);
    CHECK_EQ(c.unknown, 1);
    CHECK_EQ(c.unknown_handle, PF_LOCAL_MEM);
    CHECK_EQ(c.unknown_method, 8);
    CHECK(!strcmp(c.note, "apps_mem"));
    pf_serve_close(&c);
    CHECK(c.heap == nullptr);
}

// ---- loader reverse calls over one listener across successive client connections ----
static void rtld_reopen(void)
{
    MemState mem{};
    const PfFs fs = {&mem, memOpen, memRead, memClose, memGetenv, memPrint, nullptr, nullptr, nullptr};
    PfServe c;
    pf_serve_init(&c, &fs, "/npu");
    PfCall call{};
    ServeView view;
    uint8_t arena[PF_SERVE_BYTES]{};
    const auto reverse = [&](uint32_t handle, uint32_t method, std::initializer_list<PfBuf> in,
                             std::initializer_list<uint32_t> out, int32_t expected) {
        uint8_t *const blob = arena + PF_SERVE_IN_BLOB;
        uint32_t at = 0;
        for (const PfBuf &buf : in)
            at = blobData(blob, blobLen(blob, at, buf.n), buf.p, buf.n);
        for (uint32_t n : out) at = blobOutLen(blob, at, n);
        const uint32_t ctx = c.rctx + 1;
        const uint32_t sc = pf_sc(method, (uint32_t)in.size(), (uint32_t)out.size());
        uint8_t *const header = arena + PF_SERVE_PRIM_OUT;
        pf_put32(header, ctx);
        pf_put32(header + 4, handle);
        pf_put32(header + 8, sc);
        pf_put32(header + 12, at);
        uint32_t copiedHandle = 0, copiedSc = 0, length = 0;
        pf_next2_reply(arena, &c.rctx, &copiedHandle, &copiedSc, &length);
        CHECK_S(serve1(&c, copiedHandle, copiedSc, length, blob, view.shadow, &call), expected);
        PfWireArg reply[4];
        pf_next2_prepare(arena, pf_dsp_addr(1, 0x9d200000), c.rctx, c.result,
                         view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, reply);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN), ctx);
        CHECK_S((int32_t)pf_get32(arena + PF_SERVE_PRIM_IN + 4), expected);
        CHECK_EQ(reply[1].length, c.out_length);
    };
    const auto string = [](const char *s) -> PfBuf {
        return {(const uint8_t *)s, (uint32_t)strlen(s) + 1};
    };
    uint8_t prim[20]{};
    const auto open_service = [&](const char *name, int32_t expected) {
        const PfBuf module = string(name);
        pf_put32(prim, module.n);
        pf_put32(prim + 4, PF_SERVE_ERROR_BYTES);
        reverse(PF_LOCAL_REMOTECTL, 0, {{prim, 8}, module}, {8, PF_SERVE_ERROR_BYTES}, expected);
    };
    open_service("apps_std", PF_OK);
    CHECK_EQ(pf_get32(call.out[0].p), PF_LOCAL_STD);
    open_service("adspmsgd_apps", PF_OK);
    CHECK_EQ(pf_get32(call.out[0].p), PF_LOCAL_MSGD);
    const PfBuf log = string("loader diagnostic");
    pf_put32(prim, log.n - 1);
    reverse(PF_LOCAL_MSGD, 0, {{prim, 4}, log}, {}, PF_OK);
    open_service("missing_reverse_service", 5);
    CHECK(!strcmp(c.note, "missing_reverse_service"));
    CHECK_EQ(c.unknown_call, c.calls);
    const uint32_t lastUnknown = c.unknown_call;

    // Every connection opens, reads the short ELF, seeks back to read a segment, and closes the file.
    // The shell caches its reverse-service handle across forward module open/close and connection close.
    const PfBuf env = string("ADSP_LIBRARY_PATH"), delim = string(";"), mode = string("r");
    const PfBuf name = string("libcalculator_skel.so");
    for (unsigned connection = 0; connection < 3; ++connection) {
        pf_put32(prim, 36);
        pf_put32(prim + 4, env.n);
        pf_put32(prim + 8, delim.n);
        pf_put32(prim + 12, name.n);
        pf_put32(prim + 16, mode.n);
        reverse(PF_LOCAL_STD, 31, {{prim, 20}, env, delim, name, mode}, {8}, PF_EUNSUPPORTED);
        CHECK_EQ(c.out_length, 0);
        CHECK_EQ(c.file_map_fallbacks, connection + 1);

        pf_put32(prim, env.n);
        pf_put32(prim + 4, delim.n);
        pf_put32(prim + 8, name.n);
        pf_put32(prim + 12, mode.n);
        reverse(PF_LOCAL_STD, 19, {{prim, 16}, env, delim, name, mode}, {4}, PF_OK);
        const uint32_t fd = pf_get32(call.out[0].p);
        CHECK_EQ(fd, PF_SERVE_FD_BASE);
        pf_put32(prim, fd);
        pf_put32(prim + 4, 0);
        pf_put32(prim + 8, 0);
        reverse(PF_LOCAL_STD, 9, {{prim, 12}}, {}, PF_OK);
        pf_put32(prim + 4, 4096);
        reverse(PF_LOCAL_STD, 4, {{prim, 8}}, {8, 4096}, PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), sizeof gCalculator);
        CHECK_EQ(pf_get32(call.out[0].p + 4), 1);
        CHECK(!memcmp(call.out[1].p, gCalculator, sizeof gCalculator));
        CHECK_EQ(call.out[1].p[sizeof gCalculator], 0);

        reverse(PF_LOCAL_STD, 10, {{prim, 4}}, {8}, PF_OK);
        CHECK_EQ(pf_get64(call.out[0].p), sizeof gCalculator);
        pf_put32(prim + 4, 0x1a0);
        reverse(PF_LOCAL_STD, 9, {{prim, 12}}, {}, PF_OK);
        pf_put32(prim + 4, 0xcc);
        reverse(PF_LOCAL_STD, 4, {{prim, 8}}, {8, 0xcc}, PF_OK);
        CHECK_EQ(pf_get32(call.out[0].p), 0xcc);
        CHECK_EQ(pf_get32(call.out[0].p + 4), 0);
        reverse(PF_LOCAL_STD, 3, {{prim, 4}}, {}, PF_OK);
        CHECK_EQ(mem.closes, connection + 1);
        CHECK_EQ(c.unknown_call, lastUnknown);
    }
    CHECK_EQ(c.opens, 3);
    CHECK_EQ(c.reads, 6);
    CHECK_EQ(c.bytes, 3 * (sizeof gCalculator + 0xcc));
    CHECK_EQ(c.unknown, 1);
    pf_serve_close(&c);
    CHECK_EQ(mem.closes, 3);
}

struct TestVnode {
    const uint8_t *data;
    size_t size;
    size_t transferLimit;
    unsigned refs, opens, closes;
    bool nonregular, failSize, failRead;
    size_t reportedSize = 0; // nonzero for the sparse oversized-file case
};

static TestVnode gVnode, gLargeVnode;
static const char kStreamPath[] = "/npu/libcalculator_skel.so";
static const char kLargePath[] = "/npu/libc++.so.1";

static TestVnode *test_vnode(const char *path)
{
    if (!strcmp(path, kStreamPath)) return &gVnode;
    if (!strcmp(path, kLargePath)) return &gLargeVnode;
    return nullptr;
}

vfs_context_t vfs_context_kernel() {return &gVnode;}
void *vfs_context_ucred(vfs_context_t ctx) {return ctx;}
void *vfs_context_proc(vfs_context_t ctx) {return ctx;}

int vnode_open(const char *path, int flags, int, int, vnode_t *out, vfs_context_t ctx)
{
    CHECK_EQ(flags, FREAD);
    CHECK(ctx == &gVnode);
    TestVnode *vp = test_vnode(path);
    if (!vp) return ENOENT;
    CHECK_EQ(vp->refs, 0);
    ++vp->refs;
    ++vp->opens;
    *out = vp;
    return 0;
}

int vnode_close(vnode_t vp, int flags, vfs_context_t ctx)
{
    CHECK_EQ(flags, FREAD);
    CHECK(ctx == &gVnode);
    CHECK_EQ(vp->refs, 1);
    --vp->refs;
    ++vp->closes;
    return 0;
}

int vnode_isreg(vnode_t vp) {return !vp->nonregular;}

int vnode_size(vnode_t vp, off_t *size, vfs_context_t)
{
    CHECK_EQ(vp->refs, 1);
    if (vp->failSize) return EIO;
    *size = (off_t)(vp->reportedSize ? vp->reportedSize : vp->size);
    return 0;
}

int vn_rdwr(int rw, vnode_t vp, void *dst, int length, off_t offset, int seg, int flags,
            void *, int *resid, void *)
{
    CHECK_EQ(rw, UIO_READ);
    CHECK_EQ(seg, UIO_SYSSPACE);
    CHECK_EQ(flags, IO_NOAUTH);
    CHECK_EQ(vp->refs, 1);
    if (vp->failRead) return EIO;
    size_t available = offset >= (off_t)vp->size ? 0 : vp->size - (size_t)offset;
    size_t n = available < (size_t)length ? available : (size_t)length;
    if (vp->transferLimit && n > vp->transferLimit) n = vp->transferLimit;
    if (n) memcpy(dst, vp->data + offset, n);
    *resid = length - (int)n;
    return 0;
}

static constexpr unsigned kCalculatorSize = 4880;
static constexpr unsigned kLibcxxSize = 4032184;

static bool libcxx_fixture(const char *fixture, std::vector<uint8_t> &elf)
{
    if (!fixture) {
        for (size_t i = 0; i < elf.size(); ++i) elf[i] = (uint8_t)(i ^ (i >> 7) ^ (i >> 19));
        return true;
    }
    FILE *f = fopen(fixture, "rb");
    CHECK(f);
    if (!f) return false;
    const size_t got = fread(elf.data(), 1, elf.size(), f);
    CHECK_EQ(got, elf.size());
    CHECK_EQ(fgetc(f), EOF);
    CHECK_EQ(fclose(f), 0);
    if (got != elf.size()) return false;
    CHECK(!memcmp(elf.data(), "\x7f" "ELF\x01\x01\x01", 7));
    CHECK_EQ(pf_get32(elf.data() + 16), 0xa40003); // ET_DYN, EM_HEXAGON
    printf("    libc++ fixture: %zu-byte Hexagon ELF\n", elf.size());
    return true;
}

static bool calculator_fixture(const char *fixture, uint8_t (&elf)[kCalculatorSize])
{
    if (fixture) {
        FILE *f = fopen(fixture, "rb");
        CHECK(f);
        if (!f) return false;
        const size_t got = fread(elf, 1, sizeof elf, f);
        CHECK_EQ(got, sizeof elf);
        CHECK_EQ(fgetc(f), EOF);
        CHECK_EQ(fclose(f), 0);
        if (got != sizeof elf) return false;
        CHECK(!memcmp(elf, "\x7f" "ELF\x01\x01\x01", 7));
        CHECK_EQ(pf_get32(elf + 16), 0xa40003); // ET_DYN, EM_HEXAGON
        const uint32_t phoff = pf_get32(elf + 28);
        CHECK(phoff <= 4096 - 32);
        if (phoff > 4096 - 32) return false;
        CHECK_EQ(pf_get32(elf + phoff), 1);
        CHECK_EQ(pf_get32(elf + phoff + 4), 0);
        printf("    loader fixture: %zu-byte Hexagon ELF\n", sizeof elf);
    } else {
        for (unsigned i = 0; i < sizeof elf; ++i) elf[i] = (uint8_t)(i ^ (i >> 7));
    }
    return true;
}

static void loader_stream(const uint8_t (&elf)[kCalculatorSize])
{
    constexpr unsigned firstPage = 4096, tail = kCalculatorSize - firstPage;
    gVnode = {elf, sizeof elf, 2048, 0, 0, 0, false, false, false};
    unsigned streamCloses = 0;
    const PfFs fs = {
        &streamCloses,
        [](void *, const char *path, void **fh, uint64_t *size) {
            const int rc = pf_vfs_size(path, size);
            if (!rc) *fh = nullptr; // the file service needs only the path and cursor
            return rc;
        },
        [](void *, void *, uint64_t off, uint8_t *to, uint32_t n) {
            return pf_vfs_read(kStreamPath, off, to, n);
        },
        [](void *ctx, void *) {++*static_cast<unsigned *>(ctx);},
        memGetenv, nullptr, nullptr, nullptr, nullptr
    };
    PfServe c;
    pf_serve_init(&c, &fs, "/npu");
    ServeView view{};
    PfCall call{};
    uint8_t arena[PF_SERVE_BYTES]{}, payload[4096]{};
    uint8_t *const request = arena + PF_SERVE_IN_BLOB;
    const uint64_t arenaDsp = pf_dsp_addr(PF_BANK, 0x9d200000);
    const uint64_t payloadDsp = arenaDsp + sizeof arena;
    const auto reverse = [&](uint32_t method, std::initializer_list<PfBuf> inputs,
                             std::initializer_list<uint32_t> outputs, int expected = PF_OK) {
        uint32_t length = 0;
        for (const auto &in : inputs)
            length = blobData(request, blobLen(request, length, in.n), in.p, in.n);
        for (const uint32_t n : outputs) length = blobOutLen(request, length, n);
        const uint32_t sc = pf_sc(method, (uint32_t)inputs.size(), (uint32_t)outputs.size());
        CHECK_S(serve1(&c, PF_LOCAL_STD, sc, length, request, view.shadow, &call), expected);
        CHECK_EQ(gVnode.refs, 0);

        PfWireArg args[4];
        pf_next2_prepare(arena, arenaDsp, 0x385, c.result, view.shadow + PF_SERVE_IN_CAPACITY,
                         c.out_length, args);
        CHECK_S(pf_wire_build(payload, sizeof payload, payloadDsp, args, 4, PF_NEXT2_SC), 640);
        CHECK_EQ(pf_get64(payload + 16), arenaDsp + PF_SERVE_OUT_BLOB);
        CHECK_EQ(pf_get64(payload + 24), c.out_length);
        CHECK_EQ(pf_get32(arena + 8), c.out_length);
        return arena + (pf_get64(payload + 16) - arenaDsp);
    };
    const auto string = [](const char *str) -> PfBuf {
        return {reinterpret_cast<const uint8_t *>(str), (uint32_t)strlen(str) + 1};
    };
    const PfBuf env = string("ADSP_LIBRARY_PATH"), delim = string(";"),
                name = string("libcalculator_skel.so"), mode = string("rb");
    uint8_t in[16];
    pf_put32(in, env.n);
    pf_put32(in + 4, delim.n);
    pf_put32(in + 8, name.n);
    pf_put32(in + 12, mode.n);
    const uint8_t *reply = reverse(19, {{in, 16}, env, delim, name, mode}, {4});
    CHECK_EQ(gVnode.opens, 1);
    CHECK_EQ(gVnode.closes, 1);
    const uint32_t fd = pf_get32(reply + 8);
    CHECK_EQ(fd, PF_SERVE_FD_BASE);
    pf_put32(in, fd);
    pf_put32(in + 4, 0);
    pf_put32(in + 8, 0);
    reverse(9, {{in, 12}}, {});
    pf_put32(in + 4, firstPage);
    reply = reverse(4, {{in, 8}}, {8, firstPage});
    CHECK_EQ(c.out_length, 4120);
    CHECK_EQ(pf_get64(payload + 96 + 16), arenaDsp + PF_SERVE_OUT_BLOB);
    CHECK_EQ(pf_get64(payload + 96 + 24), 8192);
    CHECK_EQ(pf_get32(reply), 8);
    CHECK_EQ(pf_get32(reply + 8), firstPage);
    CHECK_EQ(pf_get32(reply + 12), 0);
    CHECK_EQ(pf_get32(reply + 16), firstPage);
    CHECK(!memcmp(reply + 24, elf, firstPage));
    CHECK_EQ(gVnode.opens, 2);
    CHECK_EQ(gVnode.closes, 2);

    // The observed mmap restores its starting offset. Then exercise a seek to
    // the next page and read the remaining bytes through the same listener.
    pf_put32(in + 4, 0);
    reverse(9, {{in, 12}}, {});
    CHECK(c.file[0].used);  // the session may stop making calls here
    CHECK_EQ(gVnode.refs, 0);
    pf_put32(in + 4, firstPage);
    reverse(9, {{in, 12}}, {});
    pf_put32(in + 4, tail);
    reply = reverse(4, {{in, 8}}, {8, tail});
    CHECK_EQ(pf_get32(reply + 8), tail);
    CHECK_EQ(pf_get32(reply + 12), 0);
    CHECK(!memcmp(reply + 24, elf + firstPage, tail));
    CHECK_EQ(gVnode.opens, 3);
    CHECK_EQ(gVnode.closes, 3);

    // A page-sized transfer at the same offset returns the tail and marks EOF.
    pf_put32(in + 4, firstPage);
    reverse(9, {{in, 12}}, {});
    reply = reverse(4, {{in, 8}}, {8, firstPage});
    CHECK_EQ(pf_get32(reply + 8), tail);
    CHECK_EQ(pf_get32(reply + 12), 1);
    CHECK(!memcmp(reply + 24, elf + firstPage, tail));
    const uint8_t zeros[firstPage - tail] = {};
    CHECK(!memcmp(reply + 24 + tail, zeros, sizeof zeros));
    CHECK_EQ(gVnode.opens, 4);
    CHECK_EQ(gVnode.closes, 4);
    pf_serve_close(&c);
    CHECK_EQ(streamCloses, 1);
    CHECK_EQ(gVnode.refs, 0);

    uint64_t size = 0;
    gVnode.nonregular = true;
    CHECK_S(pf_vfs_size(kStreamPath, &size), EFTYPE);
    gVnode.nonregular = false;
    gVnode.failSize = true;
    CHECK_S(pf_vfs_size(kStreamPath, &size), EIO);
    uint8_t bytes[2]{};
    gVnode.failRead = true;
    CHECK_S(pf_vfs_read(kStreamPath, 0, bytes, sizeof bytes), EIO);
    gVnode.failRead = false;
    CHECK_S(pf_vfs_read(kStreamPath, sizeof elf - 1, bytes, sizeof bytes), EIO);
    CHECK_S(pf_vfs_read("/npu/missing", 0, bytes, sizeof bytes), ENOENT);
    CHECK_EQ(gVnode.opens, gVnode.closes);
    CHECK_EQ(gVnode.refs, 0);

    // NEXT2 must never expose an out-of-range span or carry bytes on errors.
    PfWireArg args[4];
    pf_next2_prepare(arena, arenaDsp, 0x385, PF_OK, elf, PF_SERVE_OUT_CAPACITY + 1, args);
    CHECK_EQ(args[1].length, 0);
    CHECK_EQ(pf_get32(arena + 4), PF_EBADSIZE);
    pf_next2_prepare(arena, arenaDsp, 0x385, PF_EFAILED, elf, sizeof elf, args);
    CHECK_EQ(args[1].length, 0);
    CHECK_EQ(pf_get32(arena + 4), PF_EFAILED);
}

struct FileMapState {
    PfFs fs{};
    PfPool pool{};
    std::vector<uint8_t> dma;
    uint8_t scratch[4096];
    const char *pathList = "/npu";
    unsigned files = 0, mapAttempts = 0, mapCalls = 0, unmapCalls = 0;
    bool failMap = false, zeroMap = false, failUnmap = false, quarantined = false;
};

// The host substitutes a DSP response for each management invoke. The file copy, pool, and wire builders are shared.
static int testFileMap(void *ctx, int32_t fd, void *fh, uint64_t size, uint64_t *off, uint64_t *bytes,
                       uint64_t *dsp)
{
    auto &state = *static_cast<FileMapState *>(ctx);
    CHECK_EQ(gVnode.refs, 0);
    CHECK_EQ(gLargeVnode.refs, 0);
    CHECK_EQ(state.files, 1);
    ++state.mapAttempts;
    if (state.quarantined) return PF_EFAILED;
    const int64_t offset = pf_pool_alloc(&state.pool, size, bytes);
    if (offset < 0) return PF_EUNSUPPORTED;
    *off = (uint64_t)offset;
    pf_dma_zero(state.dma.data() + *off, *bytes);
    if (pf_filemap_copy(&state.fs, fh, size, state.dma.data() + *off, state.scratch, sizeof state.scratch)) {
        CHECK_S(pf_pool_free(&state.pool, *off, *bytes), 0);
        return PF_EFAILED;
    }
    uint8_t req[32], pages[16], rsp[8]{};
    PfWireArg args[4];
    const uint64_t page = pf_dsp_addr(PF_BANK, state.pool.base + *off);
    const uint32_t sc = pf_memmap_build(req, pages, rsp, args, 1, fd, 0, PF_MAP_FD, 0, page, *bytes);
    // The inline invoke payload also needs a DMA page before a request can reach the DSP.
    uint64_t payloadBytes = 0;
    const int64_t payloadOff = pf_pool_alloc(&state.pool, PF_POOL_ALIGN, &payloadBytes);
    if (payloadOff < 0) {
        CHECK_EQ(pf_pool_free(&state.pool, *off, *bytes), 0);
        return PF_EUNSUPPORTED;
    }
    ++state.mapCalls;
    CHECK_EQ(sc, pf_sc(10, 3, 1));
    CHECK_EQ(args[0].length, 32);
    CHECK_EQ(pf_get32(req), 1);
    CHECK_EQ(pf_get32(req + 4), fd);
    CHECK_EQ(pf_get32(req + 8), 0);
    CHECK_EQ(pf_get32(req + 12), 2);
    CHECK_EQ(pf_get64(req + 16), 0);
    CHECK_EQ(pf_get32(req + 24), 16);
    CHECK_EQ(pf_get32(req + 28), 0);
    CHECK_EQ(args[1].length, 16);
    CHECK_EQ(pf_get64(pages), page);
    CHECK_EQ(pf_get64(pages + 8), *bytes);
    CHECK_EQ(args[2].length, 0);
    CHECK_EQ(args[3].length, 8);
    CHECK(args[3].output);
    CHECK_EQ(pf_pool_free(&state.pool, (uint64_t)payloadOff, payloadBytes), 0);
    if (state.failMap) {
        CHECK_S(pf_pool_free(&state.pool, *off, *bytes), 0);
        return PF_EFAILED;
    }
    if (!state.zeroMap) pf_put64(rsp, 0x123456780000ull + *off);
    *dsp = pf_get64(rsp);
    if (!*dsp) {
        state.quarantined = true;
        return PF_EFAILED;
    }
    return PF_OK;
}

static int testFileUnmap(void *ctx, int32_t fd, uint64_t off, uint64_t bytes, uint64_t dsp)
{
    auto &state = *static_cast<FileMapState *>(ctx);
    ++state.unmapCalls;
    CHECK_EQ(gVnode.refs, 0);
    CHECK_EQ(gLargeVnode.refs, 0);
    CHECK_EQ(state.files, 0);
    CHECK(pf_pool_holds(&state.pool, off, bytes));
    uint8_t req[24];
    PfWireArg args[1];
    const uint64_t page = pf_dsp_addr(PF_BANK, state.pool.base + off);
    CHECK_EQ(pf_memunmap_build(req, args, 1, fd, dsp, pf_page_span(page, bytes)), pf_sc(11, 1, 0));
    CHECK_EQ(args[0].length, 24);
    CHECK_EQ(pf_get32(req), 1);
    CHECK_EQ(pf_get32(req + 4), fd);
    CHECK_EQ(pf_get64(req + 8), 0x123456780000ull + off);
    CHECK_EQ(pf_get64(req + 16), bytes);
    if (state.failUnmap) {
        // The DSP did not acknowledge INIT_MEM_UNMAP: the span stays the DSP's, never the pool's.
        state.quarantined = true;
        return PF_UNMAP_KEPT;
    }
    CHECK_S(pf_pool_free(&state.pool, off, bytes), 0);
    return PF_UNMAP_RELEASED;
}

// fclose_fd's unmap decision (pad1 m187, PROTO-ccai-fastrpc-040d): the span goes back to the pool only on a
// completed INIT_MEM_UNMAP the DSP answered 0 with certain DMA; a timeout, a channel error, the exiting PD's
// 0x8000040d or a quarantined pool keep it pinned.
static void unmap_outcome()
{
    CHECK_EQ(pf_unmap_outcome(0, 0, 0), PF_UNMAP_RELEASED);
    CHECK_EQ(pf_unmap_outcome(ETIMEDOUT, 0, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(EPIPE, 0, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(0, (int32_t)0x8000040du, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(0, PF_EBADPARM, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(0, 0, 1), PF_UNMAP_KEPT);
}

// The invoke tid: the DSP shell spawns one user thread per tidA it has not seen and keeps it for the PD's life,
// and the unsigned shell stopped after eleven (pad1 m180: three missing-module opens, then NEXT2 d0101 -- the
// twelfth tid -- never delivered reverse call 4's reply). The kernel's lowest-free context id allocation over
// a 100-loop hello (open + add + close per process, reverse calls pulled by NEXT2 between) must stay on a
// handful of tids, and the same id must give the same tid whatever its sequence.
static void wire_tids()
{
    CHECK_EQ(pf_wire_tid(1, 2, 0), 1003u);
    CHECK_EQ(pf_wire_tid(1, 2, 1), 1003u);
    CHECK_EQ(pf_wire_tid(1, 2, 2), 1u);                // frame 2: the bare client id
    CHECK_EQ(pf_wire_tid(1, 0x1ff, 0), 1u + 1000u + 0xffu);
    CHECK(pf_wire_tid(1, 1, 0) != pf_wire_tid(1, 2, 0));   // the parked NEXT2 and a user call: two threads
    uint8_t owner[256];
    memset(owner, 0xff, sizeof owner);
    auto take = [&](uint8_t session) -> uint32_t {
        for (uint32_t t = 1; t <= 255; ++t)
            if (owner[t] == 0xff) {owner[t] = session; return t;}
        return 0;
    };
    std::map<uint32_t, unsigned> tids;
    const uint32_t client = 1;
    uint32_t next2 = take(0);                            // the listener parks first
    tids[pf_wire_tid(client, next2, 0)]++;
    for (unsigned loop = 0; loop < 100; ++loop) {
        for (unsigned call = 0; call < 3; ++call) {      // open, add, close
            const uint32_t id = take(1);
            CHECK(id != 0);
            tids[pf_wire_tid(client, id, 0)]++;
            for (unsigned reverse = 0; reverse < 3; ++reverse) {   // each reverse call: NEXT2 answers, pulls again
                owner[next2] = 0xff;
                next2 = take(0);
                tids[pf_wire_tid(client, next2, 0)]++;
            }
            owner[id] = 0xff;
        }
    }
    CHECK(tids.size() <= 3u);                            // far under the shell's eleven
    CHECK_EQ(tids.size(), 2u);
    // The old per-invoke tid (client + 1000 + seq) gave one DSP thread per call: the twelfth broke the PD.
    std::map<uint32_t, unsigned> old;
    for (uint32_t seq = 1; seq <= 12; ++seq) old[client + 1000u + (seq & 0xffffu)]++;
    CHECK_EQ(old.size(), 12u);
}

static void reply_wakes()
{
    constexpr uint64_t ctx = 0x10201;
    PfReply reply{ctx, 0, false};
    auto ready = [] {return true;};
    auto running = [] {return false;};
    auto unexpected = [] {CHECK(false); return true;};
    CHECK(!reply.complete(ctx + 0x10000, 46));  // reused ID, wrong sequence
    CHECK(reply.complete(ctx, -5));             // response raced the send completion
    CHECK(!reply.complete(ctx, 0));
    CHECK_EQ(reply.wait(ready, running, unexpected), 0);
    CHECK_S(reply.value, -5);
    reply = {ctx, 0, false};
    CHECK_EQ(reply.wait(ready, running, [&] {return reply.complete(ctx, 7);}), 0); // timeout race
    CHECK_EQ(reply.value, 7);
    reply = {ctx, 0, false};
    CHECK_EQ(reply.wait(ready, running, [] {return true;}), ETIMEDOUT);
    CHECK_EQ(reply.wait(running, running, unexpected), EPIPE);
    CHECK_EQ(reply.wait(ready, ready, unexpected), ECANCELED); // stopped NEXT2
    CHECK_EQ(reply.wait(ready, running, [&] {reply.context = 0; return false;}), EPIPE);
    CHECK(!reply.complete(ctx, 5));

    // Force the callback to wait for the sleeper to drop the routing lock.
    // A spurious wake must not finish the request or extend the deadline.
    reply = {ctx, 0, false};
    std::mutex lock;
    std::condition_variable event;
    std::unique_lock waiter(lock);
    std::thread receiver([&] {
        std::lock_guard guard(lock);
        if (reply.complete(ctx, 42)) event.notify_one();
    });
    unsigned sleeps = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    CHECK_EQ(reply.wait(ready, running, [&] {
        if (!sleeps++) return false;
        return event.wait_until(waiter, deadline) == std::cv_status::timeout;
    }), 0);
    waiter.unlock();
    receiver.join();
    CHECK(sleeps >= 2);
    CHECK_EQ(reply.value, 42);

    PfInvokeTimes times{};
    for (const auto ns : {49000u, 30100u, 120000u, 42999u}) times.record(ns);
    CHECK_EQ(times.samples, 4);
    CHECK_EQ(times.minimum, 30);
    CHECK_EQ(times.maximum, 120);
    CHECK_EQ(times.last, 42);
}

// A scripted DSP works on production wire buffers while a forward request is outstanding.
template <typename Dsp>
static int calculator_invoke(FileMapState &state, PfLateInvoke &late, uint64_t context, uint32_t handle,
                             uint32_t sc, std::initializer_list<PfWireArg> args, bool timeout, Dsp dsp)
{
    if (state.quarantined) return EPIPE;
    uint64_t bytes = 0;
    const int64_t off = pf_pool_alloc(&state.pool, PF_POOL_ALIGN, &bytes);
    CHECK(off >= 0);
    if (off < 0) return ENOMEM;
    const uint64_t address = pf_dsp_addr(PF_BANK, state.pool.base + (uint64_t)off);
    uint8_t *payload = state.dma.data() + off;
    const uint32_t n = (uint32_t)args.size();
    const int64_t used = pf_wire_build(payload, bytes, address, args.begin(), n, sc);
    CHECK(used > 0);
    if (used <= 0) {
        CHECK_EQ(pf_pool_free(&state.pool, (uint64_t)off, bytes), 0);
        return EINVAL;
    }
    uint8_t msg[PF_MSG_BYTES];
    pf_msg_pack(msg, 1, 1001, context, handle, sc, address, pf_page_span(address, (uint64_t)used));
    CHECK_EQ(pf_get32(msg + 16), handle);
    CHECK_EQ(pf_get32(msg + 20), sc);
    CHECK_EQ(pf_get64(msg + 24), address);
    dsp([&](unsigned i) {return payload + (pf_get64(payload + i * 16) - address);});

    PfReply reply{context, 0, false};
    const int err = reply.wait([] {return true;}, [] {return false;}, [&] {
        return timeout || !reply.complete(pf_get64(msg + 8), 0);
    });
    CHECK_EQ(err, timeout ? ETIMEDOUT : 0);
    const auto result = pf_invoke_dma_finish(&late, {context, (uint64_t)off, bytes}, err != 0, err == ETIMEDOUT);
    CHECK_EQ(result, timeout ? PF_INVOKE_DETACH : PF_INVOKE_FREE);
    if (result == PF_INVOKE_QUARANTINE) state.quarantined = true;
    if (timeout) return ETIMEDOUT; // A late reply can no longer update caller outputs.
    CHECK_EQ(pf_wire_read_outputs(payload, args.begin(), n), 0);
    CHECK_EQ(pf_pool_free(&state.pool, (uint64_t)off, bytes), 0);
    return 0;
}

static void loader_fd_map(const uint8_t (&elf)[kCalculatorSize], const std::vector<uint8_t> &libcxx)
{
    gVnode = {elf, sizeof elf, 2048, 0, 0, 0, false, false, false};
    gLargeVnode = {libcxx.data(), libcxx.size(), 0, 0, 0, 0, false, false, false};
    FileMapState state;
    state.dma.assign(PF_POOL_BYTES, 0xa5);
    constexpr uint64_t residentBytes = 0x760000; // shell, listener and heap leave about 17.6 MiB free
    const auto initPool = [&] {
        pf_pool_init(&state.pool, 0x9d200000, state.dma.size());
        uint64_t bytes = 0;
        CHECK_EQ(pf_pool_alloc(&state.pool, residentBytes, &bytes), 0);
        CHECK_EQ(bytes, residentBytes);
        state.quarantined = false;
    };
    initPool();
    state.fs = {
        &state,
        [](void *ctx, const char *path, void **fh, uint64_t *size) {
            const int rc = pf_vfs_size(path, size);
            if (!rc) {
                ++static_cast<FileMapState *>(ctx)->files;
                *fh = test_vnode(path);
            }
            return rc;
        },
        [](void *, void *fh, uint64_t off, uint8_t *to, uint32_t n) {
            CHECK(fh == &gVnode || fh == &gLargeVnode);
            return pf_vfs_read(fh == &gVnode ? kStreamPath : kLargePath, off, to, n);
        },
        [](void *ctx, void *fh) {
            CHECK(fh == &gVnode || fh == &gLargeVnode);
            auto &s = *static_cast<FileMapState *>(ctx);
            CHECK_EQ(s.files, 1);
            --s.files;
        },
        [](void *ctx, const char *name) -> const char * {
            return !strcmp(name, "ADSP_LIBRARY_PATH") ? static_cast<FileMapState *>(ctx)->pathList : nullptr;
        },
        nullptr, nullptr, testFileMap, testFileUnmap
    };
    PfServe c;
    pf_serve_init(&c, &state.fs, "/npu");
    ServeView view{};
    PfCall call{};
    uint8_t arena[PF_SERVE_BYTES]{};
    const auto reverse = [&](uint32_t sc, std::initializer_list<PfBuf> inputs,
                             std::initializer_list<uint32_t> outputs, int expected, unsigned files = 0,
                             uint32_t handle = PF_LOCAL_STD) {
        uint8_t request[512]{};
        uint32_t length = 0;
        for (const auto &in : inputs)
            length = blobData(request, blobLen(request, length, in.n), in.p, in.n);
        for (uint32_t n : outputs) length = blobOutLen(request, length, n);
        CHECK_S(serve1(&c, handle, sc, length, request, view.shadow, &call), expected);
        CHECK(!memcmp(request, view.shadow, length));
        CHECK_EQ(gVnode.refs, 0);
        CHECK_EQ(gLargeVnode.refs, 0);
        CHECK_EQ(state.files, files);
        CHECK_EQ(gVnode.opens, gVnode.closes);
        CHECK_EQ(gLargeVnode.opens, gLargeVnode.closes);
        if (expected != PF_OK) CHECK_EQ(c.out_length, 0);
    };
    const auto string = [](const char *str) -> PfBuf {
        return {reinterpret_cast<const uint8_t *>(str), (uint32_t)strlen(str) + 1};
    };
    const PfBuf env = string("ADSP_LIBRARY_PATH"), name = string("libcalculator_skel.so"), read = string("rb");
    constexpr uint32_t openSc = 0x1f030100, closeSc = 0x1f010000, envSc = 0x1f050100;
    uint8_t in[24] = {};
    const auto open = [&](PfBuf path, PfBuf mode, int result = PF_OK) {
        pf_put32(in, 34);
        pf_put32(in + 4, path.n);
        pf_put32(in + 8, mode.n);
        reverse(openSc, {{in, 12}, path, mode}, {8}, result);
    };
    const auto openEnv = [&](PfBuf filename, PfBuf delim, PfBuf mode, int result = PF_OK) {
        pf_put32(in, 36);
        pf_put32(in + 4, env.n);
        pf_put32(in + 8, delim.n);
        pf_put32(in + 12, filename.n);
        pf_put32(in + 16, mode.n);
        reverse(envSc, {{in, 20}, env, delim, filename, mode}, {8}, result);
    };
    const auto close = [&](uint32_t fd, int result = PF_OK) {
        pf_put32(in, 35);
        pf_put32(in + 4, fd);
        reverse(closeSc, {{in, 8}}, {}, result);
    };
    const auto checkMapped = [&](unsigned slot, uint64_t offset, const TestVnode &node) {
        const auto &map = c.map[slot];
        const uint64_t aligned = (node.size + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1ull);
        CHECK(map.used);
        CHECK_EQ(map.fd, PF_SERVE_MAP_FD_BASE + slot);
        CHECK_EQ(map.pool_off, offset);
        CHECK_EQ(map.aligned_bytes, aligned);
        CHECK_EQ(map.dsp_vaddr, 0x123456780000ull + offset);
        CHECK_EQ(map.size, node.size);
        const auto *data = state.dma.data() + offset;
        CHECK(!memcmp(data, node.data, node.size));
        CHECK(std::all_of(data + node.size, data + aligned, [](uint8_t byte) {return byte == 0;}));
    };
    const auto checkReply = [&](unsigned slot, uint64_t offset, const TestVnode &node) {
        const uint32_t fd = PF_SERVE_MAP_FD_BASE + slot;
        CHECK_EQ(c.out_length, 16);
        if (c.out_length != 16) return;
        checkMapped(slot, offset, node);
        CHECK_EQ(pf_get32(call.out[0].p), fd);
        CHECK_EQ(pf_get32(call.out[0].p + 4), node.size);
        PfWireArg args[4];
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.pool.base), 0x385, c.result,
                         view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, args);
        CHECK_EQ(args[1].length, 16);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB), 8);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB + 8), fd);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB + 12), node.size);
    };
    const auto expectFallback = [&](PfBuf path, const TestVnode &node, bool withEnv = false) {
        const unsigned fallbacks = c.file_map_fallbacks, maps = state.mapCalls, unmaps = state.unmapCalls;
        const uint64_t used = state.pool.used_bytes;
        const unsigned opens = node.opens, closes = node.closes;
        if (withEnv) openEnv(path, string(";"), read, PF_EUNSUPPORTED);
        else open(path, read, PF_EUNSUPPORTED);
        CHECK(node.opens > opens);
        CHECK_EQ(node.opens - opens, node.closes - closes);
        CHECK_EQ(c.file_map_fallbacks, fallbacks + 1);
        PfWireArg args[4];
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.pool.base), 0x385, c.result,
                         view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, args);
        CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 4), 20);
        CHECK_EQ(args[1].length, 0);

        pf_put32(in, path.n);
        pf_put32(in + 4, read.n);
        reverse(pf_sc(0, 3, 1), {{in, 8}, path, read}, {4}, PF_OK, 1);
        const uint32_t fd = pf_get32(call.out[0].p);
        CHECK_EQ(fd, PF_SERVE_FD_BASE);
        constexpr uint32_t requested = 32;
        pf_put32(in, fd);
        pf_put32(in + 4, requested);
        reverse(pf_sc(4, 1, 2), {{in, 8}}, {8, requested}, PF_OK, 1);
        const uint32_t expected = node.size < requested ? (uint32_t)node.size : requested;
        CHECK_EQ(pf_get32(call.out[0].p), expected);
        CHECK_EQ(pf_get32(call.out[0].p + 4), expected < requested);
        CHECK(!memcmp(call.out[1].p, node.data, expected));
        reverse(pf_sc(3, 1, 0), {{in, 4}}, {}, PF_OK);
        CHECK_EQ(state.mapCalls, maps);
        CHECK_EQ(state.unmapCalls, unmaps);
        CHECK_EQ(state.pool.used_bytes, used);
    };

    openEnv(name, string(";"), read);
    checkReply(0, residentBytes, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    state.pathList = "/missing:/also-missing;/absent/";
    gVnode.transferLimit = 0;
    openEnv(name, string(":;"), read, PF_EFAILED);
    state.pathList = "/missing:/also-missing;/npu/";
    openEnv(name, string(":;"), read);
    checkReply(0, residentBytes, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    open(string(kStreamPath), read);
    checkReply(0, residentBytes, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    CHECK_EQ(c.opens, 3);
    CHECK_EQ(c.file_maps, 3);
    CHECK_EQ(c.reads, 3);
    CHECK_EQ(c.bytes, 3 * sizeof elf);
    CHECK_EQ(state.pool.allocs, state.pool.frees + 1);
    CHECK_EQ(state.pool.high_water, residentBytes + 0x2000 + PF_POOL_ALIGN);
    CHECK_EQ(state.mapCalls, 3);
    CHECK_EQ(state.unmapCalls, 3);
    CHECK(!strcmp(c.note, "/missing/libcalculator_skel.so"));

    c.fs.filemap = nullptr;
    open(string(kStreamPath), read, PF_EUNSUPPORTED);
    openEnv(name, string(":"), read, PF_EUNSUPPORTED);
    CHECK_EQ(c.file_map_fallbacks, 2);
    c.fs.filemap = testFileMap;
    open(string(kStreamPath), string("r+"), PF_EUNSUPPORTED);
    openEnv(name, string(":"), string("wb"), PF_EUNSUPPORTED);
    CHECK_EQ(c.refused, 2);
    CHECK_EQ(state.mapCalls, 3);
    close(PF_SERVE_MAP_FD_BASE, PF_EBADPARM);
    close(PF_SERVE_FD_BASE, PF_EBADPARM);
    reverse(closeSc, {{in, 4}}, {}, PF_EBADPARM);
    pf_put32(in, 34);
    reverse(openSc, {{in, 8}, string(kStreamPath), read}, {8}, PF_EBADPARM);
    reverse(openSc, {{in, 12}, string(kStreamPath), read}, {4}, PF_EBADPARM);
    pf_put32(in, 36);
    reverse(envSc, {{in, 16}, env, string(":"), name, read}, {8}, PF_EBADPARM);
    open(string("/npu/missing.so"), read, PF_EFAILED);
    const unsigned attemptsBeforeSizes = state.mapAttempts;
    gVnode.size = 0;
    expectFallback(string(kStreamPath), gVnode);
    gVnode.size = sizeof elf;
    gVnode.reportedSize = INT32_MAX + 1ull;
    expectFallback(string(kStreamPath), gVnode);
    gVnode.reportedSize = 0;
    CHECK_EQ(state.mapAttempts, attemptsBeforeSizes);

    // A missing module, again and again (pad1 m180: piano-fastrpc-hello's old default "libcalculator.so"
    // reached the rtld as "./liblibcalculator.so_skel.so", in 110): every try answers PF_EFAILED with no
    // reply bytes, holds no file, map or pool span, and the next real module still maps.
    state.pathList = "/npu";
    {
        const unsigned maps = state.mapCalls, unmaps = state.unmapCalls, opens = c.opens, missed = c.missing;
        const uint64_t used = state.pool.used_bytes;
        for (unsigned loop = 0; loop < 100; ++loop)
            openEnv(string("./liblibcalculator.so_skel.so"), string(";"), read, PF_EFAILED);
        CHECK_EQ(state.mapCalls, maps);
        CHECK_EQ(state.unmapCalls, unmaps);
        CHECK_EQ(c.opens, opens);
        CHECK_EQ(state.pool.used_bytes, used);
        CHECK_EQ(c.missing - missed, 100u);
        for (const auto &map : c.map) CHECK(!map.used);
        openEnv(name, string(";"), read);
        checkReply(0, residentBytes, gVnode);
        close(PF_SERVE_MAP_FD_BASE);
        CHECK_EQ(state.pool.used_bytes, used);
    }

    // Keep both dependency maps live, close independently, then reuse the slots and DMA space.
    const auto largeName = string("libc++.so.1");
    const uint64_t largeBytes = (libcxx.size() + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1ull);
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        openEnv(largeName, string(";"), read);
        checkReply(0, residentBytes, gLargeVnode);
        openEnv(name, string(";"), read);
        checkReply(1, residentBytes + largeBytes, gVnode);
        checkMapped(0, residentBytes, gLargeVnode);
        CHECK_EQ(state.pool.used_bytes, residentBytes + largeBytes + 0x2000);
        close(PF_SERVE_MAP_FD_BASE);
        CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
        checkMapped(1, residentBytes + largeBytes, gVnode);
        close(PF_SERVE_MAP_FD_BASE + 1);
        CHECK_EQ(state.pool.used_bytes, residentBytes);
    }

    CHECK_EQ(PF_SERVE_MAPS, 16);
    pf_put32(in, 34);
    reverse(pf_sc(31, 4, 2), {{in, 24}, string(kStreamPath), read, string("extra")}, {16, 0}, PF_OK);
    CHECK_EQ(pf_get32(call.out[0].p), PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(pf_get32(call.out[0].p + 4), sizeof elf);
    for (unsigned slot = 1; slot < PF_SERVE_MAPS; ++slot) {
        open(string(kStreamPath), read);
        checkReply(slot, residentBytes + slot * 0x2000, gVnode);
    }
    const unsigned attemptsBeforeFull = state.mapAttempts;
    expectFallback(string(kStreamPath), gVnode);
    CHECK_EQ(state.mapAttempts, attemptsBeforeFull);
    CHECK_EQ(state.pool.used_bytes, residentBytes + PF_SERVE_MAPS * 0x2000);
    for (unsigned slot = PF_SERVE_MAPS; slot-- > 0;) close(PF_SERVE_MAP_FD_BASE + slot);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    CHECK_EQ(state.pool.allocs, state.pool.frees + 1);

    // Leave too little DMA for the file, then enough for the file but no page for its RPC payload.
    const uint64_t availableBytes[] = {1u << 20, largeBytes};
    for (uint64_t available : availableBytes) {
        uint64_t pressureBytes = 0;
        const int64_t pressureOff = pf_pool_alloc(&state.pool, state.dma.size() - residentBytes - available,
                                                  &pressureBytes);
        CHECK_S(pressureOff, (int64_t)residentBytes);
        const unsigned poolFailures = state.pool.failed;
        expectFallback(string(kLargePath), gLargeVnode, true);
        CHECK_EQ(state.pool.failed, poolFailures + 1);
        CHECK_EQ(pf_pool_free(&state.pool, (uint64_t)pressureOff, pressureBytes), 0);
    }
    CHECK_EQ(state.mapAttempts, attemptsBeforeFull + 2);
    CHECK_EQ(c.file_map_fallbacks, 7);

    const unsigned mapsBeforeErrors = state.mapCalls;
    gVnode.failRead = true;
    open(string(kStreamPath), read, PF_EFAILED);
    gVnode.failRead = false;
    CHECK_EQ(state.mapCalls, mapsBeforeErrors);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    state.failMap = true;
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 1);
    CHECK(!c.map[0].used);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    CHECK_EQ(state.pool.allocs, state.pool.frees + 1);
    state.failMap = false;

    state.zeroMap = true;
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 2);
    CHECK(!c.map[0].used);
    CHECK(state.quarantined);
    CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
    CHECK(pf_pool_holds(&state.pool, residentBytes, 0x2000));
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 2);
    CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
    CHECK_EQ(c.file_map_fallbacks, 7);

    initPool();
    state.zeroMap = false;
    open(string(kStreamPath), read);
    checkReply(0, residentBytes, gVnode);
    // An unacknowledged INIT_MEM_UNMAP (pad1 m187's DSP could not have been told): the DSP's side of the file is
    // closed, so fclose_fd still answers PF_OK, but the span stays allocated and the slot stays held (kept) and
    // never matches or maps again until the PD release clears it.
    state.failUnmap = true;
    const unsigned keptBefore = c.file_unmaps_kept;
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(c.out_length, 0);
    CHECK(c.map[0].used);
    CHECK(c.map[0].kept);
    CHECK_EQ(c.file_unmaps_kept, keptBefore + 1);
    CHECK(state.quarantined);
    CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
    CHECK(pf_pool_holds(&state.pool, residentBytes, 0x2000));
    close(PF_SERVE_MAP_FD_BASE, PF_EBADPARM);
    CHECK(c.map[0].kept);
    CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
    // A kept slot is never handed out again: the next map takes slot 1 and a fresh span.
    state.quarantined = false;
    state.failUnmap = false;
    open(string(kStreamPath), read);
    checkReply(1, residentBytes + 0x2000, gVnode);
    CHECK(c.map[0].kept);
    close(PF_SERVE_MAP_FD_BASE + 1);
    CHECK(!c.map[1].used);
    CHECK_EQ(state.pool.used_bytes, residentBytes + 0x2000);
    // Every slot kept: further opens fall back to streams, nothing maps over a pinned span.
    state.failUnmap = true;
    for (unsigned slot = 1; slot < PF_SERVE_MAPS; ++slot) {
        state.quarantined = false;
        open(string(kStreamPath), read);
        checkReply(slot, residentBytes + slot * 0x2000, gVnode);
        close(PF_SERVE_MAP_FD_BASE + slot);
        CHECK(c.map[slot].kept);
    }
    state.quarantined = false;
    state.failUnmap = false;
    expectFallback(string(kStreamPath), gVnode);
    CHECK_EQ(state.pool.used_bytes, residentBytes + PF_SERVE_MAPS * 0x2000);
    // The PD release (stopServe) frees the used slots' spans, then pf_serve_close forgets them.
    for (const auto &slot : c.map)
        if (slot.used) CHECK_EQ(pf_pool_free(&state.pool, slot.pool_off, slot.aligned_bytes), 0);
    pf_serve_close(&c);
    for (const auto &slot : c.map) CHECK(!slot.used && !slot.kept);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    pf_serve_init(&c, &state.fs, "/npu");

    // Closing the reverse service drops its bookkeeping without invoking a dead DSP.
    initPool();
    state.failUnmap = false;
    open(string(kStreamPath), read);
    CHECK(c.map[0].used);
    const unsigned unmaps = state.unmapCalls;
    pf_serve_close(&c);
    CHECK(!c.map[0].used);
    CHECK_EQ(state.unmapCalls, unmaps);

    // Reuse the PD and listener across dlopen/calculator_add/dlclose and reverse fclose_fd.
    // Cover the skeleton's FD close during dlopen and a dependency held until dlclose,
    // with an on-time or late forward reply after the reverse exchanges.
    enum CloseScenario {Skeleton, Dependency, LateDependency};
    for (const auto scenario : {Skeleton, Dependency, LateDependency}) {
        initPool();
        pf_serve_init(&c, &state.fs, "/npu");
        PfLateInvoke late{};
        uint32_t sequence = 0;
        const auto forward = [&](uint32_t handle, uint32_t sc, std::initializer_list<PfWireArg> args,
                                 bool timeout, const auto &dsp) {
            const uint64_t context = ((uint64_t)++sequence << 16) | (late.context ? 0x301 : 0x201);
            return calculator_invoke(state, late, context, handle, sc, args, timeout, dsp);
        };
        const auto reverseReply = [&](uint32_t expectedBytes, int32_t expected = PF_OK) {
            PfWireArg next[4];
            pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.pool.base), ++c.rctx, c.result,
                             view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, next);
            CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN), c.rctx);
            CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 4), expected);
            CHECK_EQ(next[1].length, expectedBytes);
        };
        // Skeleton is pad1 m187's exact path (fclose_fd of the skeleton inside the dlopen): 100 loops, the
        // brief's gate. Every 20th loop is preceded by a missing-module open on the same PD (5 negative loops).
        const unsigned connections = scenario == LateDependency ? 2 : 100;
        const unsigned unmappedBefore = state.unmapCalls, missingBefore = c.missing;
        unsigned negatives = 0;
        for (unsigned connection = 0; connection < connections; ++connection) {
            if (scenario == Skeleton && connection % 20 == 0) {
                // remote_handle_open("missing"): the reverse fopen_with_env_fd fails PF_EFAILED with no map, no
                // span, no unmap; the DSP answers the forward open with its dlerr and the PD stays up.
                uint8_t prim[16]{}, out[8]{}, errText[64]{};
                const PfBuf missing = string("missing");
                pf_put32(prim, missing.n);
                pf_put32(prim + 4, sizeof errText);
                const unsigned maps = state.mapCalls, unmaps = state.unmapCalls;
                const uint64_t used = state.pool.used_bytes;
                CHECK_EQ(forward(0, pf_sc(0, 2, 2), {{0, prim, 8, 0, 0}, {0, missing.p, missing.n, 0, 0},
                                 {0, out, 8, 0, 1}, {0, errText, sizeof errText, 0, 1}}, false, [&](auto arg) {
                    openEnv(string("libmissing_skel.so"), string(";"), read, PF_EFAILED);
                    PfWireArg next[4];
                    pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.pool.base), ++c.rctx, c.result,
                                     view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, next);
                    CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 4), PF_EFAILED);
                    CHECK_EQ(next[1].length, 0);
                    pf_put32(arg(2), 0);
                    pf_put32(arg(2) + 4, 110);
                }), 0);
                CHECK_EQ(pf_get32(out), 0);
                CHECK_EQ(pf_get32(out + 4), 110);
                CHECK_EQ(state.mapCalls, maps);
                CHECK_EQ(state.unmapCalls, unmaps);
                CHECK_EQ(state.pool.used_bytes, used);
                for (const auto &map : c.map) CHECK(!map.used);
                ++negatives;
            }
            // Model IOServiceOpen's admission check against the existing service.
            CHECK(!state.quarantined);
            const TestVnode &node = scenario == Skeleton ? gVnode : gLargeVnode;
            const PfBuf file = scenario == Skeleton ? name : largeName;
            const uint32_t moduleHandle = 2994080 + connection;
            uint32_t streamFd = 0;
            uint8_t prim[16]{}, out[8]{}, errText[64]{};
            const PfBuf calculator = string("calculator");
            pf_put32(prim, calculator.n);
            pf_put32(prim + 4, sizeof errText);
            CHECK_EQ(forward(0, pf_sc(0, 2, 2), {{0, prim, 8, 0, 0}, {0, calculator.p, calculator.n, 0, 0},
                             {0, out, 8, 0, 1}, {0, errText, sizeof errText, 0, 1}}, false, [&](auto arg) {
                CHECK(!strcmp((const char *)arg(1), "calculator"));
                openEnv(file, string(";"), read);
                CHECK_EQ(c.file_maps, connection + 1);
                CHECK_EQ(pf_get32(call.out[0].p + 4), node.size);
                reverseReply(16);
                if (scenario == Skeleton) {
                    const unsigned unmaps = state.unmapCalls;
                    const uint64_t spanOff = c.map[0].pool_off, spanBytes = c.map[0].aligned_bytes;
                    const uint64_t usedMapped = state.pool.used_bytes;
                    close(PF_SERVE_MAP_FD_BASE);
                    // The unmap was acknowledged and the span given back BEFORE the NEXT2 carries the reply.
                    CHECK_EQ(state.unmapCalls, unmaps + 1);
                    CHECK(!c.map[0].used);
                    CHECK(!pf_pool_holds(&state.pool, spanOff, spanBytes));
                    CHECK_EQ(state.pool.used_bytes, usedMapped - spanBytes);
                    reverseReply(0);
                } else {
                    const PfBuf stream = string(kStreamPath);
                    pf_put32(in, stream.n);
                    pf_put32(in + 4, read.n);
                    reverse(pf_sc(0, 3, 1), {{in, 8}, stream, read}, {4}, PF_OK, 1);
                    streamFd = pf_get32(call.out[0].p);
                    CHECK_EQ(streamFd, PF_SERVE_FD_BASE);
                    reverseReply(12);
                }
                pf_put32(arg(2), moduleHandle);
            }), 0);
            CHECK_EQ(pf_get32(out), moduleHandle);

            pf_put32(prim, 2);
            pf_put32(prim + 4, 3);
            CHECK_EQ(forward(moduleHandle, pf_sc(0, 2, 1), {{0, prim, 4, 0, 0}, {0, prim + 4, 4, 0, 0},
                             {0, out, 4, 0, 1}}, false, [&](auto arg) {
                pf_put32(arg(2), pf_get32(arg(0)) + pf_get32(arg(1)));
            }), 0);
            CHECK_EQ(pf_get32(out), 5);

            pf_put32(prim, moduleHandle);
            pf_put32(prim + 4, sizeof errText);
            const bool timeout = scenario == LateDependency && !connection;
            CHECK_EQ(forward(0, pf_sc(1, 1, 2), {{0, prim, 8, 0, 0}, {0, out, 4, 0, 1},
                             {0, errText, sizeof errText, 0, 1}}, timeout, [&](auto arg) {
                CHECK_EQ(pf_get32(arg(0)), moduleHandle);
                CHECK_EQ(pf_get32(arg(0) + 4), sizeof errText);
                if (scenario != Skeleton) {
                    // A heap unmap of an address this service never handed out names no span: AEE_ENOSUCHMAP.
                    pf_put64(in, 0x80000000);
                    pf_put64(in + 8, PF_POOL_ALIGN);
                    reverse(pf_sc(3, 1, 0), {{in, 16}}, {}, PF_ENOSUCHMAP, 1, PF_LOCAL_MEM);
                    reverseReply(0, PF_ENOSUCHMAP);
                    pf_put32(in, streamFd);
                    reverse(pf_sc(3, 1, 0), {{in, 4}}, {}, PF_OK);
                    reverseReply(0);
                    close(PF_SERVE_MAP_FD_BASE);     // INIT_MEM_UNMAP while remotectl_close is pending
                    reverseReply(0);
                    pf_put32(in, PF_LOCAL_MEM);
                    pf_put32(in + 4, sizeof errText);
                    reverse(pf_sc(1, 1, 2), {{in, 8}}, {4, sizeof errText}, PF_OK, 0, PF_LOCAL_REMOTECTL);
                    reverseReply(80);
                }
                if (!timeout) pf_put32(arg(1), 0);
            }), timeout ? ETIMEDOUT : 0);
            CHECK_EQ(pf_get32(out), timeout ? 5 : 0);

            // Model IOServiceClose with no client-owned DMA. A detached reply can
            // still arrive after the client is gone, including after the next open/add/close.
            CHECK(!c.map[0].used);
            CHECK(!state.quarantined);
            CHECK_EQ(state.pool.used_bytes, residentBytes + (scenario == LateDependency ? PF_POOL_ALIGN : 0));
            if (late.context) {
                CHECK_EQ(pf_pool_retire_invoke(&state.pool, &late, late.context + 0x10000), 0);
                CHECK(pf_pool_holds(&state.pool, late.offset, late.bytes));
            }
        }
        if (scenario == LateDependency) {
            uint8_t response[PF_RSP_BYTES]{};
            pf_put64(response, late.context);
            uint64_t ctx = 0;
            pf_rsp_parse(response, &ctx, nullptr);
            CHECK_EQ(pf_pool_retire_invoke(&state.pool, &late, ctx), 1);
            CHECK_EQ(pf_pool_retire_invoke(&state.pool, &late, ctx), 0);
        }
        CHECK_EQ(state.pool.used_bytes, residentBytes);
        CHECK_EQ(state.pool.allocs, state.pool.frees + 1);
        CHECK_EQ(c.file_maps, connections);
        CHECK_EQ(state.unmapCalls - unmappedBefore, connections);
        CHECK_EQ(c.file_unmaps, connections);
        CHECK_EQ(c.file_unmaps_kept, 0);
        CHECK_EQ(negatives, scenario == Skeleton ? 5u : 0u);
        CHECK_EQ(c.missing - missingBefore, negatives);
        CHECK_EQ(c.unknown, 0);
        pf_serve_close(&c);
    }

    // ---- the close the Step 3.6.20 RAM boot stalled on (ANA-fn-fastrpc-e0201): the forward close reaches
    // the shell's domain teardown, which opens "apps_std" again on a NEW reverse session (0x38b) and then
    // closes the mapped FD. Each answer is the call's own bytes, ready on the spot: nothing about the
    // method-35 reply waits on a forward request, and a repeated reverse open answers the same handle and
    // the same bytes. ----
    initPool();
    pf_serve_init(&c, &state.fs, "/npu");
    // The NEXT2 the kernel would send next: its out blob is the served call's reply, byte for byte.
    const auto next2Reply = [&](PfWireArg *args) {
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.pool.base), c.rctx, c.result,
                         view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, args);
        return std::vector<uint8_t>(arena + PF_SERVE_OUT_BLOB, arena + PF_SERVE_OUT_BLOB + c.out_length);
    };
    const auto moduleOpen = [&](const char *text) {
        uint8_t req[8];
        pf_put32(req, (uint32_t)strlen(text) + 1);
        pf_put32(req + 4, PF_SERVE_ERROR_BYTES);
        reverse(pf_sc(0, 2, 2), {{req, 8}, string(text)}, {8, PF_SERVE_ERROR_BYTES}, PF_OK, 0, PF_LOCAL_REMOTECTL);
        CHECK_EQ(pf_get32(call.out[0].p), PF_LOCAL_STD);
        // The reply's layout: the two length words, each buffer aligned to 8, the handle whole, the error text.
        CHECK_EQ(c.out_length, 4u + 4 + 8 + 4 + 4 + PF_SERVE_ERROR_BYTES);
        PfWireArg args[4];
        return next2Reply(args);
    };
    const std::vector<uint8_t> firstOpen = moduleOpen("apps_std");
    openEnv(name, string(";"), read);
    checkReply(0, residentBytes, gVnode);

    // The teardown's second reverse open, on the new session: the same handle, the same bytes.
    c.rctx = 0x38b;
    const std::vector<uint8_t> secondOpen = moduleOpen("apps_std");
    CHECK(secondOpen == firstOpen);
    CHECK_EQ(secondOpen.size(), firstOpen.size());
    CHECK_EQ(pf_get32(secondOpen.data() + 8), PF_LOCAL_STD);      // the handle word
    CHECK(std::all_of(secondOpen.begin() + 12, secondOpen.begin() + 16, [](uint8_t byte) {return byte == 0;}));
    CHECK(std::all_of(secondOpen.begin() + 24, secondOpen.end(), [](uint8_t byte) {return byte == 0;}));
    CHECK_EQ(pf_get32(secondOpen.data()), 8u);                    // the out-length words, then zeros
    CHECK_EQ(pf_get32(secondOpen.data() + 16), PF_SERVE_ERROR_BYTES);
    const uint32_t callsBefore = c.calls;

    // The file's fclose_fd: INIT_MEM_UNMAP is sent and acknowledged inside the call (Android's apps_std_fclose_fd
    // order), so by the time the NEXT2 carrying the PF_OK reply is prepared the DSP has dropped the map and the
    // span is back in the pool. Nothing is deferred behind a NEXT2 that may park (pad1 m187).
    c.rctx = 0x38b;
    const unsigned teardownUnmaps = state.unmapCalls;
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(c.result, PF_OK);
    CHECK_EQ(c.out_length, 0);
    CHECK(!c.map[0].used);
    CHECK_EQ(state.unmapCalls, teardownUnmaps + 1);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    CHECK_EQ(state.pool.allocs, state.pool.frees + 1);
    PfWireArg closeArgs[4];
    const std::vector<uint8_t> reply = next2Reply(closeArgs);
    CHECK(reply.empty());
    CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN), 0x38b);
    CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 4), PF_OK);
    CHECK_EQ(pf_get32(arena + PF_SERVE_PRIM_IN + 8), 0);
    CHECK_EQ(closeArgs[1].length, 0);
    CHECK(c.calls > callsBefore);          // the teardown's calls were served, past the capture's four
    CHECK_EQ(c.unknown, 0);
    CHECK_EQ(c.file_maps, 1);
    pf_serve_close(&c);
    CHECK_EQ(state.pool.used_bytes, residentBytes);
    CHECK_EQ(gVnode.opens, gVnode.closes);
}

static void late_inline_reply(void)
{
    PfPool pool;
    pf_pool_init(&pool, 0xd1a23000, 0x10000);
    uint64_t bytes = 0;
    const int64_t first = pf_pool_alloc(&pool, 128, &bytes);
    CHECK_S(first, 0);
    const PfLateInvoke payload{0x10110, (uint64_t)first, bytes};
    PfLateInvoke late{};
    // An unsent or completed invoke needs no retention.
    CHECK_EQ(pf_invoke_dma_finish(&late, payload, false, false), PF_INVOKE_FREE);
    CHECK_EQ(late.context, 0);
    CHECK_EQ(pf_invoke_dma_finish(&late, payload, true, true), PF_INVOKE_DETACH);
    // The first caller has timed out and closed. The next client and listener can still allocate.
    const int64_t again = pf_pool_alloc(&pool, 128, nullptr);
    const int64_t listener = pf_pool_alloc(&pool, 128, nullptr);
    CHECK_S(again, 0x1000);
    CHECK_S(listener, 0x2000);
    CHECK_EQ(pf_pool_retire_invoke(&pool, &late, 0x20110), 0); // same slot, different sequence
    CHECK(pf_pool_holds(&pool, (uint64_t)first, bytes));
    CHECK_EQ(pf_pool_retire_invoke(&pool, &late, 0x10110), 1);
    CHECK_EQ(pf_pool_retire_invoke(&pool, &late, 0x10110), 0);
    CHECK_S(pf_pool_alloc(&pool, 128, nullptr), first);
    CHECK(pf_pool_holds(&pool, (uint64_t)again, bytes));
    CHECK(pf_pool_holds(&pool, (uint64_t)listener, bytes));
    // A lost mapped or management reply quarantines the PD. Keep its payload record
    // so a confirmed PD exit can also return the span when no reply will ever arrive.
    CHECK_EQ(pf_invoke_dma_finish(&late, payload, true, false), PF_INVOKE_QUARANTINE);
    CHECK(pf_pool_holds(&pool, (uint64_t)first, bytes));
    CHECK_EQ(late.context, payload.context);
    CHECK_EQ(pf_pool_retire_invoke(&pool, &late, late.context), 1);
    CHECK_EQ(pool.used_bytes, 2 * bytes);
}

static void dma_pool()
{
    const PfDmaRange ready = {0xd151f000, PF_POOL_BYTES};
    const PfDmaRange kept[] = {{0x99ff0000, 4096}, ready, {0xd2e1f000, 4096}};
    uint8_t prop[sizeof ready + 5] = {};
    memcpy(prop, &ready, sizeof ready);
    CHECK_EQ(pf_dma_handoff(prop, sizeof prop, kept, sizeof kept).base, ready.base);
    CHECK_EQ(pf_dma_handoff(prop, sizeof prop, kept, sizeof kept).bytes, PF_POOL_BYTES);
    CHECK_EQ(pf_dma_handoff(prop, sizeof ready - 1, kept, sizeof kept).bytes, 0);
    CHECK_EQ(pf_dma_handoff(prop, sizeof prop, kept, sizeof kept[0] * 2 - 1).bytes, 0);
    CHECK_EQ(pf_dma_handoff(prop, sizeof prop, nullptr, 0).bytes, 0);
    CHECK(!pf_dma_range_ok({0, PF_POOL_BYTES}));
    CHECK(!pf_dma_range_ok({ready.base + 1, ready.bytes}));
    CHECK(!pf_dma_range_ok({ready.base, ready.bytes - 1}));
    CHECK(!pf_dma_range_ok({ready.base, UINT64_MAX}));
    CHECK(!pf_dma_range_ok({PF_DMA_LIMIT, PF_POOL_ALIGN}));
    CHECK(!pf_dma_range_ok({PF_DMA_LIMIT - PF_POOL_ALIGN, 2 * PF_POOL_ALIGN}));
    CHECK(pf_dma_range_ok({PF_DMA_LIMIT - PF_POOL_ALIGN, PF_POOL_ALIGN}));

    // The stock shell and its init memory leave room for independent
    // in-flight forward/listener messages without a 25 MiB VM allocation.
    PfPool pool;
    pf_pool_init(&pool, ready.base, ready.bytes);
    const uint64_t shell = 1334884;
    CHECK_EQ(pf_pool_alloc(&pool, PF_SERVE_BYTES, nullptr), 0);
    CHECK(pf_pool_alloc(&pool, shell, nullptr) > 0);
    CHECK(pf_pool_alloc(&pool, pf_init_mem_bytes(shell), nullptr) > 0);
    CHECK(pf_pool_alloc(&pool, PF_POOL_ALIGN, nullptr) > 0);
    CHECK(pf_pool_alloc(&pool, PF_POOL_ALIGN, nullptr) > 0);

    uint8_t dma[33], shadow[31], input[31];
    memset(input, 0x61, sizeof input);
    memset(dma, 0x55, sizeof dma);
    pf_dma_write(dma + 1, input, sizeof input);
    pf_dma_read(shadow, dma + 1, sizeof shadow);
    CHECK(!memcmp(shadow, input, sizeof input));
    pf_dma_zero(dma + 1, sizeof input);
    CHECK_EQ(dma[0], 0x55);
    CHECK_EQ(dma[sizeof dma - 1], 0x55);
    const uint8_t zeros[sizeof input] = {};
    CHECK(!memcmp(dma + 1, zeros, sizeof zeros));
}
static void dma_copies()
{
    constexpr size_t kOffsets = 16, kMaxBytes = 4096, kGuard = 16;
    constexpr size_t kBufferBytes = kGuard + kOffsets + kMaxBytes + kGuard;
    alignas(16) uint8_t source[kBufferBytes], dest[kBufferBytes];
    uint8_t reference[kBufferBytes];
    uint32_t random = 1;
    for (auto &byte : source) {
        random = random * 1664525u + 1013904223u;
        byte = static_cast<uint8_t>(random >> 24);
    }
    for (size_t src = 0; src < kOffsets; ++src) {
        for (size_t dst = 0; dst < kOffsets; ++dst) {
            const uint8_t *const from = source + kGuard + src;
            uint8_t *const to = dest + kGuard + dst;
            for (size_t bytes = 0; bytes <= kMaxBytes; ++bytes) {
                memset(reference, 0xa5, sizeof reference);
                memcpy(reference + kGuard + dst, from, bytes);
                memset(dest, 0xa5, sizeof dest);
                pf_dma_write(to, from, bytes);
                const bool writeOk = !memcmp(dest, reference, sizeof dest);
                memset(dest, 0xa5, sizeof dest);
                pf_dma_read(to, from, bytes);
                const bool readOk = !memcmp(dest, reference, sizeof dest);
                CHECK(writeOk);
                CHECK(readOk);
                if (!writeOk || !readOk) {
                    printf("DMA copy mismatch: source offset %zu, destination offset %zu, length %zu\n", src, dst, bytes);
                    return;
                }
            }
        }
    }
    for (size_t dst = 0; dst < kOffsets; ++dst) {
        for (size_t bytes = 0; bytes <= kMaxBytes; ++bytes) {
            memset(reference, 0xa5, sizeof reference);
            memset(reference + kGuard + dst, 0, bytes);
            memset(dest, 0xa5, sizeof dest);
            pf_dma_zero(dest + kGuard + dst, bytes);
            CHECK(!memcmp(dest, reference, sizeof dest));
        }
    }
    pf_dma_write(nullptr, nullptr, 0);
    pf_dma_read(nullptr, nullptr, 0);
    pf_dma_zero(nullptr, 0);

    // Put the last byte at an allocation boundary so ASan catches overreads
    // even when the destination canaries would survive. Exercise all alignments
    // of the WC address with independently misaligned input and output buffers.
    for (size_t offset = 0; offset < 8; ++offset) {
        for (size_t n = 1; n <= 65; ++n) {
            std::vector<uint8_t> input(1 + n), output(3 + n, 0xa5);
            std::vector<uint8_t> data(offset + 640 + n, 0xcc);
            std::copy_n(source, n, input.data() + 1);
            uint8_t *payload = data.data() + offset;
            PfWireArg args[] = {{0, input.data() + 1, n, 0, 0}, {0, output.data() + 3, n, 0, 1}};
            const uint64_t dsp = pf_dsp_addr(PF_BANK, 0x9d200000);
            CHECK_S(pf_wire_build(payload, 640 + n - 1, dsp, args, 2, pf_sc(0, 1, 1)), -2);
            CHECK_EQ(pf_wire_build(payload, 640 + n, dsp, args, 2, pf_sc(0, 1, 1)), 640 + n);
            CHECK(!memcmp(payload + 512, source, n));
            CHECK(std::all_of(payload + 640, payload + 640 + n, [](uint8_t v) {return !v;}));
            memcpy(payload + 640, source, n);
            CHECK_S(pf_wire_read_outputs(payload, args, 2), 0);
            CHECK(!memcmp(output.data() + 3, source, n));
            CHECK_EQ(output[2], 0xa5);
        }
    }
}
// ---- the shell's sources and its lazy retry (the installed system: no FAT dsp_a, the staged copy arrives later) ----
// A scripted shell: each open answers the next entry of the script (the last one repeats), its calls and the pauses are
// counted, and a loop that lost its bound answers EPERM at the 1000th open: the count fails, the test never hangs.
struct ScriptedShell {
    std::vector<int> answers;
    unsigned opens = 0, pauses = 0, stopAfter = UINT_MAX;
};
static int scriptedOpen(void *ctx) {
    ScriptedShell &s = *static_cast<ScriptedShell *>(ctx);
    if (s.opens >= 1000) return EPERM;
    const int answer = s.opens < s.answers.size() ? s.answers[s.opens] : s.answers.back();
    ++s.opens;
    return answer;
}
static void scriptedPause(void *ctx) {++static_cast<ScriptedShell *>(ctx)->pauses;}
static int scriptedStop(void *ctx) {
    const ScriptedShell &s = *static_cast<ScriptedShell *>(ctx);
    return s.pauses >= s.stopAfter;
}

static void shell_sources(void)
{
    // The answers that mean "not there yet" are Darwin's ENOENT and ENXIO; every other answer is final.
    CHECK_EQ(PF_SHELL_ENOENT, ENOENT);
    CHECK_EQ(PF_SHELL_ENXIO, ENXIO);
    CHECK(pf_shell_retryable(ENOENT));
    CHECK(pf_shell_retryable(ENXIO));
    CHECK(!pf_shell_retryable(0));
    CHECK(!pf_shell_retryable(EIO));
    CHECK(!pf_shell_retryable(EACCES));
    CHECK(!pf_shell_retryable(EFBIG));
    CHECK(!pf_shell_retryable(ENAMETOOLONG));
    CHECK(!pf_shell_retryable(-60));

    // The staged copy answers only a missing file of another library directory.
    CHECK(!strcmp(PF_LIBDIR_DEFAULT, "/usr/lib/npu-dsp"));
    CHECK(!strcmp(PF_LIBDIR_STAGED, "/private/var/piano/npu-dsp"));
    CHECK_EQ(pf_libdir_fallback(ENOENT, PF_LIBDIR_DEFAULT), 1);
    CHECK_EQ(pf_libdir_fallback(ENOENT, "/usr/local/share/npu"), 1);   // piano-fastrpc-libdir names its own
    CHECK_EQ(pf_libdir_fallback(ENOENT, PF_LIBDIR_STAGED), 0);        // the library directory is the staged copy: not twice
    CHECK_EQ(pf_libdir_fallback(ENXIO, PF_LIBDIR_DEFAULT), 0);        // only a missing file is looked up again
    CHECK_EQ(pf_libdir_fallback(EIO, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(EACCES, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(ENAMETOOLONG, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(0, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(ENOENT, nullptr), 0);

    // The waits: the bring-up's PF_SHELL_WAITS seconds; a retry a client's open released waits for nothing.
    CHECK_EQ(PF_SHELL_WAITS, 30);
    CHECK_EQ(pf_shell_wait(0), PF_SHELL_WAITS);
    CHECK_EQ(pf_shell_wait(1), 0);
    CHECK_EQ(pf_shell_wait(1000), 0);

    // The open loop: the bring-up's budget spent is the open's own answer (what the code said before any retry
    // existed), after exactly PF_SHELL_WAITS pauses and PF_SHELL_WAITS + 1 opens. (CHECK_S evaluates its first
    // argument twice when it fails: every call goes through ANSWER, never through the macro.)
    ScriptedShell s = {{ENOENT}};
    unsigned opens = 0;
    int answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(0), &opens);
    CHECK_S(answer, ENOENT);
    CHECK_EQ(s.opens, PF_SHELL_WAITS + 1);
    CHECK_EQ(s.pauses, PF_SHELL_WAITS);
    CHECK_EQ(opens, PF_SHELL_WAITS + 1);
    // ENXIO is waited for the same way; the shell arriving on the third open ends the loop there
    s = {{ENOENT, ENXIO, 0}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(0), &opens);
    CHECK_S(answer, 0);
    CHECK_EQ(s.opens, 3);
    CHECK_EQ(s.pauses, 2);
    CHECK_EQ(opens, 3);
    // a final answer on the fifth open is final at once: no sixth open, the budget is not spent
    s = {{ENOENT, ENOENT, ENOENT, ENOENT, EIO}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(0), &opens);
    CHECK_S(answer, EIO);
    CHECK_EQ(s.opens, 5);
    CHECK_EQ(s.pauses, 4);
    CHECK_EQ(opens, 5);
    s = {{EACCES}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(0), &opens);
    CHECK_S(answer, EACCES);
    CHECK_EQ(s.opens, 1);
    CHECK_EQ(s.pauses, 0);
    // A stop during the pause returns the last open's answer without reopening.
    s = {{ENOENT, ENXIO, 0}};
    s.stopAfter = 2;
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(0), &opens);
    CHECK_S(answer, ENXIO);
    CHECK_EQ(s.opens, 2);
    CHECK_EQ(opens, 2);
    CHECK_EQ(s.pauses, 2);
    // the retry an open released: exactly one open, no pause; its spent verdict is that open's answer again
    s = {{ENOENT}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(1), &opens);
    CHECK_S(answer, ENOENT);
    CHECK_EQ(s.opens, 1);
    CHECK_EQ(s.pauses, 0);
    s = {{0}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, pf_shell_wait(1), &opens);
    CHECK_S(answer, 0);
    CHECK_EQ(s.opens, 1);
    CHECK_EQ(s.pauses, 0);
    // no count asked for
    s = {{ENOENT}};
    answer = pf_shell_open_loop(scriptedOpen, scriptedPause, scriptedStop, &s, 0, nullptr);
    CHECK_S(answer, ENOENT);
    CHECK_EQ(s.opens, 1);

    // The park: one request per park. None while the worker brings up, serves or has failed for good; none for a second
    // open while the first one's retry is asked for or running (it waits for the same one); a retry that is again "not
    // there yet" parks again, and the next open is admitted.
    int32_t park = PF_PARK_NONE;
    uint32_t generation = 0;
    CHECK_EQ(pf_park_request(&park), 0);
    CHECK_EQ(park, PF_PARK_NONE);
    park = PF_PARK_PARKED;
    CHECK_EQ(pf_park_request(&park), 1);
    const uint32_t first = ++generation;
    CHECK_EQ(park, PF_PARK_RETRY);
    CHECK_EQ(pf_park_request(&park), 0);
    CHECK(pf_park_retry_pending(park, generation, first));
    park = PF_PARK_PARKED;
    CHECK(!pf_park_retry_pending(park, generation, first));
    // A second open requests a new retry before the first waiter can reacquire the lock.
    CHECK_EQ(pf_park_request(&park), 1);
    const uint32_t second = ++generation;
    CHECK(!pf_park_retry_pending(park, generation, first));
    CHECK(pf_park_retry_pending(park, generation, second));
    park = PF_PARK_NONE;            // serving, or failed for good at a later stage
    CHECK_EQ(pf_park_request(&park), 0);
    CHECK_EQ(park, PF_PARK_NONE);
    CHECK(!pf_park_retry_pending(park, generation, second));
}

// ---- the sysctl texts: the world-readable ready line carries state only ----
static void sysctl_texts(void)
{
    char ready[128], state[512];
    // The full state's header (root only) keeps its addresses, sizes and counters, byte-exact.
    const PfStatusFacts f = {1, 8, 0, 1, 2, 0x800000000ull, 0x1000000ull, 0x20000ull, 0x30000ull, 4, 3, 0};
    CHECK(pf_state_header_text(state, sizeof state, &f) > 0);
    CHECK(!strcmp(state,
        "piano-fastrpc version=1 enabled=1 stage=8 (serving) error=0 up=1 retries=2\n"
        "pool base=0x800000000 bytes=0x1000000 used=0x20000 high=0x30000 allocs=4 frees=3 failed=0\n"));
    // The ready line for the same facts: one line, state only, none of the state's fields.
    CHECK(pf_ready_text(ready, sizeof ready, f.stage, f.error, f.up) > 0);
    CHECK(!strcmp(ready, "stage=8 (serving) up=1 error=0"));
    CHECK(!strstr(ready, "0x"));       // no address, anywhere
    CHECK(!strchr(ready, '\n'));       // one line
    static const char *const forbidden[] = {
        "pool", "base=", "bytes=", "used=", "high=", "allocs=", "frees=", "failed=", "version=",
        "enabled=", "retries=", "note=", "text=", "calls=", "opens=", "irq", "glink", "handle=", "file_",
    };
    for (size_t i = 0; i < sizeof forbidden / sizeof forbidden[0]; ++i)
        CHECK(!strstr(ready, forbidden[i]));
    // Other states: the off stage, a failed bring-up (the negative stage prints as-is), an unknown stage.
    pf_ready_text(ready, sizeof ready, 0, 0, 0);
    CHECK(!strcmp(ready, "stage=0 (off) up=0 error=0"));
    pf_ready_text(ready, sizeof ready, -4, 2, 0);
    CHECK(!strcmp(ready, "stage=-4 (unsigned PD shell) up=0 error=2"));
    pf_ready_text(ready, sizeof ready, 99, 5, 1);
    CHECK(!strcmp(ready, "stage=99 (?) up=1 error=5"));
    pf_ready_text(ready, sizeof ready, 8, 0, 2);   // gUp only ever holds 0 or 1; the line normalizes
    CHECK(!strcmp(ready, "stage=8 (serving) up=1 error=0"));
    // A line that does not fit is detectable by the count and never overflows the buffer.
    char tiny[16];
    CHECK(pf_state_header_text(tiny, sizeof tiny, &f) > (int)sizeof tiny);
    CHECK(strlen(tiny) < sizeof tiny);
    CHECK(pf_ready_text(tiny, sizeof tiny, -4, 65535, 1) > (int)sizeof tiny);
    CHECK(strlen(tiny) < sizeof tiny);
}

int main(int argc, char **argv)
{
    gate();
    sysctl_texts();
    bank();
    smmu();
    init_create();
    wire();
    builders();
    invoke_option();
    dispatch_table();
    owner_death_wait();
    default_locking_off();
    wait_send_order();
    remote_track();
    pool();
    user_dma_growth();
    dma_pool();
    dma_copies();
    serve();
    heap_growth();
    rtld_reopen();
    uint8_t elf[kCalculatorSize];
    if (calculator_fixture(argc > 1 ? argv[1] : nullptr, elf)) {
        loader_stream(elf);
        std::vector<uint8_t> libcxx(kLibcxxSize);
        if (libcxx_fixture(argc > 2 ? argv[2] : getenv("PIANO_FASTRPC_LIBCXX_ELF"), libcxx)) {
            loader_fd_map(elf, libcxx);
        }
    }
    unmap_outcome();
    wire_tids();
    reply_wakes();
    late_inline_reply();
    shell_sources();
    printf("PianoFastrpc host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
