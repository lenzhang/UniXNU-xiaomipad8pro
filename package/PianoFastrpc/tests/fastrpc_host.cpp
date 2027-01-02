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
// next2 framing, the unpack's bounds), the loader's stream fallback and FD-mapped calculator close across connections with
// late DSP answers, and the sources of the shell on an installed system (no FAT dsp_a: the staged copy of its files).
// The DSP processes, their clients and the messages between them have a suite of their own (process_host.cpp).
#include "../PianoFastrpcPlan.h"
#include "../PianoFastrpcReply.h"
#include "../PianoFastrpcUser.h"
// The userland's selector numbers: identical tokens or this file does not compile (-Werror, macro redefinition).
#include "../../../tooling/native/fastrpc/include/cdsprpc_darwin.h"
static_assert(PF_UC_SEL_INVOKE == 0 && PF_UC_SEL_ALLOC == 1 && PF_UC_SEL_FREE == 2 &&
              PF_UC_SEL_MMAP == 3 && PF_UC_SEL_MUNMAP == 4 && PF_UC_SEL_SET_OPTION == 5 && PF_UC_SEL_GET_INFO == 6 &&
              PF_UC_SEL_MEM_MAP == 8 && PF_UC_SEL_MEM_UNMAP == 9 && PF_UC_SEL_END_PROCESS == 10 &&
              PF_UC_SEL_IMPORT == 11 && sizeof(PfDspInvokeIndirect) == 16 && sizeof(PfDspImportIn) == 16);
// Read-only imports: new numbers after the old table's end, which stays as it was.
static_assert(PF_UC_SEL_IMPORT_READ == 12 && PF_UC_SEL_IMPORT_RELEASE == 13 && PF_UC_SEL_WINDOW_MAP == 14 &&
              PF_UC_METHOD_COUNT == 15 && sizeof(PfDspImportReadIn) == 24 && sizeof(PfDspImportReadOut) == 16 &&
              sizeof(PfDspWindowMapIn) == 24 && sizeof(PfDspWindowMapOut) == 16 && offsetof(PfDspWindowMapOut, dsp) == 8);
#include "../PianoFastrpcWire.h"
#include "../PianoFastrpcPool.h"
#include "../PianoFastrpcFiles.h"
#include "../PianoFastrpcVfs.h"
#include "vfs_shim.h"
#include "fastrpc_sysctl_text.h"
#define PF_DMA_HOST_TEST
#include "../PianoFastrpcDma.h"
#include "user_client_maps.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <map>
#include <set>
#include <iterator>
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
    CHECK_EQ(k.trace, 0);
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
    // piano-fastrpc-stop=N truncates before stage N.
    on.stop = PF_CHANNEL;
    CHECK(pf_stage_allowed(&on, PF_POOL));
    CHECK(!pf_stage_allowed(&on, PF_CHANNEL));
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
    CHECK_EQ(PF_PAYLOAD_ZONE_BYTES, 0xd00000ull);
    CHECK_EQ(PF_FILE_ZONE_BYTES, 0xc00000ull);
    CHECK(!strcmp(pf_stage_name(PF_WAIT_DSP), "waiting for the CDSP"));
    CHECK(!strcmp(pf_stage_name(PF_SERVE), "serving"));
    for (const int step : {4, 6, 7}) CHECK(!strcmp(pf_stage_name(step), "?"));   // every client's process takes these now
    CHECK(!strcmp(pf_stage_name(PF_STOPPED), "stopped"));
    CHECK(!strcmp(pf_stage_name(PF_SMMU), "SMMU translation"));
    CHECK(!strcmp(pf_stage_name(-3), "buffer pool"));
    CHECK(!strcmp(pf_stage_name(99), "?"));
}

// ---- the stage-1 bank against the register model of pad2's SMMU (dma_shim.h) ----
static void smmu(void)
{
    using namespace fastrpcsmmu;
    const auto planned = [](SmmuModel &m) {return plan(m, 0x100000, SmmuModel::kTop, kStream, kStreams);};
    {   // an empty SMMU: the lowest free groups, the highest bank below the top, and every word in Linux's stage-1 shape
        SmmuModel m;
        m.reg[smrOffset(1)] = kValid | 0x60;            // another driver's route and bank, as on the tablet
        m.reg[s2crOffset(1)] = 81;
        m.reg[SmmuModel::cb(80)] = kSctlrM;             // a bank translating with no route yet
        m.reg[cbarOffset(80)] = kCbarStage1;
        m.reg[SmmuModel::cb(80) + kTtbr0Hi] = 79u << 16;   // ... whose ASID is 79: bank 79's number is not free
        const Bank p = planned(m);
        CHECK(!p.error);
        CHECK_EQ(p.bank, 78);
        CHECK_EQ(p.pasize, 1);
        const unsigned groups[] = {0, 2, 3, 4};
        for (unsigned k = 0; k < kStreams; ++k) CHECK_EQ(p.group[k], groups[k]);
        CHECK(m.writes.empty());
        CHECK(!install(p, SmmuModel::kRoot, m));
        const uint32_t cb = SmmuModel::cb(78);
        CHECK_EQ(m.reg[cb + kSctlr] & kSctlrRequired, kSctlrRequired);
        CHECK_EQ(m.reg[cb + kTtbr0Lo] | (uint64_t)(m.reg[cb + kTtbr0Hi] & 0xffff) << 32, SmmuModel::kRoot);
        CHECK_EQ(m.reg[cb + kTtbr0Hi] >> 16, 78);
        CHECK_EQ(m.reg[cb + kTcr], 32u | 1u << 23);
        CHECK_EQ(m.reg[cb + kTcr2], 1u | 7u << 15);
        CHECK_EQ(m.reg[cb + kActlr], 0x303);
        CHECK_EQ(m.reg[cba2rOffset(78)], 1);
        for (unsigned k = 0; k < kStreams; ++k) {
            CHECK_EQ(m.reg[smrOffset(groups[k])], kValid | kStream[k]);
            CHECK_EQ(m.reg[s2crOffset(groups[k])], 78);
        }
        CHECK_EQ(m.reg[s2crOffset(1)], 81);
        // The order: off, the table, the TLB, on; every route before any match; the global flush last.
        const size_t off = m.first(cb + kSctlr, 0), table = m.first(cb + kTtbr0Lo, uint32_t(SmmuModel::kRoot));
        const size_t flush = m.first(cb + kTlbiAll, ~0u), on = m.first(cb + kSctlr, kSctlrOn);
        CHECK(off < table && table < flush && flush < on);
        for (unsigned k = 0; k < kStreams; ++k) {
            CHECK(on < m.first(s2crOffset(groups[k]), 78));
            CHECK(m.first(s2crOffset(groups[3]), 78) < m.first(smrOffset(groups[k]), kValid | kStream[k]));
            CHECK(m.first(smrOffset(groups[k]), kValid | kStream[k]) < m.first(kTlbiAllNsnh, ~0u));
        }
        for (const auto &w : m.writes)
            if (w.off == kTlbiAllNsnh || w.off == kTlbGsync || w.off == cb + kTlbiAll || w.off == cb + kTlbSync) CHECK(w.value != 0);
        // A fault the DSP leaves behind is read whole and once. A stalled access is terminated after the clear, as in Linux.
        m.reg[cb + kFsr] = kFsrStalled | 2; m.reg[cb + kFsynr0] = 0x11; m.reg[cb + kFarLo] = 0x1000; m.reg[cb + kFarHi] = 1;
        const size_t before = m.writes.size();
        const Fault f = takeFault(p, m);
        CHECK(f.fsr == (kFsrStalled | 2) && f.fsynr0 == 0x11 && f.far == 0x100001000ull);
        CHECK(m.writes.size() == before + 2 && m.writes[before].off == cb + kFsr && m.writes[before + 1].off == cb + kResume);
        CHECK_EQ(takeFault(p, m).fsr, 0);
        CHECK_EQ(m.writes.size(), before + 2);
    }
    for (const uint32_t dropped : {1u << 12, 1u << 12 | kSctlrHupcf}) {   // a stray access, with HUPCF and where it reads back 0
        SmmuModel m;
        m.sctlrBits = ~dropped;
        const Bank p = planned(m);
        m.reg[p.cb() + kFsr] = 2;                       // left by an earlier user of the bank
        CHECK(!install(p, SmmuModel::kRoot, m));
        CHECK_EQ(m.reg[p.cb() + kFsr], 0);
        std::vector<uint64_t> &root = m.dram[SmmuModel::kRoot], &l2 = m.dram[0x900001000], &leaf = m.dram[0x900002000];
        for (auto *page : {&root, &l2, &leaf}) page->assign(512, 0);
        root[1] = tableEntry(0x900001000);
        l2[0] = tableEntry(0x900002000);
        leaf[3] = pageEntry(0xdff001000);
        for (const uint16_t sid : kStream) CHECK_EQ(m.access(sid, 0x140003010), 0xdff001010);
        CHECK_EQ(m.access(0x60, 0x140003010), 0);       // another device does not get through our bank
        CHECK_EQ(m.access(kStream[1], 0x140004000), 0);
        CHECK_EQ(m.access(kStream[0], 0x140003010) != 0, !(dropped & kSctlrHupcf));
        CHECK_EQ(takeFault(p, m).far, 0x140004000);
        CHECK_EQ(m.access(kStream[0], 0x140003010), 0xdff001010);
        CHECK_EQ(takeFault(p, m).fsr, 0);
    }
    constexpr uint32_t kMaskedMatch = kValid | PF_STREAM_ALT2_MASK << 16 | PF_STREAM_ALT2;
    {   // an entry that covers only our streams keeps its match and changes its bank
        SmmuModel m;
        m.reg[smrOffset(5)] = kMaskedMatch;
        m.reg[s2crOffset(5)] = 9;
        const Bank p = planned(m);
        CHECK(!p.error && p.group[2] == 5 && p.group[3] == 5 && p.existing[2] && !p.existing[0]);
        CHECK_EQ(p.bank, 81);
        CHECK(!install(p, SmmuModel::kRoot, m));
        CHECK_EQ(m.reg[smrOffset(5)], kMaskedMatch);
        CHECK_EQ(m.reg[s2crOffset(5)], 81);
        const size_t before = m.writes.size();
        withdraw(p, SmmuModel::kRoot, m);
        CHECK_EQ(m.reg[s2crOffset(5)], 9);
        CHECK_EQ(m.reg[smrOffset(5)], kMaskedMatch);
        CHECK_EQ(m.reg[smrOffset(0)] & kValid, 0);
        CHECK_EQ(m.reg[SmmuModel::cb(81) + kSctlr], 0);    // off, but only after the last route is gone
        size_t off = before, route = before;
        for (size_t i = before; i < m.writes.size(); ++i) {
            if (m.writes[i].off == SmmuModel::cb(81) + kSctlr) off = i;
            if (m.writes[i].off >= smrOffset(0) && m.writes[i].off < s2crOffset(128)) route = i;
        }
        CHECK(route > before && off > route);
        m.writes.clear();
        withdraw(p, SmmuModel::kRoot, m);                   // again: no route of ours is left
        CHECK_EQ(m.reg[s2crOffset(5)], 9);
    }
    {   // refusals: a wider group, two matches, no free group, a short output size, a geometry outside the window
        SmmuModel wide, twice, full, shortTop, odd, extended;
        extended.reg[kScr0] = kExtendedIds;
        CHECK(planned(extended).error);
        wide.reg[smrOffset(0)] = kMaskedMatch | 1u << 21;
        CHECK(planned(wide).error);
        twice.reg[smrOffset(0)] = twice.reg[smrOffset(1)] = kValid | PF_STREAM_PRIMARY;
        CHECK(planned(twice).error);
        for (unsigned g = 0; g < 124; ++g) full.reg[smrOffset(g)] = kValid | (0x2000 + g);
        CHECK(planned(full).error);
        full.reg[smrOffset(7)] = 0;
        CHECK(!planned(full).error);
        shortTop.reg[0x28] = 0x1101;                    // 32-bit output
        CHECK(planned(shortTop).error);
        CHECK(plan(shortTop, 0x100000, 0, kStream, kStreams).error);
        odd.reg[0x24] = 0x700000ff;
        CHECK(planned(odd).error);
        Bank refused = planned(wide);
        CHECK(install(refused, SmmuModel::kRoot, wide));
        CHECK(wide.writes.empty());
        SmmuModel m;
        const Bank p = planned(m);
        CHECK(install(p, 0x100000001000ull, m) && install(p, SmmuModel::kRoot + 8, m) && install(p, 0, m));
        CHECK(m.writes.empty());
        m.syncs = false;
        CHECK(install(p, SmmuModel::kRoot, m));
        for (unsigned g = 0; g < 127; ++g) CHECK_EQ(m.reg[smrOffset(g)], 0);   // no route to a bank that did not sync
    }
    // Another driver takes the bank or a group after plan() found it free. install() sees it before it writes a word there, the
    // other driver's words stay, and the next plan succeeds.
    const auto unchanged = [](const std::map<uint32_t, uint32_t> &words, SmmuModel &m) {
        bool same = true;
        for (const auto &w : words) same &= m.reg[w.first] == w.second;
        return same;
    };
    const std::map<uint32_t, uint32_t> thefts[] = {
        {{smrOffset(2), kValid | 0x1400}, {s2crOffset(2), 77}},                                                  // a group
        {{smrOffset(20), kValid | PF_STREAM_ALT1}, {s2crOffset(20), 77}},                                        // our stream
        {{smrOffset(20), kValid | 0x800}, {s2crOffset(20), 81}},                                                 // a route to it
        {{SmmuModel::cb(81) + kTtbr0Lo, 0x12345000}, {SmmuModel::cb(81) + kSctlr, 0x27}, {cbarOffset(81), kCbarStage1}},   // live
        {{SmmuModel::cb(81) + kTtbr0Lo, 0x12345000}},                                                            // half programmed
        {{SmmuModel::cb(40) + kSctlr, 1}, {cbarOffset(40), kCbarStage1}, {SmmuModel::cb(40) + kTtbr0Hi, 81u << 16}},       // our ASID
    };
    for (const auto &theft : thefts) {
        SmmuModel m;
        Bank p = planned(m);
        CHECK_EQ(p.bank, 81);
        for (const auto &w : theft) m.reg[w.first] = w.second;
        CHECK(install(p, SmmuModel::kRoot, m));
        withdraw(p, SmmuModel::kRoot, m);
        CHECK(m.writes.empty());
        CHECK(unchanged(theft, m));
        if (theft.count(SmmuModel::cb(81) + kTtbr0Lo)) m.reg[SmmuModel::cb(81) + kSctlr] = 0x27;   // it finishes meanwhile
        p = planned(m);
        if (theft.begin()->second == (kValid | PF_STREAM_ALT1)) {CHECK(p.existing[1] && p.s2cr[1] == 77);}
        CHECK(!install(p, SmmuModel::kRoot, m));
        if (theft.begin()->first != smrOffset(20) || p.existing[1] == 0) CHECK(unchanged(theft, m));
    }
    {   // the group goes while the bank is programmed: no route is written, and the bank does not stay on
        SmmuModel m;
        const Bank p = planned(m);
        m.after = [&](uint32_t off, uint32_t v) {
            if (off != SmmuModel::cb(81) + kSctlr || !v) return;
            m.reg[smrOffset(2)] = kValid | 0x1400;
            m.reg[s2crOffset(2)] = 77;
        };
        CHECK(install(p, SmmuModel::kRoot, m));
        m.after = nullptr;
        withdraw(p, SmmuModel::kRoot, m);
        CHECK(m.reg[smrOffset(2)] == (kValid | 0x1400) && m.reg[s2crOffset(2)] == 77);
        for (const unsigned g : {0u, 1u, 3u}) CHECK_EQ(m.reg[smrOffset(g)], 0);
        CHECK_EQ(m.reg[SmmuModel::cb(81) + kSctlr], 0);
        CHECK_EQ(planned(m).bank, 81);
    }
    for (const bool table : {false, true}) {   // both drivers wrote the same bank: ours goes, theirs keeps it on
        SmmuModel m;
        Bank p = planned(m);
        m.after = [&](uint32_t off, uint32_t) {
            if (off != smrOffset(p.group[3])) return;
            if (table) m.reg[SmmuModel::cb(81) + kTtbr0Lo] = 0x12345000;
            m.reg[smrOffset(20)] = kValid | 0x800;
            m.reg[s2crOffset(20)] = 81;
        };
        CHECK(install(p, SmmuModel::kRoot, m));
        m.after = nullptr;
        withdraw(p, SmmuModel::kRoot, m);
        CHECK(m.reg[SmmuModel::cb(81) + kSctlr] & kSctlrM);    // never untranslated under a stream that is not ours
        if (table) CHECK_EQ(m.reg[SmmuModel::cb(81) + kTtbr0Lo], 0x12345000);
        CHECK_EQ(m.reg[smrOffset(20)], kValid | 0x800);
        for (unsigned k = 0; k < kStreams; ++k) CHECK_EQ(m.reg[smrOffset(p.group[k])] & kValid, 0);
        p = planned(m);
        CHECK(!p.error && p.bank == 80);
        CHECK(!install(p, SmmuModel::kRoot, m));
    }
}

// ---- the address space and the table: buffers over scattered pages, walked as the SMMU does ----
static void translation(void)
{
    using namespace fastrpcsmmu;
    // The CPU's view of the table pages, at physical addresses with no order between them.
    std::map<uint64_t, std::vector<uint64_t>> leaves;
    std::vector<uint64_t> root(kRootPages * 512, ~0ull);
    const uint64_t rootPa[kRootPages] = {0xb00005000, 0x9000, 0xa000, 0xb000, 0xc000};
    initRoot(root.data(), rootPa);
    for (unsigned gib = 0; gib < 512; ++gib)
        CHECK_EQ(root[gib], gib < kL1Entries ? tableEntry(rootPa[1 + gib]) : 0);   // one table per 1 GiB, none past 4 GiB
    const auto table = [&](uint64_t pa) -> const uint64_t * {
        for (unsigned i = 0; i < kRootPages; ++i) if (pa == rootPa[i]) return root.data() + i * 512;
        const auto found = leaves.find(pa);
        return found == leaves.end() ? nullptr : found->second.data();
    };
    const auto at = [&](uint64_t iova) {return walk(rootPa[0], iova, table);};
    PfIova space;
    pf_iova_init(&space);
    uint64_t nextTable = 0xc00000000;
    struct Buffer {uint64_t iova, bytes; std::vector<uint64_t> pages, tables;};
    const auto map = [&](uint64_t bytes, uint64_t firstPa) {
        Buffer b{pf_iova_alloc(&space, bytes), bytes, {}, {}};
        CHECK(b.iova != 0);
        for (uint64_t o = 0; o < bytes; o += kPage) b.pages.push_back(firstPa + (o ^ 0x5000) * 3 / kPage * kPage);
        for (uint32_t i = 0; i < pf_iova_blocks(bytes); ++i) {
            const uint64_t pa = nextTable;
            nextTable += 7 * kPage;
            auto &leaf = leaves[pa];
            leaf.assign(512, 0);
            for (uint64_t k = i * 512ull; k < b.pages.size() && k < (i + 1) * 512ull; ++k) leaf[k % 512] = pageEntry(b.pages[k]);
            blockEntry(root.data(), b.iova)[i] = tableEntry(pa);
            b.tables.push_back(pa);
        }
        return b;
    };
    const auto unmap = [&](Buffer &b) {
        for (uint32_t i = 0; i < pf_iova_blocks(b.bytes); ++i) blockEntry(root.data(), b.iova)[i] = 0;
        for (const uint64_t pa : b.tables) leaves.erase(pa);
        pf_iova_free(&space, b.iova, b.bytes);
    };
    const auto whole = [&](const Buffer &b) {
        bool ok = true;
        for (uint64_t o = 0; o < b.bytes; o += kPage) ok &= at(b.iova + o + 0x123) == b.pages[o / kPage] + 0x123;
        return ok;
    };
    for (const uint64_t probe : {0ull, 0x40000000ull, 0x80000000ull, 0xfffff000ull}) CHECK_EQ(at(probe), 0);
    CHECK_EQ(pageEntry(0xdff001000), 0xdff001e43);      // Linux's stage-1 word: nG AF SH_OS AP[1], attribute 0, page
    CHECK_EQ(tableEntry(0xdff001000), 0xdff001003);

    // The control arena and the subject network's own buffers (host-measured sizes), then a language model.
    std::vector<Buffer> live;
    uint64_t firstPa = 0x880000000;
    for (const uint64_t bytes : {uint64_t(PF_POOL_BYTES), uint64_t(8282112), uint64_t(69632), uint64_t(24989696), uint64_t(36179968), uint64_t(380) << 20}) {
        live.push_back(map(pf_dma_allocation_bytes(bytes), firstPa));
        firstPa += 0x30000000;
    }
    for (const auto &b : live) {
        CHECK(whole(b));
        CHECK_EQ(at(b.iova + b.bytes), 0);              // an overrun faults, it never reaches the neighbour
        CHECK_EQ(at(b.iova - 1), 0);
        uint64_t align = PF_IOVA_BLOCK;
        while (align < b.bytes && align < 16ull << 20) align *= 2;
        CHECK_EQ(b.iova % align, 0);                    // naturally aligned, as Linux's, up to 16 MiB
        CHECK_EQ(pf_dsp_addr(PF_BANK, b.iova) >> 32, PF_BANK);
        CHECK_EQ(pf_dsp_addr(PF_BANK, b.iova + b.bytes - 1) >> 32, PF_BANK);
    }
    // Only the freed buffer goes away, and its run is handed out again.
    const uint64_t again = live[3].iova;
    unmap(live[3]);
    CHECK_EQ(at(again), 0);
    live.erase(live.begin() + 3);
    for (const auto &b : live) CHECK(whole(b));
    live.push_back(map(24989696, 0xd00000000));
    CHECK_EQ(live.back().iova, again);
    CHECK(whole(live.back()));
    CHECK_EQ(live.front().iova, 0xfe000000);
    for (auto &b : live) unmap(b);
    CHECK_EQ(space.used, 0);
    CHECK(leaves.empty());
    // The range's two ends translate, their neighbours fault.
    Buffer all = map(1ull << 30, 0x880000000);
    CHECK_EQ(all.iova, 0xc0000000);
    CHECK_EQ(at(0xc0000000), all.pages.front());
    CHECK_EQ(at(0xfffff000), all.pages.back());
    CHECK_EQ(at(0xbffff000), 0);
    CHECK_EQ(at(0x100000000ull), 0);
    unmap(all);
}

// The compute bank's addresses, as every buffer gets them. The range is written out here: the other devices' global pages begin at
// its two ends, so an address outside it lets the DSP reach their memory.
struct Space {
    PfIova space;
    std::map<uint64_t, uint64_t> runs;                  // address -> end, in whole blocks
    bool ok = true;                                     // every address so far was inside the range and its run free
    Space() {pf_iova_init(&space);}
    uint64_t take(uint64_t bytes) {
        const uint64_t base = pf_iova_alloc(&space, bytes);
        if (!base) return 0;
        const uint64_t end = base + (bytes + 0x1fffff) / 0x200000 * 0x200000;
        const auto next = runs.lower_bound(base);
        ok &= base % 0x200000 == 0 && base >= PF_IOVA_BASE && end <= PF_IOVA_END;
        ok &= next == runs.end() || end <= next->first;
        ok &= next == runs.begin() || std::prev(next)->second <= base;
        runs[base] = end;
        return base;
    }
    void give(uint64_t base, uint64_t bytes) {
        pf_iova_free(&space, base, bytes);
        runs.erase(base);
    }
    // The longest run of blocks that no buffer owns: what a request is refused against.
    uint64_t longest() const {
        uint64_t at = PF_IOVA_BASE, best = 0;
        for (const auto &r : runs) {best = std::max(best, r.first - at); at = r.second;}
        return std::max(best, (uint64_t)PF_IOVA_END - at);
    }
};
static void address_range()
{
    constexpr uint64_t mib = 1 << 20;
    {   // DirectInfer's session: the arena, seven windows of its weights, and then a buffer of 157 MiB fits beside them, and another.
        Space s;
        CHECK(s.take(PF_POOL_BYTES));
        for (int i = 0; i < 7; ++i) CHECK(s.take(436 * mib) % (16 * mib) == 0);
        CHECK(s.take(157 * mib) && s.take(157 * mib) && s.ok);
        Space small;                                             // up to 16 MiB a run is aligned to its own size, as before
        for (const uint64_t m : {2, 4, 8, 16}) CHECK(small.take(m * mib) % (m * mib) == 0);
    }
    {   // The arena and 64 MiB client buffers until none is left: the next one is refused, never placed on another device's pages.
        Space s;
        CHECK_EQ(s.take(PF_POOL_BYTES), 0xfe000000);
        std::vector<uint64_t> client;
        while (const uint64_t base = client.size() < 64 ? s.take(64 * mib) : 0) client.push_back(base);
        CHECK(s.ok);
        CHECK_EQ(client.size(), 55);
        CHECK_EQ(s.space.used, 13 + 55 * 32);
        for (int again = 0; again < 3; ++again) CHECK_EQ(s.take(64 * mib), 0);
        CHECK_EQ(s.space.used, 13 + 55 * 32);           // a refusal takes nothing
        CHECK(s.take(32 * mib) && s.ok);                // what is still free is still used
        s.give(client[7], 64 * mib);
        CHECK_EQ(s.take(64 * mib), client[7]);          // ... and what comes back is handed out again
        CHECK_EQ(s.take(64 * mib), 0);
        CHECK(s.ok);
    }
    {   // The driver's own page run and the arenas of all processes sharing a hypothetical space.
        Space s;
        CHECK(s.take(PF_DRIVER_POOL_BYTES));
        for (unsigned i = 0; i < PF_CLIENTS; ++i) CHECK(s.take(PF_POOL_BYTES));
        CHECK_EQ(s.space.used, 1 + PF_CLIENTS * 13);
        std::vector<uint64_t> buffers;
        while (const uint64_t at = buffers.size() < 64 ? s.take(64 * mib) : 0) buffers.push_back(at);
        CHECK_EQ(buffers.size(), 51);
        CHECK_EQ(s.longest(), 6 * mib);
        s.give(buffers.back(), 64 * mib);
        for (unsigned i = 0; i < PF_CLIENTS; ++i) CHECK(s.take(6 * mib));   // and every process's heap can still grow
        CHECK(s.ok);
    }
    {   // One request: at most the whole range. Absolute alignment to the request's size, 16 MiB at most, first fit at the top.
        Space s;
        for (const uint64_t bytes : {uint64_t(0), uint64_t(PF_IOVA_BYTES + 1), uint64_t(UINT64_MAX)}) CHECK_EQ(s.take(bytes), 0);
        CHECK_EQ(s.take(1024 * mib), 0xc0000000);
        s.give(0xc0000000, 1024 * mib);
        CHECK_EQ(s.space.used, 0);
        const uint64_t top = s.take(2 * mib), large = s.take(700 * mib);
        CHECK_EQ(top, 0xffe00000);
        CHECK_EQ(large, 0xd4000000);                    // 2 MiB and the rest of 16 MiB stay free above it
        const uint64_t odd = s.take(260 * mib);
        CHECK_EQ(odd, 0xc3000000);
        CHECK(s.ok);
        Space full;
        CHECK_EQ(full.take(3072 * mib), 0x40000000);    // the whole range but 512 MiB
    }
    Space s;                                            // random churn: refused exactly when no run is long enough
    uint32_t random = 1;
    unsigned refused = 0, placed = 0;
    bool exact = true;
    std::vector<std::pair<uint64_t, uint64_t>> live;
    for (unsigned step = 0; step < 20000; ++step) {
        random = random * 1664525u + 1013904223u;
        if (live.size() > 40 || (live.size() && random >> 30 == 3)) {
            const size_t i = (random >> 8) % live.size();
            s.give(live[i].first, live[i].second);
            live.erase(live.begin() + ptrdiff_t(i));
        } else {
            const uint64_t bytes = 1 + (random >> 4) % (200u << 20), longest = s.longest();
            const uint64_t base = s.take(bytes);
            exact &= (base != 0) == (bytes <= longest);
            if (base) live.push_back({base, bytes}), ++placed;
            else ++refused;
        }
        CHECK(s.ok);
    }
    CHECK(exact);
    CHECK(refused > 1000 && placed > 1000);
    for (const auto &r : live) s.give(r.first, r.second);
    CHECK_EQ(s.space.used, 0);
    CHECK_EQ(s.take(1024 * mib), 0xc0000000);           // nothing was lost
    CHECK(s.ok);

}

// ---- the DSP address arithmetic ----
static void bank(void)
{
    // bank << 32 | the address in the bank's 32-bit space
    CHECK_EQ(pf_dsp_addr(1, 0x9d201000), 0x19d201000ull);
    CHECK_EQ(pf_dsp_addr(3, 0x12345678), 0x312345678ull);
    CHECK_EQ(pf_dsp_addr(1, 0x100001000ull), 0x100001000ull);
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

    // Direct user copies and the driver's kernel args must produce identical payloads, including the padding.
    uint8_t slotBytes[1024];
    memset(slotBytes, 0xcd, sizeof slotBytes);
    PfWireArg slots[] = {{0, nullptr, 5, 0, 0}, {0, nullptr, 8, 0, 1}};
    CHECK_S(pf_wire_layout(slotBytes, used3 - 1, dsp, slots, 2, pf_sc(6, 1, 1)), -2);
    CHECK_EQ(pf_wire_layout(slotBytes, used3, dsp, slots, 2, pf_sc(6, 1, 1)), used3);
    CHECK(slots[0].bytes == slotBytes + 512 && slots[1].bytes == slotBytes + 640);
    memcpy(slotBytes + 512, text, sizeof text);
    CHECK(!memcmp(slotBytes, payload, used3));
    CHECK_EQ(slotBytes[used3], 0xcd);
    // An untrusted reply cannot redirect a copy by rewriting a remote pointer.
    pf_put64(slotBytes + 16, UINT64_MAX);
    CHECK(slots[1].bytes == slotBytes + 640);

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
    PfWireArg wrongbank[1] = {{pf_dsp_addr(9, 0x1000), nullptr, 16, 1, 0}};   // there is no compute-cb@9 on the CDSP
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
        CHECK_EQ(pf_invoke_option(16 + 32 * 24, n, s, &ms, nullptr), 0);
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
        CHECK_EQ(pf_invoke_option(with, n, s, &ms, nullptr), 1);   // pad2 12-19: n=1 (wait_signal) answered -1 here
        CHECK_EQ(ms, 0);                            // 0: the wait has no limit
        pf_put32(opt, 4000);
        CHECK_EQ(pf_invoke_option(with, n, s, &ms, nullptr), 1);
        CHECK_EQ(ms, 4000);
        pf_put32(opt + 4, 1);
        CHECK_EQ(pf_invoke_option(with, n, s, &ms, nullptr), -1);   // the flags word is reserved
        CHECK_EQ(pf_invoke_option(with + 4, n, s, &ms, nullptr), 0);   // a longer structure: no option
        uint64_t handles = ~0ull;
        CHECK_EQ(pf_invoke_option(with + 8, n, s, &ms, &handles), 0);  // untagged extension
        CHECK_EQ(handles, 0);
        const PfDspInvokeIndirect indirect = {12, PF_INVOKE_INDIRECT, (1ull << 63) | 1};
        memcpy(opt, &indirect, sizeof indirect);
        CHECK_EQ(pf_invoke_option(with + 8, n, s, &ms, &handles), 1);
        CHECK_EQ(handles, indirect.handles);
        CHECK_EQ(ms, 12);
        CHECK_EQ(pf_invoke_option(with - 4, n, s, &ms, nullptr), 0);   // padding after the args: no option
        CHECK_EQ(pf_invoke_option(16 + (uint64_t)n * 24 - 1, n, s, &ms, nullptr), -1);   // too short for the args
    }
    // dspqueue's wait_signal exactly as the port sends it: sc MAKE(0, 6, 0, 1), one 4-byte output on the stack,
    // timeout 0 (48 bytes)
    fill(1);
    pf_put32(s + 40, 0);
    pf_put32(s + 44, 0);
    ms = 7;
    CHECK_EQ(pf_invoke_option(48, 1, s, &ms, nullptr), 1);
    CHECK_EQ(ms, 0);
    fill(33);
    CHECK_EQ(pf_invoke_option(16 + 32 * 24 + 8, 33, s, &ms, nullptr), -1);   // over the kernel's arg bound
    CHECK_EQ(pf_invoke_option(16 + 32 * 24 + 8, 33, s, nullptr, nullptr), -1);
    fill(0);
    CHECK_EQ(pf_invoke_option(16, 0, s, nullptr, nullptr), 0);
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
    const Entry table[PF_UC_METHOD_COUNT] = {{0}, {1}, {2}, {3}, {4}, {5}, {6}, {-7}, {8}, {9}, {10}, {11}, {12}, {13}, {14}};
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
    CHECK_EQ(PF_UC_SEL_END_PROCESS, 10u);
    CHECK_EQ(PF_UC_SEL_IMPORT, 11u);
    CHECK_EQ(pf_uc_dispatch_entry(table, PF_UC_METHOD_COUNT, PF_UC_SEL_IMPORT)->id, 11);
}

// ---- a client's wait: the owner's death ends it (Step 78 and 79 reviews) ----
static void owner_death_wait(void)
{
    // The slice rule: a wakeup never ends the wait by itself; a timed-out or interrupted slice ends it when the owner is
    // gone; a signal's interruption (owner alive) keeps it waiting.
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_WOKEN, true), false);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, false), false);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_TIMED_OUT, true), true);
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_INTERRUPTED, true), true);    // the review's P1 shape
    CHECK_EQ(pf_wait_slice_ends(PF_SLICE_INTERRUPTED, false), false);
    // Each slice is capped at the caller's own deadline.
    CHECK_EQ(pf_wait_slice_deadline(500, true, 1000000000ull), 500u);
    CHECK_EQ(pf_wait_slice_deadline(500, true, 200), 200u);
    CHECK_EQ(pf_wait_slice_deadline(500, false, 0), 500u);
    CHECK_EQ(pf_wait_slice_deadline(500, false, 200), 500u);  // an unbounded idle listener has no artificial 1 ms poll

    // The driver's loop with a clock of its own. LIMIT 0: none. The owner is killed after `kill` slices, 0: never. XNU closes
    // the client only after the dying task's threads are gone, so the wait must end at the first slice after the kill.
    const uint64_t ctx = 0x1234;
    struct Waited {int rc; unsigned slices; uint64_t now;};
    const auto wait = [&](PfReply &reply, uint64_t limit, unsigned kill, unsigned answer) {
        Waited w{0, 0, 0};
        int ended = 0;
        w.rc = reply.wait([&] {return ended;}, [&] {
            const bool dead = kill && ++w.slices >= kill;
            if (!kill) ++w.slices;
            if (w.slices > 1000) return true;                    // the test's own bound, never the driver's
            w.now = pf_wait_slice_deadline(w.now + 500, limit != 0, limit);
            if (w.slices == answer) reply.complete(ctx, 5);
            if (pf_wait_slice_ends(dead ? PF_SLICE_INTERRUPTED : PF_SLICE_TIMED_OUT, dead)) ended = EINTR;
            return limit && w.now >= limit;
        });
        return w;
    };
    PfReply reply{ctx, 0, false};
    Waited w = wait(reply, 0, 3, 0);                              // dspqueue's receive thread on an idle queue
    CHECK(w.rc == EINTR && w.slices == 3);
    w = wait(reply, 1000000000ull, 4, 0);                         // not at the limit
    CHECK(w.rc == EINTR && w.slices == 4);
    w = wait(reply, 1200, 0, 0);
    CHECK(w.rc == ETIMEDOUT && w.slices == 3 && w.now == 1200);
    w = wait(reply, 1200, 3, 3);                                  // an answer in the last slice wins over both
    CHECK(w.rc == 0 && reply.value == 5);
}

// A kext source file, for the contracts that only its text can show. Empty when it cannot be read, and then they fail.
static std::string sourceText(const char *name)
{
    std::string path = __FILE__, text;
    path = path.substr(0, path.find_last_of('/') + 1) + "../" + name;
    FILE *f = fopen(path.c_str(), "r");
    CHECK(f != nullptr);
    if (!f) return text;
    char chunk[4096];
    size_t got;
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, got);
    fclose(f);
    return text;
}

// ---- IOKit's default locking (pad2 12-19 RAM boot 3, a spindump): XNU puts every external method under the
// client's read lock and IOConnectMapMemory64 / the client's death under its write lock unless the client sets
// IOUserClientDefaultLocking to false, so the parked wait form blocked the queue's next rpcmem map and SIGKILL. The
// user client must opt out in initWithTask (read right after newUserClient). A source contract: XNU is not on the host.
static void default_locking_off(void)
{
    const std::string text = sourceText("PianoFastrpcUserClient.cpp");
    const size_t init = text.find("PianoFastrpcUserClient::initWithTask(task_t owningTask");
    const size_t end = init == std::string::npos ? init : text.find("\n}\n", init);
    CHECK(init != std::string::npos && end != std::string::npos);
    if (init == std::string::npos || end == std::string::npos) return;
    const std::string body = text.substr(init, end - init);
    CHECK(body.find("setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse)") != std::string::npos);
    // and nothing turns it back on
    CHECK(text.find("kIOUserClientDefaultLockingKey, kOSBooleanTrue") == std::string::npos);
    // A close ends the client's process and only then lets the object go.
    const size_t close = text.find("IOReturn PianoFastrpcUserClient::clientClose() {");
    CHECK(close != std::string::npos && text.find("pf_uc_close(", close) < text.find("\n}\n", close));
}

// ---- the pool's lifetime ----
static void pool(void)
{
    PfPool p;
    pf_pool_init(&p, 0x9d200000, 0, 0x1900000);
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
    pf_pool_init(&p, 0x1000, 0, 0x1000);
    CHECK_S(pf_pool_alloc(&p, 0x2000, &whole), -3);
    CHECK_S(pf_pool_alloc(&p, 0x1000, &whole), 0);
    CHECK_S(pf_pool_alloc(&p, 0x1000, &whole), -1);
    CHECK_EQ(p.failed, 1);
    CHECK_S(pf_pool_free(&p, 0, 0x1000), 0);
    CHECK_S(pf_pool_free(&p, 0, 0x1000), -1);             // double free refused
    CHECK_S(pf_pool_free(&p, 0x500, 0x1000), -1);         // misaligned/unknown refused
    // the free-list's capacity
    pf_pool_init(&p, 0, 0, 0x400000);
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
    pf_pool_init(&p, 0, 0, 0x100000);
    const int64_t x = pf_pool_alloc(&p, 0x80000, nullptr);
    CHECK(x >= 0);
    CHECK_EQ(p.high_water, 0x80000ull);
}

// ---- the DSP's memory, run: PianoFastrpcDma.cpp over the shim's pages and SMMU ----
void pf_dma_unconfirmed()
{
    dmashim::rule(!dmashim::lockHeld, "pf_dma_unconfirmed() under the lock");
    ++dmashim::unconfirmed;
}
struct DmaState {
    size_t objects = dmashim::objects.size(), wired = dmashim::wired.size(), tables = dmashim::smmu.dram.size();
    size_t runs = dmashim::wiredRuns.size(), sources = dmashim::sources, live = dmashim::live;
    int allocations = dmashim::allocations;
    uint64_t bytes = pf_dma_facts().bytes;
    unsigned blocks = pf_dma_facts().blocks;
    bool operator==(const DmaState &) const = default;
};
// Every page of the buffer, as the DSP reaches it: its own, and wired.
static bool dma_reads_whole(PfBufferMemory *b, uint16_t sid = PF_STREAM_PRIMARY)
{
    for (uint64_t o = 0; o < b->bytes(); o += 4096) {
        const uint64_t pa = dmashim::smmu.access(sid, b->dsp() + o);
        if (!pa || pa != b->getPhysicalSegment(o, nullptr, 0) || !dmashim::isWired(pa)) return false;
    }
    return true;
}
static size_t said(const char *text)
{
    size_t n = 0;
    for (size_t at = 0; (at = dmashim::log.find(text, at)) != std::string::npos; ++at) ++n;
    return n;
}
static void dma_start(uint64_t ram = 24717201408ull)        // pad2's hw.memsize
{
    dmashim::smmu = SmmuModel{};
    dmashim::log.clear();
    dmashim::unconfirmed = 0;
    CHECK(pf_dma_init(ram));
}
static void dma_run()
{
    using namespace fastrpcsmmu;
    SmmuModel &m = dmashim::smmu;
    char text[512];
    PfDmaFacts facts;
    {   // two buffers and the arena: mapped over scattered pages, reached by every stream, and all of it back at the end
        dma_start();
        facts = pf_dma_facts();
        pf_dma_state_text(text, sizeof text, &facts);
        CHECK(!strcmp(text, "dma off\n"));
        const DmaState empty;
        CHECK_EQ(pf_dma_start(), 0);
        CHECK_EQ(said("translate through bank 81"), 1);
        CHECK_EQ(said("SCTLR 0x127, ACTLR 0x303"), PF_CLIENTS);      // HUPCF kept, ASIDPNE dropped: every bank
        CHECK_EQ(said("translate through bank "), PF_CLIENTS);
        const DmaState idle;
        CHECK_EQ(idle.bytes, PF_CLIENTS * kRootPages * kPage);
        CHECK_EQ(idle.objects, empty.objects + PF_CLIENTS);  // one root table per compute-cb bank
        CHECK_EQ(pf_dma_facts().banks, PF_CLIENTS);
        PfBufferMemory *arena = PfBufferMemory::make(PF_POOL_BYTES, true), *a = PfBufferMemory::make(24989696);
        CHECK(arena && a);
        CHECK(arena->getBytesNoCopy() && !a->getBytesNoCopy());
        CHECK_EQ(arena->iova, 0xfe000000);
        for (const uint16_t sid : kStream) CHECK(dma_reads_whole(a, sid));
        CHECK(dma_reads_whole(arena));
        facts = pf_dma_facts();
        pf_dma_state_text(text, sizeof text, &facts);
        CHECK(!strcmp(text, "dma bytes=51511296 high=51511296 limit=18537897984 failed=0 no_address=0 maps=2 unmaps=0 blocks=25 read_only=0 total=20422234112\n"
                            "smmu bank=81 banks=10 faults=0 fsr=0 fsynr0=0 fault_address=0\n"));
        // machdep.piano_fastrpc_reserve_mb: what is refused, and that only total follows.
        CHECK(pf_dma_reserve_mb() == 4096 && pf_dma_set_reserve_mb(2559) == EINVAL && pf_dma_set_reserve_mb(24717201408ull / (1 << 20) + 1) == EINVAL);
        CHECK(pf_dma_facts().total == facts.total && !pf_dma_set_reserve_mb(2560) && pf_dma_reserve_mb() == 2560);
        CHECK(pf_dma_facts().total == facts.total + (1536ull << 20) && pf_dma_facts().limit == facts.limit && pf_dma_facts().bytes == facts.bytes);
        CHECK(!pf_dma_set_reserve_mb(4096) && pf_dma_facts().total == facts.total);
        pf_dma_pages_text(text, sizeof text, &facts);
        CHECK(!strcmp(text, "pages 2m=0 64k=0 4k=51204096 last_2m=0 last_64k=0 last_4k=24989696 searches=0 misses=0 paused=0 "
                            "none=1 search_ms=0 last_search_ms=0\n"));
        a->retain();                                         // a CPU mapping outlives the handle
        a->release();
        CHECK(dma_reads_whole(a));
        const uint64_t run = a->iova;
        a->release();
        CHECK_EQ(m.access(PF_STREAM_PRIMARY, pf_dsp_addr(PF_BANK, run)), 0);   // the TLB entry is gone too
        a = PfBufferMemory::make(24989696);
        CHECK(a && a->iova == run && dma_reads_whole(a));    // the same addresses, other pages
        a->release();
        arena->release();
        CHECK(DmaState{} == idle);
        facts = pf_dma_facts();
        CHECK(facts.maps == 3 && facts.unmaps == 3 && facts.failed == 0 && facts.high == 51511296);
    }
    for (const bool hupcf : {true, false}) {   // a write-back after the unmap: the bank goes on, the fault is told once
        dma_start();
        m.sctlrBits &= hupcf ? ~0u : ~kSctlrHupcf;
        CHECK_EQ(pf_dma_start(), 0);
        PfBufferMemory *keep = PfBufferMemory::make(1 << 20), *gone = PfBufferMemory::make(4096);
        const uint64_t late = pf_dsp_addr(PF_BANK, gone->iova);
        gone->release();
        CHECK_EQ(m.access(PF_STREAM_ALT1, late), 0);
        CHECK_EQ(dma_reads_whole(keep), hupcf);
        for (int invoke = 0; invoke < 3; ++invoke) pf_dma_check_fault();
        CHECK(dma_reads_whole(keep));
        CHECK_EQ(said("SMMU fault: fsr 0x2 fsynr0 0x11"), 1);
        facts = pf_dma_facts();
        pf_dma_state_text(text, sizeof text, &facts);
        CHECK(strstr(text, "smmu bank=81 banks=10 faults=1 fsr=0x2 fsynr0=0x11 fault_address=0x1ffc00000\n"));   // still readable
        CHECK_EQ(m.access(PF_STREAM_ALT1, late), 0);         // the next one is a new fault: an unmap finds it
        keep->release();
        CHECK_EQ(said("SMMU fault:"), 2);
        CHECK_EQ(pf_dma_facts().faults, 2);
        m.access(PF_STREAM_ALT1, late);
        CHECK_EQ(pf_dma_facts().faults, 3);                  // ... and so does the state text
        CHECK_EQ(m.reg[SmmuModel::cb(81) + kFsr], 0);
    }
    {   // the SMMU does not confirm an unmap: the pages, the charge and the addresses stay, whatever comes after
        dma_start();
        CHECK_EQ(pf_dma_start(), 0);
        PfBufferMemory *a = PfBufferMemory::make(5 << 20);
        CHECK(dma_reads_whole(a));                           // the TLB holds every page
        const uint64_t run = a->iova, pa = a->getPhysicalSegment(0, nullptr, 0);
        const DmaState held;
        m.syncs = false;
        a->release();
        CHECK_EQ(dmashim::unconfirmed, 1);
        CHECK(DmaState{} == held);
        CHECK_EQ(m.access(PF_STREAM_PRIMARY, pf_dsp_addr(PF_BANK, run)), pa);   // reachable, so still ours
        CHECK(dmashim::wired.count(pa));
        m.syncs = true;
        for (int i = 0; i < 3; ++i) {
            PfBufferMemory *b = PfBufferMemory::make(5 << 20);
            CHECK(b && (b->iova >= run + (8 << 20) || b->iova + (6 << 20) <= run));
            CHECK(dma_reads_whole(b));
            b->release();
        }
        CHECK(DmaState{} == held);
        CHECK_EQ(dmashim::unconfirmed, 1);
        facts = pf_dma_facts();
        CHECK(facts.maps == 4 && facts.unmaps == 3);
    }
    {   // every step of make() fails once: nothing stays mapped, wired, charged or allocated
        dma_start();
        CHECK_EQ(pf_dma_start(), 0);
        PfBufferMemory *live = PfBufferMemory::make(3 << 20);
        const DmaState before;
        unsigned failed = 0;
        {   // no work space to ask for contiguous memory: today's pages
            dmashim::now += 5000000;
            const PfDmaFacts was = pf_dma_facts();
            dmashim::failIn = 2;
            PfBufferMemory *b = PfBufferMemory::make((2 << 20) + 4096);
            CHECK(b && !dmashim::failIn && dma_reads_whole(b) && pf_dma_facts().searches == was.searches);
            b->release();
            b = PfBufferMemory::make((2 << 20) + 4096);      // ... and none there: no search
            CHECK(b && pf_dma_facts().searches == was.searches && pf_dma_facts().none == was.none + 1);
            b->release();
        }
        for (int step = 1;; ++step) {
            if (step == 2) continue;                         // the work space, above
            dmashim::failIn = step;
            PfBufferMemory *b = PfBufferMemory::make((2 << 20) + 4096);
            const bool ran = dmashim::failIn == 0;           // the step exists
            dmashim::failIn = 0;
            if (!ran) {CHECK(b && dma_reads_whole(b)); if (b) b->release(); break;}
            ++failed;
            CHECK(!b);
            if (b) b->release();
            CHECK(DmaState{} == before);
            CHECK_EQ(pf_dma_facts().failed, failed);
            CHECK(dma_reads_whole(live));
        }
        CHECK(failed > 100);                                 // object, pages, tables and one look-up per run of pages
        CHECK(DmaState{} == before);
        CHECK_EQ(pf_dma_facts().no_address, 0);
        CHECK(!PfBufferMemory::make(0));
        CHECK_EQ(pf_dma_facts().no_address, 0);
        // A request that no address range can hold is refused before a page is wired: its first step does not run.
        dmashim::failIn = 1;
        CHECK(!PfBufferMemory::make(PF_IOVA_BYTES + 1) && !PfBufferMemory::make(4ull << 30));
        CHECK_EQ(dmashim::failIn, 1);
        dmashim::failIn = 0;
        CHECK_EQ(pf_dma_facts().failed, failed + 3);
        CHECK_EQ(pf_dma_facts().no_address, 2);
        CHECK(DmaState{} == before);
        live->release();
    }
    {   // the addresses run out before the budget: the client is refused, nothing of the try is left, and it is counted
        dma_start();
        CHECK_EQ(pf_dma_start(), 0);
        PfBufferMemory *arena = PfBufferMemory::make(PF_POOL_BYTES, true);
        std::vector<PfBufferMemory *> all;
        while (PfBufferMemory *b = all.size() < 64 ? PfBufferMemory::make(64 << 20) : nullptr) all.push_back(b);
        CHECK_EQ(all.size(), 55);
        const DmaState full;
        facts = pf_dma_facts();
        CHECK(facts.failed == 1 && facts.no_address == 1 && facts.maps == 56 && facts.unmaps == 0);
        CHECK(facts.bytes + (64 << 20) <= facts.limit);      // the budget would have allowed it
        CHECK(!PfBufferMemory::make(64 << 20));
        CHECK(DmaState{} == full);                           // no object, page, table, address or charge is left behind
        facts = pf_dma_facts();
        CHECK(facts.failed == 2 && facts.no_address == 2 && facts.maps == 56 && facts.unmaps == 0);
        pf_dma_state_text(text, sizeof text, &facts);
        CHECK(!strncmp(text, "dma bytes=3724668928 high=3791908864 limit=18537897984 failed=2 no_address=2 maps=56 unmaps=0 blocks=1773 read_only=0 ", 118));
        for (PfBufferMemory *b : all) CHECK(b->iova >= PF_IOVA_BASE && b->iova + b->bytes() <= PF_IOVA_END);
        CHECK(dma_reads_whole(arena) && dma_reads_whole(all.front()) && dma_reads_whole(all.back()));
        const uint64_t run = all[3]->iova;
        all[3]->release();
        all[3] = PfBufferMemory::make(64 << 20);
        CHECK(all[3] && all[3]->iova == run && dma_reads_whole(all[3]));
        CHECK(DmaState{} == full);
        for (PfBufferMemory *b : all) b->release();
        arena->release();
        CHECK_EQ(pf_dma_facts().blocks, 0);
        CHECK_EQ(pf_dma_facts().bytes, PF_CLIENTS * kRootPages * kPage);
        // One-page buffers: one block each.
        all.clear();
        while (PfBufferMemory *b = all.size() < 4096 ? PfBufferMemory::make(1) : nullptr) all.push_back(b);
        CHECK_EQ(all.size(), 1792);
        CHECK(dma_reads_whole(all.front()) && dma_reads_whole(all.back()));
        for (PfBufferMemory *b : all) b->release();
        CHECK_EQ(pf_dma_facts().bytes, PF_CLIENTS * kRootPages * kPage);
    }
    {   // another driver takes bank 81 while ours is between plan and install: it keeps it, and we run on the next
        dma_start();
        const std::map<uint32_t, uint32_t> theirs = {
            {cba2rOffset(81), 1}, {cbarOffset(81), kCbarStage1}, {SmmuModel::cb(81) + kTtbr0Lo, 0x12345000},
            {SmmuModel::cb(81) + kTtbr0Hi, 81u << 16}, {SmmuModel::cb(81) + kSctlr, 0x27},
            {smrOffset(9), kValid | 0x800}, {s2crOffset(9), 81}};
        bool taken = false;
        unsigned looks = 0;
        m.before = [&](uint32_t off) {                       // plan() reads the bank's SCTLR twice, install() is the third
            if (off != SmmuModel::cb(81) + kSctlr || taken || ++looks < 3) return;
            for (const auto &w : theirs) m.reg[w.first] = w.second;
            taken = true;
        };
        CHECK_EQ(pf_dma_start(), 0);
        m.before = nullptr;
        CHECK(taken);
        for (const auto &w : theirs) {
            CHECK_EQ(m.reg[w.first], w.second);
            CHECK(std::none_of(m.writes.begin(), m.writes.end(), [&](const auto &x) {return x.off == w.first;}));
        }
        CHECK_EQ(said("bank 81: another"), 1);
        CHECK_EQ(said("translate through bank 80"), 1);
        PfBufferMemory *b = PfBufferMemory::make(1 << 20);
        CHECK(b && dma_reads_whole(b));
        b->release();
    }
    {   // the SMMU never answers: five tries, no stream routed, the bank off, and the state says so
        dma_start();
        m.syncs = false;
        CHECK_EQ(pf_dma_start(), -16);
        CHECK_EQ(said("the bank's TLB sync did not finish"), 5);
        for (unsigned g = 0; g < 127; ++g) CHECK_EQ(m.reg[smrOffset(g)], 0);
        CHECK_EQ(m.reg[SmmuModel::cb(81) + kSctlr], 0);
        CHECK_EQ(pf_dma_facts().translating, 0);
        pf_dma_check_fault();
        const size_t objects = dmashim::objects.size();
        unsigned steps = 0;
        for (int step = 1;; ++step) {                        // root tables' pages and addresses, mapSmmu, ...
            dma_start();
            dmashim::failIn = step;
            const int rc = pf_dma_start();
            const bool failedOnce = dmashim::failIn == 0;    // the step's call failed before finishing
            dmashim::failIn = 0;
            if (!failedOnce) {CHECK_EQ(rc, 0); break;}
            CHECK_EQ(rc, -12);
            CHECK_EQ(pf_dma_facts().bytes, 0);
            CHECK_EQ(dmashim::objects.size(), objects);
            CHECK(m.writes.empty());
            ++steps;
        }
        CHECK(steps > 5);
    }
    CHECK_EQ(dmashim::errors, 0);
}
// ---- the ten disjoint CDSP compute-cb banks and their streams (sm8750.dtsi) ----
static void compute_cbs()
{
    static const uint32_t regs[PF_CLIENTS] = {1, 2, 3, 4, 5, 6, 7, 8, 12, 13};
    for (unsigned i = 0; i < PF_CLIENTS; ++i) {
        const PfComputeCb *cb = pf_compute_cb(i);
        CHECK(cb != nullptr);
        if (!cb) continue;
        CHECK_EQ(cb->reg, regs[i]);
        CHECK(cb->matches >= 3 && cb->matches <= PF_CB_MATCHES);
        uint16_t streams[PF_CB_STREAMS];
        const unsigned n = pf_compute_cb_streams(cb, streams);
        CHECK(n >= 3 && n <= PF_CB_STREAMS);
        for (unsigned k = 0; k < n; ++k) {
            CHECK(streams[k] && streams[k] <= 0x7fff);
            for (unsigned j = 0; j < k; ++j) CHECK(streams[j] != streams[k]);
        }
        CHECK_EQ(pf_compute_cb_streams(cb, streams), n);   // deterministic, no state
    }
    CHECK(pf_compute_cb(PF_CLIENTS) == nullptr);
    uint16_t st[PF_CB_STREAMS];
    CHECK_EQ(pf_compute_cb_streams(pf_compute_cb(0), st), 4);
    for (unsigned k = 0; k < fastrpcsmmu::kStreams; ++k) CHECK_EQ(st[k], fastrpcsmmu::kStream[k]);
    CHECK_EQ(pf_compute_cb_streams(pf_compute_cb(1), st), 5);
    const uint16_t cb2[] = {0x1962, 0x0c02, 0x0c22, 0x0c42, 0x19c2};
    for (unsigned k = 0; k < 5; ++k) CHECK_EQ(st[k], cb2[k]);
    CHECK_EQ(pf_compute_cb_streams(pf_compute_cb(8), st), 5);    // reg 12: 0x0c2c mask 0x20 + 0x0c0c mask 0x40
    const uint16_t cb12[] = {0x196c, 0x0c0c, 0x0c2c, 0x0c4c, 0x19cc};
    for (unsigned k = 0; k < 5; ++k) CHECK_EQ(st[k], cb12[k]);
    CHECK_EQ(pf_compute_cb_streams(pf_compute_cb(9), st), 6);    // reg 13
    const uint16_t cb13[] = {0x196d, 0x0c0d, 0x0c2d, 0x0c2e, 0x0c4d, 0x19cd};
    for (unsigned k = 0; k < 6; ++k) CHECK_EQ(st[k], cb13[k]);
    for (const uint32_t r : regs) CHECK(pf_compute_cb_reg(r));
    for (const uint32_t r : {0u, 9u, 10u, 11u, 14u, 15u, 16u, 0x100u}) CHECK(!pf_compute_cb_reg(r));
    CHECK_EQ(pf_compute_cb_streams(nullptr, st), 0);
}

// ---- one stage-1 context bank per compute-cb, distinct banks and ASIDs, shared-stream and exhaustion rules ----
static void dma_banks()
{
    using namespace fastrpcsmmu;
    {
        SmmuModel m;
        Bank installed[PF_CLIENTS];
        unsigned banks[PF_CLIENTS] = {};
        for (unsigned b = 0; b < PF_CLIENTS; ++b) {
            uint16_t st[PF_CB_STREAMS];
            const unsigned n = pf_compute_cb_streams(pf_compute_cb(b), st);
            Bank p = plan(m, 0x100000, SmmuModel::kTop, st, n, installed, b);
            CHECK(!p.error && p.nstreams == n);
            CHECK(!install(p, SmmuModel::kRoot, m));
            installed[b] = p;
            banks[b] = p.bank;
            CHECK(p.bank < 83);
            CHECK_EQ((m.rd(p.cb() + kTtbr0Hi) >> 16) & 0xffu, p.bank);   // ASID is the bank's number
            for (unsigned i = 0; i < b; ++i) CHECK(banks[i] != p.bank);
            for (unsigned k = 0; k < n; ++k) {                           // every CB stream is routed to this bank
                unsigned matches = 0;
                for (unsigned g = 0; g < 127; ++g) {
                    if (!covers(m.reg[smrOffset(g)], st[k])) continue;
                    ++matches;
                    CHECK_EQ(m.reg[s2crOffset(g)] & kS2crRoute, p.bank);
                }
                CHECK_EQ(matches, 1);
            }
        }
        CHECK_EQ(banks[0], 81);                                          // top free bank down: 81..72
        CHECK_EQ(banks[PF_CLIENTS - 1], 72);
    }
    {   // Reintroducing cb14 must fail before it can steal cb13's exact match or install a second one.
        SmmuModel m;
        uint16_t st13[PF_CB_STREAMS];
        const unsigned n13 = pf_compute_cb_streams(pf_compute_cb(9), st13);
        const Bank p13 = plan(m, 0x100000, SmmuModel::kTop, st13, n13);
        CHECK(!p13.error && !install(p13, SmmuModel::kRoot, m));
        const size_t writes = m.writes.size();
        const uint16_t st14[] = {0x196e, 0x0c0e, 0x0c2e, 0x19ce};
        const Bank p14 = plan(m, 0x100000, SmmuModel::kTop, st14, 4, &p13, 1);
        CHECK(p14.error && install(p14, SmmuModel::kRoot, m));
        CHECK_EQ(m.writes.size(), writes);
        CHECK(!owned(p13, SmmuModel::kRoot, m));
        m.reg[smrOffset(100)] = kValid | 0x0c2e;
        CHECK(owned(p13, SmmuModel::kRoot, m));
    }
    {   // Just enough context banks for the disjoint set.
        SmmuModel m;
        for (unsigned b = 0; b < 82 - PF_CLIENTS; ++b) {
            m.reg[SmmuModel::cb(b) + kSctlr] = kSctlrM;
            m.reg[cbarOffset(b)] = kCbarStage1;
            m.reg[SmmuModel::cb(b) + kTtbr0Hi] = b << 16;
        }
        Bank installed[PF_CLIENTS];
        for (unsigned b = 0; b < PF_CLIENTS; ++b) {
            uint16_t st[PF_CB_STREAMS];
            const unsigned n = pf_compute_cb_streams(pf_compute_cb(b), st);
            Bank p = plan(m, 0x100000, SmmuModel::kTop, st, n, installed, b);
            CHECK(!p.error && !install(p, SmmuModel::kRoot, m));
            installed[b] = p;
        }
        uint16_t st[PF_CB_STREAMS];
        st[0] = 0x196e;
        const Bank p = plan(m, 0x100000, SmmuModel::kTop, st, 1, installed, PF_CLIENTS);
        CHECK(p.error && !strcmp(p.error, "no free context bank"));
    }
}

// ---- the banks in the real DMA driver: isolation, 3.5 GiB per bank, a buffer past the old 1 GiB ----
static void dma_banks_run()
{
    using namespace fastrpcsmmu;
    SmmuModel &m = dmashim::smmu;
    for (const bool groups : {true, false}) for (unsigned available : {0u, 1u, 2u}) {
        dma_start();
        const size_t objects = dmashim::objects.size();
        if (groups) {
            // One group short of installing the next bank.
            const unsigned free = available ? 4 + available * 5 - 1 : 3;
            for (unsigned g = free; g < 127; ++g) {
                m.reg[smrOffset(g)] = kValid | (0x500 + g);
                m.reg[s2crOffset(g)] = 1u << 16;
            }
        } else {
            for (unsigned b = 0; b < 82 - available; ++b) m.reg[SmmuModel::cb(b) + kSctlr] = kSctlrM;
        }
        CHECK_S(pf_dma_start(), available ? 0 : -16);
        CHECK_EQ(pf_dma_bank_count(), available);
        CHECK_EQ(pf_dma_facts().banks, available);
        CHECK_EQ(pf_dma_facts().bytes, available * kRootPages * kPage);
        CHECK_EQ(pf_dma_facts().translating, available != 0);
        CHECK_EQ(dmashim::objects.size(), objects + available);
        const DmaState idle;
        CHECK(!PfBufferMemory::make(4096, false, available));
        CHECK(!PfBufferMemory::import(dmashim::task, 0x12345000, 4096, available));
        for (unsigned b = 0; b < available; ++b) {
            PfBufferMemory *buffer = PfBufferMemory::make(4096, false, b);
            CHECK(buffer && dma_reads_whole(buffer, pf_compute_cb(b)->match[0].id));
            if (buffer) buffer->release();
        }
        CHECK(DmaState{} == idle);
    }
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    const DmaState base;
    PfBufferMemory *mem[PF_CLIENTS] = {};
    uint64_t pas[PF_CLIENTS] = {};
    for (unsigned b = 0; b < PF_CLIENTS; ++b) {
        mem[b] = PfBufferMemory::make(4096, false, b);
        CHECK(mem[b] != nullptr);
        if (!mem[b]) continue;
        CHECK_EQ(mem[b]->bank, b);
        CHECK_EQ(mem[b]->dsp() >> 32, pf_compute_cb(b)->reg);
        uint16_t st[PF_CB_STREAMS];
        const unsigned n = pf_compute_cb_streams(pf_compute_cb(b), st);
        CHECK(n >= 3);
        const uint64_t pa = mem[b]->getPhysicalSegment(0, nullptr, 0);
        pas[b] = pa;
        for (unsigned k = 0; k < n; ++k) {
            CHECK_EQ(m.access(st[k], mem[b]->dsp()), pa);
        }
        for (unsigned i = 0; i < b; ++i) CHECK(pas[i] != pa);
    }
    for (unsigned b = 0; b < PF_CLIENTS; ++b) {         // each bank has its own 3.5 GiB 32-bit space
        PfIova space;
        pf_iova_init(&space);
        CHECK_EQ(pf_iova_alloc(&space, PF_IOVA_BYTES), PF_IOVA_BASE);
        CHECK_EQ(space.used, PF_IOVA_BLOCKS);
        CHECK_EQ(pf_iova_alloc(&space, PF_POOL_ALIGN), 0);
    }
    for (unsigned b = 0; b < PF_CLIENTS; ++b) if (mem[b]) mem[b]->release();
    CHECK(DmaState{} == base);
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    const DmaState fresh;
    const uint64_t big = (1ull << 30) + (2ull << 20);     // 1 GiB + 2 MiB: past the old one-GiB bank
    PfBufferMemory *large = PfBufferMemory::make(big, false, 5);
    CHECK(large != nullptr);
    if (large) {
        uint16_t st[PF_CB_STREAMS];
        pf_compute_cb_streams(pf_compute_cb(5), st);
        for (const uint64_t o : {uint64_t(0), uint64_t((big / 2) & ~0xfffull), uint64_t(big - 4096)})
            CHECK_EQ(m.access(st[0], large->dsp() + o), large->getPhysicalSegment(o, nullptr, 0));
        CHECK_EQ(pf_dma_facts().bytes, fresh.bytes + big + 513 * kPage);
        large->release();
    }
    CHECK(DmaState{} == fresh);
}

// ---- zero-copy import of a caller's wired pages: charge, refcount, fence before unwiring, error unwind ----
static void dma_import()
{
    using namespace fastrpcsmmu;
    SmmuModel &m = dmashim::smmu;
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    const DmaState base;
    uint16_t st[PF_CB_STREAMS];
    const unsigned nst = pf_compute_cb_streams(pf_compute_cb(2), st);
    CHECK(nst >= 3);
    constexpr uint64_t kAddress = 0x12345000, kBytes = 1 << 20;
    unsigned fence = 0;
    uint64_t dsp = 0;
    std::vector<uintptr_t> lines;
    PfCacheOp expected = PfCacheOp::Clean;
    unsigned barriers = dmashim::barriers;
    dmashim::atCacheLine = [&](PfCacheOp op, uintptr_t at) {
        CHECK(op == expected);
        lines.push_back(at);
    };
    std::vector<uintptr_t> aliases;
    const auto checkPass = [&] {
        CHECK(lines == aliases);
        CHECK_EQ(dmashim::barriers - barriers, 2 * (kBytes / (64 * kPage)));
        CHECK(!dmashim::pinned);
        barriers = dmashim::barriers;
        lines.clear();
    };
    dmashim::atComplete = [&] {
        ++fence;
        checkPass();                                   // final clean + invalidate before unwiring
        CHECK_EQ(m.access(st[0], dsp), 0);              // the SMMU unmap + sync ran before complete()
        CHECK_EQ(m.access(st[0], dsp + kBytes - 4096), 0);
    };
    PfBufferMemory *memory = PfBufferMemory::import(dmashim::task, kAddress, kBytes, 2);
    CHECK(memory != nullptr);
    if (memory) {
        dsp = memory->dsp();
        CHECK_EQ(memory->bank, 2);
        for (uint64_t offset = 0; offset < kBytes; offset += kPage) {
            const uintptr_t alias = phystokv(memory->getPhysicalSegment(offset, nullptr, 0));
            for (uintptr_t off = 0; off < kPage; off += cacheLineBytes()) aliases.push_back(alias + off);
        }
        checkPass();                                   // import cleaned every line of the scattered pages
        memory->cleanForDsp();
        checkPass();
        expected = PfCacheOp::Invalidate;
        memory->invalidateForCpu();
        checkPass();
        expected = PfCacheOp::CleanInvalidate;
        CHECK_EQ(dsp >> 32, pf_compute_cb(2)->reg);
        CHECK_EQ(memory->bytes(), kBytes);
        CHECK_EQ(memory->getLength(), kBytes);
        CHECK_EQ(memory->getCapacity(), kBytes);
        CHECK(memory->getBytesNoCopy() == nullptr);     // no kernel view of the caller's pages
        const uint64_t pa0 = memory->getPhysicalSegment(0, nullptr, 0);
        CHECK(pa0 && dmashim::wired.count(pa0));
        for (unsigned k = 0; k < nst; ++k) CHECK_EQ(m.access(st[k], dsp), pa0);
        CHECK(dma_reads_whole(memory, st[0]));
        CHECK_EQ(dmashim::sources, 1);
        CHECK_EQ(dmashim::prepares, 1);
        CHECK_EQ(dmashim::completes, 0);
        const PfDmaFacts during = pf_dma_facts();
        CHECK_EQ(during.bytes, base.bytes + kBytes + 2 * kPage);  // leaf and descriptor stub
        memory->retain();                               // an invoke pin: the pages stay wired
        memory->release();
        CHECK_EQ(dmashim::completes, 0);
        CHECK(dma_reads_whole(memory, st[0]));
        memory->release();
        CHECK_EQ(fence, 1);
        CHECK_EQ(dmashim::completes, 1);
        CHECK_EQ(dmashim::sources, 0);
        CHECK_EQ(dmashim::releases, 1);
        CHECK(DmaState{} == base);
        CHECK_EQ(pf_dma_facts().bytes, base.bytes);
    }
    dmashim::atComplete = nullptr;
    dmashim::atCacheLine = nullptr;
    dmashim::noAlias = true;
    CHECK(!PfBufferMemory::import(dmashim::task, kAddress, kBytes, 2));
    dmashim::noAlias = false;
    CHECK(DmaState{} == base);
    // Arguments checked before anything is pinned or charged.
    const PfDmaFacts clean = pf_dma_facts();
    CHECK(!PfBufferMemory::import(dmashim::task, kAddress + 1, kBytes, 2));
    CHECK(!PfBufferMemory::import(dmashim::task, kAddress, kBytes + 1, 2));
    CHECK(!PfBufferMemory::import(dmashim::task, 0, kBytes, 2));
    CHECK(!PfBufferMemory::import(nullptr, kAddress, kBytes, 2));
    CHECK(!PfBufferMemory::import(dmashim::task, kAddress, kBytes, PF_CLIENTS));
    CHECK(!PfBufferMemory::import(dmashim::task, kAddress, PF_IOVA_BYTES + 4096, 2));
    CHECK(DmaState{} == base);
    CHECK_EQ(dmashim::sources, 0);
    CHECK_EQ(pf_dma_facts().bytes, clean.bytes);
    // Every step fails once: the source is unwired and released, the charge returned, nothing left.
    const unsigned prepares0 = dmashim::prepares, completes0 = dmashim::completes;
    const PfDmaFacts beforeFail = pf_dma_facts();
    unsigned steps = 0;
    for (int step = 1;; ++step) {
        dmashim::failIn = step;
        PfBufferMemory *b = PfBufferMemory::import(dmashim::task, kAddress, 1 << 22, 2);
        const bool failedOnce = dmashim::failIn == 0;
        dmashim::failIn = 0;
        if (!failedOnce) {
            CHECK(b && dma_reads_whole(b, st[0]));
            if (b) b->release();
            break;
        }
        ++steps;
        CHECK(!b);
        CHECK(DmaState{} == base);
        CHECK_EQ(dmashim::sources, 0);
        CHECK_EQ(dmashim::prepares - dmashim::completes, 0);
        CHECK_EQ(pf_dma_facts().bytes, beforeFail.bytes);
    }
    CHECK(steps >= 4);
    CHECK_EQ(dmashim::prepares - dmashim::completes, prepares0 - completes0);
    CHECK(DmaState{} == base);
    // Unconfirmed unmap: the caller's pages stay wired and retained, the charge stays, the descriptor is not completed.
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    PfBufferMemory *im = PfBufferMemory::import(dmashim::task, 0x30000000, 1 << 20, 4);
    CHECK(im != nullptr);
    if (im) {
        const uint64_t addr = im->dsp(), pa = im->getPhysicalSegment(0, nullptr, 0);
        uint16_t st4[PF_CB_STREAMS];
        pf_compute_cb_streams(pf_compute_cb(4), st4);
        CHECK_EQ(m.access(st4[0], addr), pa);           // a warm TLB entry: the failed sync leaves it
        const DmaState held;
        const unsigned completes = dmashim::completes;
        m.syncs = false;
        const unsigned unc = dmashim::unconfirmed;
        const unsigned before = dmashim::barriers;
        im->release();
        CHECK_EQ(dmashim::barriers, before);             // no transfer of ownership before the unmap fence
        CHECK_EQ(dmashim::unconfirmed, unc + 1);
        CHECK(DmaState{} == held);
        CHECK_EQ(dmashim::sources, 1);
        CHECK_EQ(dmashim::completes, completes);
        CHECK_EQ(m.access(st4[0], addr), pa);
        m.syncs = true;
    }
    CHECK_EQ(dmashim::errors, 0);
}

// ---- contiguous memory for the driver's own buffers ----
// Every entry the SMMU would read for the buffer, against the pages as the shim gave them: what maps each, and that the CPU's
// view shows the same pages.
struct Made {uint64_t m2 = 0, k64 = 0, k4 = 0; bool right = true;};
static Made dma_made(PfBufferMemory *b)
{
    using namespace fastrpcsmmu;
    SmmuModel &m = dmashim::smmu;
    Made made;
    if (!b) return {0, 0, 0, false};
    const uint32_t cb = SmmuModel::cb(81 - b->bank);
    const uint64_t root = m.reg[cb + kTtbr0Lo] | uint64_t(m.reg[cb + kTtbr0Hi] & 0xffff) << 32;
    IOMemoryDescriptor *const view = b->cpuView();
    made.right = view && view->getLength() == b->bytes() && b->getLength() == b->bytes() && b->getCapacity() == b->bytes();
    for (uint64_t o = 0; made.right && o < b->bytes(); o += kPage) {
        const uint64_t iova = b->iova + o, level2 = m.dram[m.dram[root][iova >> 30] & kOutMask][iova >> 21 & 511];
        uint64_t *const kind = (level2 & 3) == 1 ? &made.m2 :
            m.dram[level2 & kOutMask][iova >> 12 & 511] & kContiguous ? &made.k64 : &made.k4;
        *kind += kPage;
        IOByteCount run = 0, own = 0;
        bool writable = false;
        const uint64_t pa = walk(root, iova, [&](uint64_t page) {return m.dram.count(page) ? m.dram[page].data() : nullptr;}, &writable);
        made.right = pa && writable && dmashim::isWired(pa) && view->getPhysicalSegment(o, &run) == pa && run >= kPage &&
                     b->getPhysicalSegment(o, &own, 0) == pa && own == run;
    }
    if (view) view->release();
    return made;
}
static void dma_large_pages()
{
    using namespace fastrpcsmmu;
    constexpr uint64_t M2 = PF_IOVA_BLOCK, K64 = kContiguousBytes, K4 = kPage;
    SmmuModel &m = dmashim::smmu;
    const auto fresh = [](uint64_t m2, uint64_t gap = 2) {
        dmashim::setAvailable(m2, gap);
        dmashim::searched = dmashim::missed = 0;
        dmashim::now += 5000000;
    };
    const auto is = [](const Made &made, uint64_t m2, uint64_t k64, uint64_t k4) {
        const PfDmaFacts f = pf_dma_facts();
        CHECK(made.right);
        CHECK(made.m2 == m2 && made.k64 == k64 && made.k4 == k4);
        if (m2 + k64 + k4 >= M2) CHECK(f.last.m2 == m2 && f.last.k64 == k64 && f.last.k4 == k4);
        CHECK(dmashim::dirty.empty());                       // no line of the zeroing is left to fall on the data
        CHECK_EQ(dmashim::pieceBytes, 0);                    // no kernel address is kept
    };
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    const DmaState base;
    CHECK(!strcmp("", dmashim::errors ? "earlier errors" : ""));
    // The sizes: 2 MiB pieces that the system has; a length; how much of the buffer they make; the searches.
    constexpr uint64_t many = 680;
    const struct {uint64_t has, bytes, m2; unsigned asks;} rows[] = {
        {many, 455 * M2, 455 * M2, 455},                     // whole blocks: no table at all
        {many, M2, M2, 1},
        {many, M2 - K4, 0, 0},                               // below 2 MiB: as before
        {many, 3 * M2 + 5 * K64 + 3 * K4, 3 * M2, 3},
        {many, M2 + K4, M2, 1},
        {70, 100 * M2 + K4, 70 * M2, 70},                    // fragmented: no search for what is not there
        {64, 65 * M2, 64 * M2, 64},
        {0, 64 * M2, 0, 0},
    };
    for (const auto &row : rows) {
        fresh(row.has);
        dmashim::pieceBytesHigh = 0;
        PfBufferMemory *b = PfBufferMemory::make(row.bytes);
        is(dma_made(b), row.m2, 0, row.bytes - row.m2);
        CHECK_EQ(dmashim::searched, row.asks);
        CHECK(!dmashim::missed);
        CHECK(dmashim::pieceBytesHigh <= 64 * M2);
        const PfDmaFacts f = pf_dma_facts();
        CHECK(f.now.m2 == row.m2 && !f.now.k64 && f.now.k4 == row.bytes - row.m2);
        CHECK_EQ(f.bytes, base.bytes + row.bytes + (pf_iova_blocks(row.bytes) - row.m2 / M2) * K4);   // no charge for no table
        CHECK(!b->getBytesNoCopy());
        b->release();
        CHECK(DmaState{} == base);
        const PfDmaFacts g = pf_dma_facts();
        CHECK(!g.now.m2 && !g.now.k64 && !g.now.k4);
    }
    {   // the arena asks for nothing, and its pages count
        fresh(many);
        PfBufferMemory *arena = PfBufferMemory::make(PF_POOL_BYTES, true);
        CHECK(arena->getBytesNoCopy() && !dmashim::searched);
        CHECK_EQ(pf_dma_facts().now.k4, PF_POOL_BYTES);
        arena->release();
    }
    {   // a piece can go between the look and the search: after such a miss nobody searches for 5 s
        fresh(many);
        const PfDmaFacts was = pf_dma_facts();
        dmashim::vanishes = true;
        PfBufferMemory *a = PfBufferMemory::make(2 * M2);
        dmashim::vanishes = false;
        is(dma_made(a), 0, 0, 2 * M2);
        CHECK_EQ(pf_dma_facts().misses, was.misses + 1);
        dmashim::now += 4999999;
        PfBufferMemory *b = PfBufferMemory::make(2 * M2);
        is(dma_made(b), 0, 0, 2 * M2);
        CHECK(dmashim::searched == 1 && pf_dma_facts().paused == was.paused + 1);
        dmashim::now += 1;
        PfBufferMemory *c = PfBufferMemory::make(2 * M2);
        is(dma_made(c), 2 * M2, 0, 0);
        for (PfBufferMemory *each : {a, b, c}) each->release();
        CHECK(DmaState{} == base);
    }
    {   // what an ask takes beside the walk: one that takes longer than its piece is worth can happen, the second ends the asking
        const struct {uint64_t takes, blocks, m2; unsigned times;} slow[] = {
            {1000, 32, 32, ~0u}, {2200, 176, 176, ~0u}, {2201, 176, 2, ~0u}, {2201, 176, 176, 1}, {2201, 176, 2, 2}, {2201, 1, 1, ~0u},
            {2201, 2, 2, ~0u}, {240000, 70, 2, ~0u}, {240000, 70, 70, 1}};
        for (const auto &row : slow) {
            fresh(many, 0);
            dmashim::searchTakes = row.takes;
            const PfDmaFacts was = pf_dma_facts();
            PfBufferMemory *each[2];
            for (PfBufferMemory *&b : each) {
                dmashim::slowSearches = row.times;
                b = PfBufferMemory::make(row.blocks * M2);
                is(dma_made(b), row.m2 * M2, 0, (row.blocks - row.m2) * M2);
                CHECK_EQ(pf_dma_facts().last_search_us, std::min<uint64_t>(row.m2, row.times) * row.takes);
            }
            dmashim::searchTakes = 0;
            dmashim::slowSearches = ~0u;
            const PfDmaFacts f = pf_dma_facts();
            CHECK(f.misses == was.misses && f.paused == was.paused && f.none == was.none && f.searches == was.searches + 2 * row.m2);
            CHECK_EQ(f.search_us, was.search_us + 2 * f.last_search_us);
            for (PfBufferMemory *b : each) b->release();
        }
        // The time of a failed search counts too, and a buffer that does not search took none.
        fresh(many);
        dmashim::searchTakes = 240000;
        dmashim::vanishes = true;
        const uint64_t was = pf_dma_facts().search_us;
        PfBufferMemory *a = PfBufferMemory::make(2 * M2);
        CHECK_EQ(pf_dma_facts().last_search_us, 240000);
        PfBufferMemory *b = PfBufferMemory::make(2 * M2);
        dmashim::searchTakes = 0;
        dmashim::vanishes = false;
        CHECK(!pf_dma_facts().last_search_us && pf_dma_facts().search_us == was + 240000);
        a->release();
        b->release();
        CHECK(DmaState{} == base);
    }
    {   // the way to a piece costs 12 us for each 2 MiB, and a piece is worth 2,200 us. Groups of pieces: how many, and how many
        // blocks that are in use lie before each group. What a buffer of `blocks` gets, and what it walks for that
        const struct {uint64_t away, size, groups, blocks, m2, walked;} ways[] = {
            {0, 1, 1, 1, 1, 0}, {183, 1, 1, 1, 1, 183}, {184, 1, 1, 1, 0, 0},                  // one piece
            {184, 1, 1, 176, 0, 0}, {1900, 1, 1, 176, 0, 0},                                  // ... whatever the buffer's size
            {183, 1, 5, 5, 5, 5 * 183}, {184, 1, 5, 5, 0, 0},                                 // each pays for its own way
            {365, 2, 1, 2, 2, 365}, {366, 2, 1, 2, 0, 0}, {548, 3, 1, 4, 0, 0}, {547, 3, 1, 3, 3, 547}, {365, 2, 1, 1, 0, 0},               // two share theirs, if both are wanted
            {1800, 10, 1, 10, 10, 1800}, {1800, 10, 1, 9, 0, 0}, {1800, 9, 1, 176, 0, 0},
            {900, 40, 2, 80, 80, 1800}, {900, 40, 2, 43, 40, 900},                           // the second group only for enough of it
            {100, 5, 3, 12, 12, 300}, {500, 3, 2, 6, 6, 1000}, {600, 3, 2, 6, 0, 0}};
        for (const auto &row : ways) {
            fresh(0);
            for (uint64_t g = 0, at = dmashim::searchAt; g < row.groups; ++g, at += row.size)
                for (uint64_t i = (at += row.away, 0); i < row.size; ++i) dmashim::setBlock((at + i) % 2048, 3);
            const PfDmaFacts was = pf_dma_facts();
            dmashim::passTakes = 12;
            PfBufferMemory *b = PfBufferMemory::make(row.blocks * M2);
            dmashim::passTakes = 0;
            is(dma_made(b), row.m2 * M2, 0, (row.blocks - row.m2) * M2);
            const PfDmaFacts f = pf_dma_facts();
            CHECK(f.last_search_us == row.walked * 12 && f.last_search_us <= row.m2 * 2200);
            CHECK(f.none == was.none + (row.blocks > row.m2) && f.searches == was.searches + row.m2 && !dmashim::missed);
            b->release();
        }
        // Pieces that came cheaply do not pay for one that is far away.
        fresh(5, 0);
        dmashim::setBlock((dmashim::searchAt + 5 + 184) % 2048, 3);
        dmashim::passTakes = 12;
        PfBufferMemory *b = PfBufferMemory::make(6 * M2);
        is(dma_made(b), 5 * M2, 0, M2);
        CHECK(!pf_dma_facts().last_search_us);
        b->release();

        // Tablet 1, 2027-01-02: one piece in all of memory, and 352 MiB made and freed 14 times. After the free it lies right
        // before XNU's place, a whole lap away. It took 64 ms each time; now only the first one, which is near, is asked for.
        fresh(1, 0);
        for (int round = 0; round < 14; ++round) {
            b = PfBufferMemory::make(176 * M2);
            is(dma_made(b), !round * M2, 0, (176 - !round) * M2);
            CHECK(!pf_dma_facts().last_search_us);
            const uint64_t place = dmashim::searchAt;
            b->release();
            dmashim::setBlock((place + 2047) % 2048, 3);
        }
        CHECK(dmashim::searched == 1 && !dmashim::missed);
        // The same with room for the whole buffer: the lap leads to all of it.
        fresh(176, 0);
        for (int round = 0; round < 3; ++round) {
            const uint64_t place = dmashim::searchAt;
            b = PfBufferMemory::make(176 * M2);
            is(dma_made(b), 176 * M2, 0, 0);
            CHECK_EQ(pf_dma_facts().last_search_us, !!round * (2048 - 176) * 12);
            b->release();
            for (unsigned i = 0; i < 176; ++i) dmashim::setBlock((place + 2048 - !!round * 176 + i) % 2048, 3);
        }
        dmashim::passTakes = 0;
        // Nothing anywhere, and a large buffer: no search, and no pause for the next one.
        fresh(0);
        b = PfBufferMemory::make(1000 * M2);
        CHECK(b && !dmashim::searched);
        if (b) b->release();
        const uint64_t paused = pf_dma_facts().paused;
        dmashim::setAvailable(many);
        b = PfBufferMemory::make(2 * M2);
        is(dma_made(b), 2 * M2, 0, 0);
        CHECK_EQ(pf_dma_facts().paused, paused);
        b->release();
        CHECK(DmaState{} == base);
    }
    {   // the look and XNU's own test agree on every kind of page, wherever it lies in the piece
        for (unsigned kind = 0; kind < 16 * 11; ++kind) for (const unsigned at : {0u, 255u, 511u}) {
            fresh(0);
            const uint64_t block = dmashim::searchAt;
            dmashim::setBlock(block, 3);
            vm_page &page = dmashim::pagesOf(block)[at];
            page.q_state = kind % 16 & 15;
            page.tabled = 1;
            page.busy = 0;
            switch (kind / 16) {
            case 1: page.busy = 1; break;
            case 2: page.tabled = 0; break;
            case 3: page.gobbled = 1; break;
            case 4: page.laundry = 1; break;
            case 5: page.wanted = 1; break;
            case 6: page.cleaning = 1; break;
            case 7: page.overwriting = 1; break;
            case 8: page.free_when_done = 1; break;
            case 9: page.dirty = page.precious = page.pmapped = page.xpmapped = page.wpmapped = page.clustered = page.hashed = 1; break;
            case 10: page.absent = page.error = page.unused = page.canonical = page.lopage = 1; page.others = 63; page.on_specialq = 3; break;
            }
            if (page.q_state == 15) continue;                // there is no such queue
            const bool can = dmashim::relocatable(page);
            PfBufferMemory *b = PfBufferMemory::make(M2);
            CHECK(dmashim::searched == can && !dmashim::missed && pf_dma_facts().last.m2 == can * M2);
            b->release();
        }
    }
    {   // too few free pages for XNU to put its own pages elsewhere: no search
        fresh(many);
        const unsigned count = vm_page_free_count;
        vm_page_free_count = vm_page_free_reserved + 511;
        PfBufferMemory *b = PfBufferMemory::make(M2);
        CHECK(!dmashim::searched);
        b->release();
        ++vm_page_free_count;
        b = PfBufferMemory::make(M2);
        CHECK(dmashim::searched == 1);
        b->release();
        // ... nor does a walk count on a second piece that they do not allow.
        fresh(0);
        for (const uint64_t at : {300, 301}) dmashim::setBlock((dmashim::searchAt + at) % 2048, 3);
        vm_page_free_count = vm_page_free_reserved + 1023;
        b = PfBufferMemory::make(2 * M2);
        CHECK(!dmashim::searched);
        b->release();
        ++vm_page_free_count;
        b = PfBufferMemory::make(2 * M2);
        CHECK(dmashim::searched == 2);
        b->release();
        vm_page_free_count = count;
    }
    {   // another driver moved XNU's place, or its memory begins elsewhere: the next piece tells where it goes on
        fresh(many);
        dmashim::searchAt = (dmashim::searchAt + 2047) % 2048;
        for (unsigned i = 0; i < 2000; ++i) dmashim::setBlock((dmashim::searchAt + i) % 2048, 1);
        for (unsigned i = 2000; i < 2048; ++i) dmashim::setBlock((dmashim::searchAt + i) % 2048, 3);
        dmashim::setBlock((dmashim::searchAt + 1) % 2048, 3);
        dmashim::searchAt = (dmashim::searchAt + 2) % 2048;      // the first ask walks far, and then the place is known
        dmashim::passTakes = 12;
        PfBufferMemory *b = PfBufferMemory::make(40 * M2);
        dmashim::passTakes = 0;
        CHECK_EQ(pf_dma_facts().last_search_us, 1998 * 12);
        is(dma_made(b), 40 * M2, 0, 0);
        b->release();
        // A kernel with another struct vm_page: one piece, then the pause.
        fresh(many);
        dmashim::strange = true;
        const PfDmaFacts was = pf_dma_facts();
        b = PfBufferMemory::make(3 * M2);
        dmashim::strange = false;
        is(dma_made(b), M2, 0, 2 * M2);
        CHECK(dmashim::searched == 1 && pf_dma_facts().misses == was.misses + 1);
        b->release();
        CHECK(DmaState{} == base);
    }
    {   // ordinary pages on request: no search, no pause counted
        fresh(many);
        const PfDmaFacts was = pf_dma_facts();
        PfBufferMemory *b = PfBufferMemory::make(3 * M2 + K4, false, 0, true);
        is(dma_made(b), 0, 0, 3 * M2 + K4);
        const PfDmaFacts f = pf_dma_facts();
        CHECK(!dmashim::searched && f.searches == was.searches && f.paused == was.paused && !f.last_search_us);
        b->release();
        CHECK(DmaState{} == base);
    }
    {   // pieces that are not where they were asked for are not used
        fresh(many);
        dmashim::misplaced = true;
        PfBufferMemory *b = PfBufferMemory::make(3 * M2);
        dmashim::misplaced = false;
        is(dma_made(b), 0, 0, 3 * M2);
        b->release();
        fresh(many);
        dmashim::noAlias = true;                             // ... nor memory without a linear mapping
        b = PfBufferMemory::make(3 * M2);
        dmashim::noAlias = false;
        is(dma_made(b), 0, 0, 3 * M2);
        b->release();
        CHECK(DmaState{} == base);
    }
    {   // ordinary pages that happen to be contiguous: the bit only where both addresses are aligned
        fresh(0);
        dmashim::chance = 0;
        PfBufferMemory *b = PfBufferMemory::make(M2 - K4);
        is(dma_made(b), 0, M2 - K64, K64 - K4);
        b->release();
        dmashim::chance = 15 * K4;
        b = PfBufferMemory::make(M2 - K4);
        is(dma_made(b), 0, 0, M2 - K4);
        b->release();
        dmashim::chance = ~0ull;
    }
    {   // stores reach every kind of page; the pages and the addresses go back only after the SMMU's TLB is empty
        fresh(2);
        PfBufferMemory *b = PfBufferMemory::make(3 * M2);
        is(dma_made(b), 2 * M2, 0, M2);
        CHECK(dma_reads_whole(b));
        const uint64_t at = b->dsp();
        for (const uint64_t o : {uint64_t(0), M2 + K4, 2 * M2 + K4, 3 * M2 - K4}) CHECK(m.access(PF_STREAM_PRIMARY, at + o, true));
        unsigned ends = 0;
        dmashim::atComplete = [&] {
            ++ends;
            for (const uint64_t o : {uint64_t(0), M2 + K4, 2 * M2 + K4, 3 * M2 - K4}) CHECK(!m.access(PF_STREAM_PRIMARY, at + o));
        };
        IOMemoryDescriptor *const view = b->cpuView();       // a CPU mapping outlives the handle: everything stays
        const DmaState held;
        b->release();
        CHECK(DmaState{} == held && !ends && dma_reads_whole(b));
        view->release();
        dmashim::atComplete = nullptr;
        CHECK_EQ(ends, 1);                                   // the run
        CHECK(DmaState{} == base);
        // The same addresses with other kinds of entries, over other pages: nothing of the old ones answers.
        fresh(0);
        PfBufferMemory *c = PfBufferMemory::make(3 * M2);
        CHECK(c->dsp() == at && dma_reads_whole(c));
        c->release();
    }
    {   // 352 MiB, 14 times: make, map, fill, unmap, free, through one view as the handle table does it (viewOf). The bytes and
        // the addresses are back each time, the pages only after the SMMU has let go of them
        constexpr uint64_t size = 352ull << 20;
        UserClientMaps<IOMemoryDescriptor> maps;
        fresh(size / M2 - 1);
        uint64_t at = 0;
        for (int round = 0; round < 14; ++round) {
            dmashim::setAvailable(size / M2 - 1);
            dmashim::now += 5000000;
            PfBufferMemory *b = PfBufferMemory::make(size);
            CHECK(b && b->bytes() == size && pf_dma_facts().last.m2 == size - M2);
            if (!b) break;
            CHECK(!round || b->iova == at);
            at = b->iova;
            IOMemoryDescriptor *const view = b->cpuView();
            const auto ask = [view] {view->retain(); return view;};
            const auto last = [](IOMemoryDescriptor &shown) {return shown.getPhysicalSegment(size - K4, nullptr, 0);};
            const addr64_t page = maps.map(ask, last);
            CHECK(page && page == m.access(PF_STREAM_PRIMARY, b->dsp() + size - K4));
            const bool held = round % 3 == 2;                // sometimes the mapping is the last to go
            if (!held) CHECK_EQ(maps.unmap(ask), 0);
            const DmaState whole;
            view->release();
            b->release();
            if (held) {
                CHECK(DmaState{} == whole && dmashim::isWired(page));
                maps.close();
            }
            CHECK(DmaState{} == base && !dmashim::isWired(page) && !maps.count());
        }
    }
    {   // two views, and no memory for one: the buffer is as it was
        fresh(1);
        PfBufferMemory *b = PfBufferMemory::make(M2 + K64 + K4);
        const DmaState made;
        const int references = b->held();
        unsigned failed = 0;
        for (int step = 1;; ++step) {
            dmashim::failIn = step;
            IOMemoryDescriptor *const view = b->cpuView();
            const bool ran = !dmashim::failIn;
            dmashim::failIn = 0;
            if (view) view->release();
            CHECK(DmaState{} == made && b->held() == references);
            if (!ran) {CHECK(view); break;}
            CHECK(!view);
            ++failed;
        }
        CHECK_EQ(failed, 4);                                 // the list, the sub-range, the view and its start
        b->release();
        PfBufferMemory *small = PfBufferMemory::make(K4);
        IOMemoryDescriptor *const view = small->cpuView();
        CHECK(view == small && small->held() == 2);
        view->release();
        small->release();
        CHECK(DmaState{} == base);
    }
    {   // every step fails once. A piece less is a smaller buffer's worth of large pages, never a wrong buffer; else nothing is left
        unsigned refused = 0, fewer = 0;
        for (int step = 1;; ++step) {
            fresh(many);
            const uint64_t failed = pf_dma_facts().failed;
            dmashim::failIn = step;
            PfBufferMemory *b = PfBufferMemory::make(3 * M2 + K4);
            const bool ran = !dmashim::failIn;
            dmashim::failIn = 0;
            CHECK_EQ(dmashim::pieceBytes, 0);
            if (b) {
                const Made made = dma_made(b);
                CHECK(made.right && made.m2 + made.k64 + made.k4 == b->bytes() && dmashim::dirty.empty());
                fewer += made.m2 != 3 * M2;
                b->release();
            } else ++refused;
            CHECK_EQ(pf_dma_facts().failed, failed + !b);
            CHECK(DmaState{} == base);
            if (!ran) {CHECK(b); break;}
        }
        CHECK(refused >= 6);
        CHECK_EQ(fewer, 1 + 3 * 2 + 3);                      // the work space; the 3 pieces' object and memory; the run's object,
                                                             // descriptor and wiring
    }
    {   // the SMMU does not confirm: pieces, pages, views and the charge stay
        fresh(1);
        PfBufferMemory *b = PfBufferMemory::make(M2 + K64 + K4);
        CHECK(dma_reads_whole(b));
        const DmaState held;
        const uint64_t at = b->dsp();
        const unsigned unconfirmed = dmashim::unconfirmed;
        m.syncs = false;
        b->release();
        m.syncs = true;
        CHECK_EQ(dmashim::unconfirmed, unconfirmed + 1);
        CHECK(DmaState{} == held && pf_dma_facts().now.m2 == M2);
        CHECK(dmashim::isWired(m.access(PF_STREAM_PRIMARY, at)) && dmashim::isWired(m.access(PF_STREAM_PRIMARY, at + M2)));
    }
    {   // the walk refuses a contiguous bit that lies, and a block that is not aligned
        std::vector<uint64_t> table(512);
        const auto at = [&](uint64_t level2, unsigned page) {
            std::map<uint64_t, std::vector<uint64_t>> pages = {{0x1000, std::vector<uint64_t>(512, tableEntry(0x2000))},
                                                               {0x2000, std::vector<uint64_t>(512, level2)}, {0x3000, table}};
            return walk(0x1000, page * kPage, [&](uint64_t pa) {return pages.count(pa) ? pages[pa].data() : nullptr;});
        };
        for (unsigned i = 0; i < 512; ++i) table[i] = pageEntry(0x40000000 + i * kPage) | kContiguous;
        CHECK_EQ(at(tableEntry(0x3000), 21), 0x40000000 + 21 * kPage);
        table[19] = pageEntry(0x40000000 + 19 * kPage);      // one of sixteen without the bit
        CHECK(!at(tableEntry(0x3000), 21) && at(tableEntry(0x3000), 32));
        table[19] = pageEntry(0x50000000) | kContiguous;     // ... or elsewhere
        CHECK(!at(tableEntry(0x3000), 21));
        for (unsigned i = 0; i < 512; ++i) table[i] = pageEntry(0x40001000 + i * kPage) | kContiguous;
        CHECK(!at(tableEntry(0x3000), 21));                  // not aligned
        CHECK_EQ(at(blockOf(pageEntry(0x40000000)), 21), 0x40000000 + 21 * kPage);
        CHECK(!at(blockOf(pageEntry(0x40001000)), 21));
    }
    dmashim::setAvailable(0);
    CHECK_EQ(dmashim::errors, 0);
}

// Exercise the driver with just enough RAM above the reserve to reach a leaf boundary.
static void dma_wired_limit()
{
    using namespace fastrpcsmmu;
    constexpr uint64_t reserve = 4ull << 30, roots = PF_CLIENTS * kRootPages * kPage;
    dma_start(reserve + roots - kPage);
    const DmaState empty;
    CHECK_S(pf_dma_start(), -12);
    CHECK(DmaState{} == empty);
    CHECK(dmashim::smmu.writes.empty());

    for (bool imported : {false, true}) {
        const uint64_t limit = roots + PF_IOVA_BLOCK + (imported ? 2 : 1) * kPage;
        dma_start(reserve + limit);
        CHECK_EQ(pf_dma_start(), 0);
        const DmaState idle;
        const auto allocate = [=](uint64_t bytes) {
            return imported ? PfBufferMemory::import(dmashim::task, 0x12345000, bytes, 1)
                            : PfBufferMemory::make(bytes);
        };
        dmashim::failIn = 1;  // an over-budget request never even attempts to allocate
        CHECK(!allocate(PF_IOVA_BLOCK + kPage));
        CHECK_EQ(dmashim::failIn, 1);
        dmashim::failIn = 0;
        CHECK(DmaState{} == idle);
        PfBufferMemory *memory = allocate(PF_IOVA_BLOCK);
        CHECK(memory != nullptr);
        CHECK_EQ(pf_dma_facts().bytes, limit);
        CHECK_EQ(pf_dma_facts().high, limit);
        CHECK_EQ((dmashim::wired.size() - idle.wired) * kPage, limit - roots);
        CHECK(!PfBufferMemory::make(1, false, 2));  // shared across banks
        if (memory) memory->release();
        CHECK(DmaState{} == idle);
    }
}

// ---- read-only imports: many GB wired and tabled once, windows of them as level-2 entries only ----
static void dma_read_import()
{
    using namespace fastrpcsmmu;
    using dmashim::Layout;
    SmmuModel &m = dmashim::smmu;
    constexpr uint64_t kAddress = 0x7000000000, kBlock = PF_IOVA_BLOCK;
    uint16_t st[PF_CB_STREAMS];
    const unsigned nst = pf_compute_cb_streams(pf_compute_cb(2), st);
    const auto import = [](uint64_t bytes, PfReadImport **out, bool (*stop)() = nullptr) {
        *out = nullptr;
        return PfReadImport::make(dmashim::task, kAddress, bytes, stop, out);
    };
    const auto window = [](PfReadImport *from, uint64_t offset, uint64_t bytes, unsigned bank = 2) {
        PfBufferMemory *out = nullptr;
        const int rc = PfBufferMemory::window(from, offset, bytes, bank, &out);
        CHECK_EQ(rc == 0, out != nullptr);
        return out;
    };
    // Every page reads through every stream of the bank, and no store goes through, with a cold TLB and a warm one.
    const auto readsOnly = [&](PfBufferMemory *w) {
        if (!w || !dma_reads_whole(w, st[0])) return false;
        for (unsigned k = 0; k < nst; ++k)
            if (!m.access(st[k], w->dsp()) || m.access(st[k], w->dsp(), true) || m.access(st[k], w->dsp() + w->bytes() - 1, true))
                return false;
        return true;
    };
    dma_start();
    CHECK_EQ(pf_dma_start(), 0);
    const DmaState base;

    // The entries: no stores, no instruction fetch, otherwise the word of every other page.
    CHECK_EQ(readOnlyPage(0x8a0a62000), pageEntry(0x8a0a62000) | 1ull << 7 | 1ull << 53 | 1ull << 54);
    CHECK_EQ(readOnlyBlock(0x8a0a00000) & 3, 1);

    {   // copy-on-write anywhere in the range is refused before anything is charged or wired; so is a hole
        constexpr uint64_t bytes = 300 * kBlock, half = bytes / 2;
        PfReadImport *im = nullptr;
        using Regions = std::vector<dmashim::Region>;
        const auto prepares = dmashim::prepares;
        for (const auto &[regions, rc] : std::initializer_list<std::pair<Regions, int>>{
                 {{{kAddress, bytes, SM_COW}}, ENOTSUP},
                 {{{kAddress - kPage, half + kPage, SM_SHARED}, {kAddress + half, kPage, SM_COW}, {kAddress + half + kPage, bytes, SM_SHARED}}, ENOTSUP},
                 {{{kAddress, bytes - kPage, SM_PRIVATE}, {kAddress + bytes - kPage, kBlock, SM_COW}}, ENOTSUP},
                 {{{kAddress + kPage, bytes, SM_SHARED}}, EFAULT},
                 {{{kAddress, half, SM_SHARED}, {kAddress + half + kPage, bytes, SM_SHARED}}, EFAULT},
                 {{{kAddress, half, SM_SHARED}}, EFAULT}}) {
            dmashim::regions = regions;
            CHECK_EQ(import(bytes, &im), rc);
            CHECK(!im && DmaState{} == base && dmashim::prepares == prepares);
        }
        // What does not matter: a private mapping right before and after, parts of other kinds, memory never touched.
        dmashim::regions = {{kAddress - kBlock, kBlock, SM_COW}, {kAddress, half, SM_SHARED}, {kAddress + half, kPage, SM_EMPTY},
                            {kAddress + half + kPage, half - kPage, SM_PRIVATE}, {kAddress + bytes, kBlock, SM_COW}};
        dmashim::regionCalls = 0;
        CHECK_EQ(import(bytes, &im), 0);
        CHECK_EQ(dmashim::regionCalls, 3);
        dmashim::regions.clear();
        if (im) im->release();
        CHECK(DmaState{} == base);
    }
    {   // a read-only mapping: the old import still refuses it, the new one takes it
        constexpr uint64_t bytes = 2 * kBlock + 3 * kPage;
        dmashim::readOnlyRange = true;
        CHECK(!PfBufferMemory::import(dmashim::task, kAddress, bytes, 2));
        CHECK(DmaState{} == base);
        std::vector<uintptr_t> lines;
        dmashim::atCacheLine = [&](PfCacheOp op, uintptr_t at) {CHECK(op == PfCacheOp::Clean); lines.push_back(at);};
        PfReadImport *im = nullptr;
        CHECK_EQ(import(bytes, &im), 0);
        dmashim::readOnlyRange = false;
        CHECK(im != nullptr);
        if (!im) return;
        std::vector<uintptr_t> aliases;                 // each line of each page, once
        for (uint64_t o = 0; o < bytes; o += 64) aliases.push_back(phystokv(im->physical(o & ~0xfffull, nullptr)) + (o & 0xfff));
        CHECK(lines == aliases);
        CHECK_EQ(im->largeBlocks(), 0);
        CHECK_EQ(im->tablePages(), 3);
        PfDmaFacts facts = pf_dma_facts();
        CHECK_EQ(facts.read_only, bytes + 3 * kPage + kPage);   // the pages, a table per block, the level-2 entries
        CHECK_EQ(facts.bytes, base.bytes + facts.read_only);
        CHECK(facts.blocks == 0 && facts.maps == 0);            // no address is taken
        const DmaState held;
        // Mapping and unmapping it: no cache work, no wiring, one page of budget, and everything back each time.
        lines.clear();
        const unsigned prepares = dmashim::prepares, barriers = dmashim::barriers;
        for (int round = 0; round < 100; ++round) {
            PfBufferMemory *w = window(im, 0, bytes);
            CHECK(w && !w->isImport() && w->shows() == im && !w->getBytesNoCopy());
            if (!w) return;
            CHECK_EQ(w->bytes(), bytes);
            CHECK_EQ(w->getLength(), bytes);
            CHECK_EQ(w->getCapacity(), bytes);
            CHECK_EQ(pf_dma_facts().bytes, held.bytes + kPage);
            CHECK_EQ(pf_dma_facts().blocks, 3);
            if (round % 50 == 0) CHECK(readsOnly(w));
            const uint64_t at = w->dsp();
            CHECK(m.access(st[0], at) != 0);
            w->cleanForDsp();
            w->invalidateForCpu();
            w->release();
            CHECK_EQ(m.access(st[0], at), 0);           // the warm TLB entry is gone too
            CHECK(DmaState{} == held);
        }
        CHECK(lines.empty());
        CHECK(dmashim::prepares == prepares && dmashim::barriers == barriers);
        // A window inside a block: page offsets, and the addresses of whole blocks back at the end.
        PfBufferMemory *w = window(im, kBlock - 2 * kPage, 5 * kPage, 7);
        CHECK(w && w->iova % kBlock == kBlock - 2 * kPage);
        if (w) {
            uint16_t other[PF_CB_STREAMS];
            pf_compute_cb_streams(pf_compute_cb(7), other);
            CHECK(dma_reads_whole(w, other[0]));
            CHECK_EQ(m.access(other[0], w->dsp()), im->physical(kBlock - 2 * kPage, nullptr));
            CHECK_EQ(m.access(st[0], w->dsp()), 0);     // another client's bank has nothing there
            IOByteCount run = 0;
            w->getPhysicalSegment(4 * kPage, &run);
            CHECK(run && run <= kPage);                 // not past the window
            CHECK_EQ(w->getPhysicalSegment(5 * kPage, &run), 0);
            CHECK_EQ(pf_dma_facts().blocks, 2);
            w->release();
        }
        CHECK(DmaState{} == held);
        // The client lets the import go while a call still uses a window: wired until the window's fence, then unwired.
        PfBufferMemory *a = window(im, 0, kBlock), *b = window(im, kBlock, kBlock);
        CHECK(a && b && a->iova != b->iova);
        const unsigned completes = dmashim::completes;
        im->release();
        CHECK_EQ(dmashim::completes, completes);
        CHECK(readsOnly(a) && readsOnly(b));
        a->release();
        CHECK_EQ(dmashim::completes, completes);
        CHECK(readsOnly(b));
        const uint64_t last = b->dsp();
        dmashim::atComplete = [&] {CHECK_EQ(m.access(st[0], last), 0);};
        b->release();
        dmashim::atComplete = nullptr;
        dmashim::atCacheLine = nullptr;
        CHECK_EQ(dmashim::completes, completes + 1);
        CHECK(DmaState{} == base);
    }
    {   // contiguous, aligned memory becomes block entries; the same memory one page off does not
        constexpr uint64_t bytes = 5 * kBlock + kPage;
        for (const Layout layout : {Layout::Mixed, Layout::Misaligned}) {
            dmashim::layout = layout;
            PfReadImport *im = nullptr;
            CHECK_EQ(import(bytes, &im), 0);
            if (!im) return;
            const unsigned large = layout == Layout::Mixed ? 3 : 0;
            CHECK_EQ(im->largeBlocks(), large);
            CHECK_EQ(im->tablePages(), 6 - large);
            CHECK_EQ(pf_dma_facts().read_only, pf_dma_read_import_bytes(bytes, 6 - large));
            for (const uint64_t offset : {uint64_t(0), uint64_t(kPage), kBlock + 5 * kPage}) {
                PfBufferMemory *w = window(im, offset, bytes - offset);
                CHECK(readsOnly(w));
                if (w) w->release();
            }
            im->release();
            CHECK(DmaState{} == base);
        }
    }
    {   // more than the DSP's whole address space and more than 32 bits of bytes, several pieces
        constexpr uint64_t bytes = (4ull << 30) + 3 * kBlock, part = 520ull << 20;
        dmashim::layout = Layout::Contiguous;
        PfReadImport *im = nullptr;
        CHECK_EQ(import(bytes, &im), 0);
        if (!im) return;
        CHECK_EQ(im->bytes(), bytes);
        CHECK_EQ(im->largeBlocks(), 2051);
        CHECK_EQ(im->tablePages(), 0);
        CHECK_EQ(dmashim::sources, base.sources + 17);                 // 256 MiB each, and the rest
        const DmaState held;
        PfBufferMemory *w[3] = {window(im, 0, part), window(im, bytes - part, part), window(im, (1ull << 30) - kPage, part)};
        for (const PfBufferMemory *each : w) if (!each) return;
        const uint64_t offsets[3] = {0, bytes - part, (1ull << 30) - kPage};
        for (unsigned i = 0; i < 3; ++i)
            for (const uint64_t o : std::initializer_list<uint64_t>{0, part / 2, (256ull << 20) - kPage, 256ull << 20, part - kPage}) {
                CHECK_EQ(m.access(st[0], w[i]->dsp() + o), im->physical(offsets[i] + o, nullptr));
                CHECK_EQ(m.access(st[0], w[i]->dsp() + o, true), 0);
            }
        PfBufferMemory *none = nullptr;
        CHECK_S(PfBufferMemory::window(im, 0, 3ull << 30, 2, &none), ENOSPC);   // 3.5 GiB less the three
        CHECK_S(PfBufferMemory::window(im, 0, PF_IOVA_BYTES + kPage, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, kPage, PF_IOVA_BYTES, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, bytes, kPage, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, bytes - kPage, 2 * kPage, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, ~0xfffull, 2 * kPage, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, 1, kPage, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, 0, 0, 2, &none), EINVAL);
        CHECK_S(PfBufferMemory::window(im, 0, kPage, PF_CLIENTS, &none), EINVAL);
        CHECK(!none);
        for (PfBufferMemory *each : w) each->release();
        PfBufferMemory *whole = window(im, 0, PF_IOVA_BYTES);
        CHECK(whole && whole->iova == PF_IOVA_BASE);
        if (whole) whole->release();
        CHECK(DmaState{} == held);
        im->release();
        CHECK(DmaState{} == base);
        // The caller dies while the third piece is next: the first two go back.
        static int asked;
        asked = 0;
        const unsigned completes = dmashim::completes;
        CHECK_S(import(bytes, &im, [] {return ++asked == 3;}), EINTR);
        CHECK_EQ(dmashim::completes, completes + 2);
        CHECK(!im && DmaState{} == base);
    }
    {   // every step fails once, of the import and of the window
        dmashim::layout = Layout::Mixed;
        for (int step = 1, done = 0; !done; ++step) {
            PfReadImport *im = nullptr;
            dmashim::failIn = step;
            const int rc = import((256ull << 20) + 2 * kBlock, &im);
            done = dmashim::failIn != 0;
            dmashim::failIn = 0;
            CHECK_EQ(rc == 0, done);
            CHECK(rc == 0 || rc == ENOMEM || rc == EFAULT);
            if (done) CHECK(step > 6);
            if (im) im->release();
            CHECK(DmaState{} == base);
        }
        PfReadImport *im = nullptr;
        CHECK_EQ(import(kBlock, &im), 0);
        if (!im) return;
        const DmaState held;
        for (int step = 1, done = 0; !done; ++step) {
            dmashim::failIn = step;
            PfBufferMemory *w = nullptr;
            const int rc = PfBufferMemory::window(im, 0, kBlock, 2, &w);
            done = dmashim::failIn != 0;
            dmashim::failIn = 0;
            CHECK_S(rc, done ? 0 : ENOMEM);
            if (w) w->release();
            CHECK(DmaState{} == held);
        }
        im->release();
    }
    dmashim::layout = Layout::Scattered;
    PfReadImport *im = nullptr;
    dmashim::noAlias = true;                            // not RAM: a device's registers in the caller's map
    CHECK_S(import(kBlock, &im), EFAULT);
    dmashim::noAlias = false;
    CHECK_S(PfReadImport::make(dmashim::task, kAddress + 1, kBlock, nullptr, &im), EINVAL);
    CHECK_S(PfReadImport::make(dmashim::task, 0, kBlock, nullptr, &im), EINVAL);
    CHECK_S(PfReadImport::make(nullptr, kAddress, kBlock, nullptr, &im), EINVAL);
    CHECK_S(PfReadImport::make(dmashim::task, ~0xfffull, 2 * kPage, nullptr, &im), EINVAL);
    CHECK_S(import(kBlock + 1, &im), EINVAL);
    CHECK_S(import(0, &im), EINVAL);
    CHECK_S(import(~0xfffull, &im), EINVAL);
    CHECK_S(import(1ull << 40, &im), ENOMEM);           // over the budget: nothing is even tried
    CHECK(!im && DmaState{} == base);

    // The SMMU does not confirm an unmap: the whole import stays wired, for its pages could still be read.
    CHECK_EQ(import(2 * kBlock, &im), 0);
    PfBufferMemory *w = im ? window(im, 0, kBlock) : nullptr;
    if (!w) return;
    const uint64_t at = w->dsp(), pa = m.access(st[0], at);
    const DmaState held;
    const unsigned completes = dmashim::completes, unconfirmed = dmashim::unconfirmed;
    m.syncs = false;
    w->release();
    im->release();
    m.syncs = true;
    CHECK_EQ(dmashim::unconfirmed, unconfirmed + 1);
    CHECK_EQ(dmashim::completes, completes);
    CHECK(DmaState{} == held);
    CHECK(pa && m.access(st[0], at) == pa);
    CHECK_EQ(dmashim::errors, 0);
}

static void dma_budget()
{
    {   // a file of 18.6 GB on the 24 GB tablet: 36 MB of tables, and the rest of the driver keeps its own limit
        PfDmaBudget b{};
        constexpr uint64_t file = 18600001536ull;
        static_assert(file % 4096 == 0);
        pf_dma_budget_init(&b, 24717201408ull);
        CHECK_EQ(pf_import_blocks(file), 8870);
        const uint64_t cost = pf_dma_read_import_bytes(file, 8870);
        CHECK_EQ(cost, file + 8870 * 4096 + 18 * 4096);
        CHECK_EQ(pf_dma_read_import_bytes(file, 0), file + 18 * 4096);
        CHECK(!pf_dma_budget_charge(&b, cost));         // as an ordinary buffer it is over the limit, as before
        CHECK(pf_dma_budget_charge_import(&b, cost));
        CHECK_EQ(b.used, cost);
        CHECK_EQ(b.total, (24717201408ull - (4ull << 30)) & ~0xfffull);
        CHECK(!pf_dma_budget_charge_import(&b, b.total - b.used + 4096));
        const uint64_t left = b.total - b.used;
        CHECK(left > 1700ull << 20);                    // the arenas, windows and buffers beside it
        CHECK(pf_dma_budget_charge(&b, left));
        CHECK(!pf_dma_budget_charge(&b, 4096));
        CHECK_EQ(b.high_water, b.total);
        pf_dma_budget_return_import(&b, cost);
        CHECK(b.used == left && b.imported == 0);
        CHECK(pf_dma_budget_charge(&b, b.limit - left));
        CHECK(!pf_dma_budget_charge(&b, 4096));         // no import: the old limit, to the page
        CHECK(pf_dma_budget_charge_import(&b, b.total - b.limit));
        CHECK(!pf_dma_budget_charge_import(&b, 4096));
        // The reserve set by root: total follows, limit and what is charged stay. Raised over what is in use it leaves nothing, and
        // no difference wraps; what is given back counts again.
        constexpr uint64_t ram24 = 24717201408ull;
        pf_dma_budget_init(&b, ram24);
        const uint64_t limit = b.limit, total = b.total;
        CHECK(pf_dma_budget_charge_import(&b, cost) && pf_dma_budget_charge(&b, total - cost));
        CHECK(!pf_dma_budget_charge(&b, 4096) && !pf_dma_budget_charge_import(&b, 4096));
        pf_dma_budget_reserve(&b, ram24, 2560);
        CHECK(b.limit == limit && b.total == total + (1536ull << 20) && b.used == total);
        CHECK(pf_dma_budget_charge(&b, 1536ull << 20) && !pf_dma_budget_charge(&b, 4096));
        pf_dma_budget_reserve(&b, ram24, 8192);
        CHECK(b.total < b.used && !pf_dma_budget_charge(&b, 4096) && !pf_dma_budget_charge_import(&b, 4096));
        pf_dma_budget_return_import(&b, cost);
        CHECK(pf_dma_budget_charge(&b, 4096) && b.limit == limit);
        pf_dma_budget_reserve(&b, 1ull << 30, 2560);
        CHECK_EQ(b.total, 0);
        for (const uint64_t ram : {0ull, 4ull << 30, 8ull << 30, 16ull << 30}) {
            pf_dma_budget_init(&b, ram);
            CHECK_EQ(b.total, ram > 4ull << 30 ? ram - (4ull << 30) : 0);
            CHECK(b.total >= b.limit);
        }
        CHECK_EQ(pf_dma_read_import_bytes(0, 0), 0);
        CHECK_EQ(pf_dma_read_import_bytes(4097, 0), 0);
        CHECK_EQ(pf_dma_read_import_bytes(4096, 2), 0);
        CHECK_EQ(pf_dma_read_import_bytes(~0xfffull, 0), 0);
    }
    PfDmaBudget budget{};
    pf_dma_budget_init(&budget, 24717201408ull);        // pad2's hw.memsize
    CHECK_EQ(budget.limit, (24717201408ull * 3 / 4) & ~(uint64_t)(PF_POOL_ALIGN - 1));
    CHECK(budget.limit > 24717201408ull / 8);
    uint64_t charged = 0;
    for (const uint64_t request : {uint64_t(PF_POOL_BYTES), uint64_t(69521408), uint64_t(380) << 20,
                                   uint64_t(3) << 30, uint64_t(2) << 30}) {   // over the old 1/8 cap: still accepted
        const uint64_t bytes = pf_dma_allocation_bytes(request);
        CHECK(bytes >= request && bytes - request < PF_POOL_ALIGN);
        CHECK(pf_dma_budget_charge(&budget, bytes));
        charged += bytes;
    }
    CHECK_EQ(budget.used, charged);
    CHECK(pf_dma_budget_charge(&budget, budget.limit - charged));
    CHECK(!pf_dma_budget_charge(&budget, PF_POOL_ALIGN));
    pf_dma_budget_return(&budget, budget.limit - charged);
    CHECK_EQ(budget.used, charged);
    CHECK_EQ(budget.high_water, budget.limit);

    constexpr uint64_t gib = 1ull << 30;
    for (uint64_t ram : {0ull, 4ull << 30, (4ull << 30) + 4095, 8ull << 30, 16ull << 30, 24ull << 30, ~0ull}) {
        pf_dma_budget_init(&budget, ram);
        CHECK_EQ(budget.limit % PF_POOL_ALIGN, 0);
        CHECK(budget.limit <= ram - ram / 4);
        CHECK(budget.limit <= (ram > 4 * gib ? ram - 4 * gib : 0));
        if (ram == 8 * gib) CHECK_EQ(budget.limit, 4 * gib);
        if (ram == 16 * gib || ram == 24 * gib) {
            CHECK_EQ(budget.limit, ram / 4 * 3);
            // Ten five-page roots, then full 3.5 GiB banks and one partial bank.
            // Each full 2 MiB block consumes 513 pages including its leaf.
            const unsigned full = ram == 16 * gib ? 3 : 5;
            const uint64_t roots = PF_CLIENTS * fastrpcsmmu::kRootPages * fastrpcsmmu::kPage;
            CHECK_EQ(roots, 50 * 4096);
            CHECK(pf_dma_budget_charge(&budget, roots));
            const uint64_t driver = pf_dma_buffer_bytes(PF_DRIVER_POOL_BYTES, false);
            CHECK(pf_dma_budget_charge(&budget, driver));
            for (unsigned bank = 0; bank < full; ++bank)
                CHECK(pf_dma_budget_charge(&budget, pf_dma_buffer_bytes(PF_IOVA_BYTES, false)));
            pf_dma_budget_return(&budget, driver);
            const uint64_t oldTail = budget.limit - full * PF_IOVA_BYTES;
            const uint64_t leaves = (ram == 16 * gib ? 24ull : 36ull) << 20;
            CHECK_EQ(budget.used + pf_dma_buffer_bytes(oldTail, false), budget.limit + roots + leaves);
            CHECK(!pf_dma_budget_charge(&budget, pf_dma_buffer_bytes(oldTail, false)));
            const uint64_t tail = ram == 16 * gib ? 755 * PF_IOVA_BLOCK + 474 * 4096 : 237 * PF_IOVA_BLOCK + 480 * 4096;
            CHECK(!pf_dma_budget_charge(&budget, pf_dma_buffer_bytes(tail + 4096, false)));
            CHECK(pf_dma_budget_charge(&budget, pf_dma_buffer_bytes(tail, false)));
            CHECK_EQ(budget.used, budget.limit);
            CHECK_EQ(ram - budget.used, ram == 16 * gib ? 4 * gib : 6 * gib);
        }
        CHECK(!pf_dma_budget_charge(&budget, budget.limit - budget.used + PF_POOL_ALIGN));
    }
    CHECK_EQ(pf_dma_allocation_bytes(0), 0);
    CHECK_EQ(pf_dma_allocation_bytes(1), 4096);
    CHECK_EQ(pf_dma_allocation_bytes(PF_IOVA_BYTES + 1), PF_IOVA_BYTES + 4096);   // PfBufferMemory::make() refuses it and counts it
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
    uint64_t nextIova = 0x9d230000;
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
static PfHeapMap *memHeapAlloc(void *ctx, uint64_t bytes) {
    auto &s = *static_cast<MemState *>(ctx);
    ++s.wiredAttempts;
    if (s.noWired) return nullptr;
    const uint64_t iova = s.nextIova;
    s.nextIova += bytes;
    s.wiredBytes += bytes;
    return new PfHeapMap{nullptr, &s, iova, bytes, 0, 0};
}
static PfHeapMapResult memHeapMap(void *ctx, PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    s.reads += 1000;
    span->dsp_vaddr = (1ull << 32) | span->iova;
    return s.mapResult;
}
static int memHeapUnmap(void *ctx, const PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    ++s.heapUnmaps;
    s.lastHeapVaddr = span->dsp_vaddr;
    s.lastHeapOff = span->iova - 0x9d230000;
    s.lastHeapBytes = span->bytes;
    return s.keepHeapUnmaps ? PF_UNMAP_KEPT : PF_UNMAP_RELEASED;
}
static void memHeapFree(void *ctx, PfHeapMap *span) {
    auto &s = *static_cast<MemState *>(ctx);
    ++s.heapFrees;
    s.wiredBytes -= span->bytes;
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
    pf_serve_close(&c);
    CHECK_EQ(mem.closes, closes + 1);
    pf_serve_close(&c);
    CHECK_EQ(mem.closes, closes + 1);
}

// The PD's heap: every request is a buffer of its own. Refused, rejected, unproven and kept spans each go the right way.
static void heap_growth()
{
    constexpr uint64_t large = 10ull * 1024 * 1024;
    MemState mem{};
    const PfFs fs = {&mem, memOpen, memRead, memClose, memGetenv, memPrint, &memHeapOps, nullptr, nullptr};
    PfServe c;
    pf_serve_init(&c, &fs, "/npu");
    const uint64_t earlier = heapMap64(&c, PF_MMAP_ADD_PAGES, 3ull * 1024 * 1024, PF_OK);
    CHECK_EQ(c.heap_used, 3ull * 1024 * 1024);
    mem.noWired = true;
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredAttempts, 2);                     // one path: a refusal is not tried elsewhere
    mem.noWired = false;
    const uint64_t grown = heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_OK);
    CHECK(grown != 0);
    CHECK_EQ(mem.wiredBytes, large + 3ull * 1024 * 1024);
    heapUnmap64(&c, grown, large, 16, PF_OK);
    CHECK_EQ(mem.wiredBytes, 3ull * 1024 * 1024);
    CHECK_EQ(mem.heapFrees, 1);

    mem.mapResult = PF_HEAP_REJECTED;
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredBytes, 3ull * 1024 * 1024);
    CHECK_EQ(mem.heapFrees, 2);
    mem.mapResult = PF_HEAP_UNCERTAIN;
    heapMap64(&c, PF_MMAP_ADD_PAGES, large, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredBytes, large + 3ull * 1024 * 1024);
    CHECK_EQ(mem.heapFrees, 2);
    mem.mapResult = PF_HEAP_MAPPED;
    mem.keepHeapUnmaps = 1;
    heapUnmap64(&c, earlier, 3ull * 1024 * 1024, 16, PF_OK);
    CHECK_EQ(c.heap_unmaps_kept, 1);
    for (unsigned i = 0; i < 40; ++i) heapMap64(&c, PF_MMAP_ADD_PAGES, 16, PF_OK);
    const int attempts = mem.wiredAttempts;
    heapMap64(&c, PF_MMAP_ADD_PAGES, 0, PF_ENOMEMORY);
    heapMap64(&c, PF_MMAP_ADD_PAGES, UINT64_MAX, PF_ENOMEMORY);
    CHECK_EQ(mem.wiredAttempts, attempts);
    CHECK_EQ(mem.heapFrees, 2);
    CHECK_EQ(mem.wiredBytes, large + 3ull * 1024 * 1024 + 40 * PF_POOL_ALIGN);
    CHECK(c.heap != nullptr);
    pf_serve_close(&c);                                 // the end of the process: kept or not, everything goes back
    CHECK_EQ(mem.wiredBytes, 0);
    CHECK_EQ(c.heap_used, 0);
    CHECK_EQ(mem.heapFrees, 44);
    CHECK(c.heap == nullptr);
    pf_serve_close(&c);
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
    PfArena zones{};
    std::vector<uint8_t> dma;
    uint8_t scratch[4096];
    const char *pathList = "/npu";
    unsigned files = 0, mapAttempts = 0, mapCalls = 0, unmapCalls = 0;
    bool failMap = false, zeroMap = false, failUnmap = false, quarantined = false;
    uint64_t used() const {return pf_arena_used(&zones);}
    uint32_t live() const {return zones.payloads.allocs + zones.files.allocs - zones.payloads.frees - zones.files.frees;}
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
    const int64_t offset = pf_pool_alloc(&state.zones.files, size, bytes);
    if (offset < 0) return PF_EUNSUPPORTED;
    *off = (uint64_t)offset;
    pf_dma_zero(state.dma.data() + *off, *bytes);
    if (pf_filemap_copy(&state.fs, fh, size, state.dma.data() + *off, state.scratch, sizeof state.scratch)) {
        CHECK_S(pf_pool_free(&state.zones.files, *off, *bytes), 0);
        return PF_EFAILED;
    }
    uint8_t req[32], pages[16], rsp[8]{};
    PfWireArg args[4];
    const uint64_t page = pf_dsp_addr(PF_BANK, state.zones.files.base + *off);
    const uint32_t sc = pf_memmap_build(req, pages, rsp, args, 1, fd, 0, PF_MAP_FD, 0, page, *bytes);
    // The inline invoke payload also needs a DMA page before a request can reach the DSP.
    uint64_t payloadBytes = 0;
    const int64_t payloadOff = pf_pool_alloc(&state.zones.payloads, PF_POOL_ALIGN, &payloadBytes);
    if (payloadOff < 0) {
        CHECK_EQ(pf_pool_free(&state.zones.files, *off, *bytes), 0);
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
    CHECK_EQ(pf_pool_free(&state.zones.payloads, (uint64_t)payloadOff, payloadBytes), 0);
    if (state.failMap) {
        CHECK_S(pf_pool_free(&state.zones.files, *off, *bytes), 0);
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
    CHECK(pf_pool_holds(&state.zones.files, off, bytes));
    uint8_t req[24];
    PfWireArg args[1];
    const uint64_t page = pf_dsp_addr(PF_BANK, state.zones.files.base + off);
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
    CHECK_S(pf_pool_free(&state.zones.files, off, bytes), 0);
    return PF_UNMAP_RELEASED;
}

// fclose_fd's unmap decision (pad1 m187, PROTO-ccai-fastrpc-040d): the span goes back to the zone only on a completed
// INIT_MEM_UNMAP the DSP answered 0; a timeout, a channel error or an ending process's 0x8000040d keeps it.
static void unmap_outcome()
{
    CHECK_EQ(pf_unmap_outcome(0, 0), PF_UNMAP_RELEASED);
    CHECK_EQ(pf_unmap_outcome(ETIMEDOUT, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(EPIPE, 0), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(0, (int32_t)PF_DSP_EXITING), PF_UNMAP_KEPT);
    CHECK_EQ(pf_unmap_outcome(0, PF_EBADPARM), PF_UNMAP_KEPT);
}

// The invoke tid: the DSP shell spawns one user thread per tidA it has not seen and keeps it for the process's life, and the
// unsigned shell stopped after eleven (pad1 m180: three missing-module opens, then NEXT2 d0101 -- the twelfth tid -- never
// delivered reverse call 4's reply). The lowest free slot of the process gives a 100-loop hello (open, add and close, with
// reverse calls pulled by NEXT2 between) a handful of tids, and no two processes share one.
static void wire_tids()
{
    CHECK_EQ(pf_wire_tid(1, 2), 2003u);
    std::set<uint32_t> every;
    for (uint32_t client = 0; client <= PF_CLIENTS; ++client)
        for (uint32_t slot = 0; slot < PF_TID_SLOTS; ++slot) {
            const uint32_t tid = pf_wire_tid(client, slot);
            CHECK(tid != 0);
            every.insert(tid);
        }
    CHECK_EQ(every.size(), (PF_CLIENTS + 1) * PF_TID_SLOTS);
    uint64_t slots = 0;
    const auto take = [&] {
        const auto slot = (uint32_t)__builtin_ctzll(~slots);
        slots |= 1ull << slot;
        return slot;
    };
    std::set<uint32_t> tids;
    uint32_t next2 = take();                             // the listener parks first
    for (unsigned loop = 0; loop < 100; ++loop) {
        for (unsigned call = 0; call < 3; ++call) {      // open, add, close
            const uint32_t slot = take();
            tids.insert(pf_wire_tid(1, slot));
            for (unsigned reverse = 0; reverse < 3; ++reverse) {   // each reverse call: NEXT2 answers, pulls again
                slots &= ~(1ull << next2);
                next2 = take();
                tids.insert(pf_wire_tid(1, next2));
            }
            slots &= ~(1ull << slot);
        }
    }
    CHECK_EQ(tids.size(), 2u);
}

static void reply_wakes()
{
    constexpr uint64_t ctx = 0x10201;
    PfReply reply{ctx, 0, false};
    auto waiting = [] {return 0;};
    auto unexpected = [] {CHECK(false); return true;};
    CHECK(!reply.complete(ctx + 0x10000, 46));  // reused ID, wrong sequence
    CHECK(reply.complete(ctx, -5));             // response raced the send completion
    CHECK(!reply.complete(ctx, 0));
    CHECK_EQ(reply.wait(waiting, unexpected), 0);
    CHECK_S(reply.value, -5);
    reply = {ctx, 0, false};
    CHECK_EQ(reply.wait(waiting, [&] {return reply.complete(ctx, 7);}), 0); // timeout race
    CHECK_EQ(reply.value, 7);
    reply = {ctx, 0, false};
    CHECK_EQ(reply.wait(waiting, [] {return true;}), ETIMEDOUT);
    CHECK_EQ(reply.wait([] {return ECONNRESET;}, unexpected), ECONNRESET);   // the process ended
    int ended = 0;
    CHECK_EQ(reply.wait([&] {return ended;}, [&] {ended = EPIPE; return true;}), EPIPE);   // and not a timeout
    CHECK(reply.complete(ctx, 5));
    CHECK_EQ(reply.wait([] {return ECONNRESET;}, unexpected), 0);            // an answer that is there wins
    reply = {0, 0, false};
    CHECK(!reply.complete(0, 5));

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
    CHECK_EQ(reply.wait(waiting, [&] {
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

// The payload of a call whose caller has left stays taken until the answer with its whole context.
struct LatePayload {uint64_t context, offset, bytes;};
static bool retire(PfPool *pool, LatePayload *late, uint64_t context)
{
    if (!late->context || late->context != context) return false;
    CHECK_EQ(pf_pool_free(pool, late->offset, late->bytes), 0);
    *late = {};
    return true;
}

// A scripted DSP works on production wire buffers while a forward request is outstanding.
template <typename Dsp>
static int calculator_invoke(FileMapState &state, LatePayload &late, uint64_t context, uint32_t handle,
                             uint32_t sc, std::initializer_list<PfWireArg> args, bool timeout, Dsp dsp)
{
    if (state.quarantined) return EPIPE;
    uint64_t bytes = 0;
    const int64_t off = pf_pool_alloc(&state.zones.payloads, PF_POOL_ALIGN, &bytes);
    CHECK(off >= 0);
    if (off < 0) return ENOMEM;
    const uint64_t address = pf_dsp_addr(PF_BANK, state.zones.payloads.base + (uint64_t)off);
    uint8_t *payload = state.dma.data() + off;
    const uint32_t n = (uint32_t)args.size();
    const int64_t used = pf_wire_build(payload, bytes, address, args.begin(), n, sc);
    CHECK(used > 0);
    if (used <= 0) {
        CHECK_EQ(pf_pool_free(&state.zones.payloads, (uint64_t)off, bytes), 0);
        return EINVAL;
    }
    uint8_t msg[PF_MSG_BYTES];
    pf_msg_pack(msg, 1, 1001, context, handle, sc, address, pf_page_span(address, (uint64_t)used));
    CHECK_EQ(pf_get32(msg + 16), handle);
    CHECK_EQ(pf_get32(msg + 20), sc);
    CHECK_EQ(pf_get64(msg + 24), address);
    dsp([&](unsigned i) {return payload + (pf_get64(payload + i * 16) - address);});

    PfReply reply{context, 0, false};
    const int err = reply.wait([] {return 0;}, [&] {
        return timeout || !reply.complete(pf_get64(msg + 8), 0);
    });
    CHECK_EQ(err, timeout ? ETIMEDOUT : 0);
    if (timeout) {
        late = {context, (uint64_t)off, bytes};
        return ETIMEDOUT;                  // a late reply can no longer update the caller's outputs
    }
    CHECK_EQ(pf_wire_read_outputs(payload, args.begin(), n), 0);
    CHECK_EQ(pf_pool_free(&state.zones.payloads, (uint64_t)off, bytes), 0);
    return 0;
}

static void loader_fd_map(const uint8_t (&elf)[kCalculatorSize], const std::vector<uint8_t> &libcxx)
{
    gVnode = {elf, sizeof elf, 2048, 0, 0, 0, false, false, false};
    gLargeVnode = {libcxx.data(), libcxx.size(), 0, 0, 0, 0, false, false, false};
    FileMapState state;
    state.dma.assign(PF_POOL_BYTES, 0xa5);
    constexpr uint64_t residentBytes = 0x760000; // the serve buffers, the shell and its init memory
    constexpr uint64_t firstFile = PF_PAYLOAD_ZONE_BYTES;
    const auto initPool = [&] {
        pf_arena_init(&state.zones, 0x9d200000, state.dma.size(), PF_FILE_ZONE_BYTES);
        uint64_t bytes = 0;
        CHECK_EQ(pf_pool_alloc(&state.zones.payloads, residentBytes, &bytes), 0);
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
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.zones.payloads.base), 0x385, c.result,
                         view.shadow + PF_SERVE_IN_CAPACITY, c.out_length, args);
        CHECK_EQ(args[1].length, 16);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB), 8);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB + 8), fd);
        CHECK_EQ(pf_get32(arena + PF_SERVE_OUT_BLOB + 12), node.size);
    };
    const auto expectFallback = [&](PfBuf path, const TestVnode &node, bool withEnv = false) {
        const unsigned fallbacks = c.file_map_fallbacks, maps = state.mapCalls, unmaps = state.unmapCalls;
        const uint64_t used = state.used();
        const unsigned opens = node.opens, closes = node.closes;
        if (withEnv) openEnv(path, string(";"), read, PF_EUNSUPPORTED);
        else open(path, read, PF_EUNSUPPORTED);
        CHECK(node.opens > opens);
        CHECK_EQ(node.opens - opens, node.closes - closes);
        CHECK_EQ(c.file_map_fallbacks, fallbacks + 1);
        PfWireArg args[4];
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.zones.payloads.base), 0x385, c.result,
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
        CHECK_EQ(state.used(), used);
    };

    openEnv(name, string(";"), read);
    checkReply(0, firstFile, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.used(), residentBytes);
    state.pathList = "/missing:/also-missing;/absent/";
    gVnode.transferLimit = 0;
    openEnv(name, string(":;"), read, PF_EFAILED);
    state.pathList = "/missing:/also-missing;/npu/";
    openEnv(name, string(":;"), read);
    checkReply(0, firstFile, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.used(), residentBytes);
    open(string(kStreamPath), read);
    checkReply(0, firstFile, gVnode);
    close(PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(state.used(), residentBytes);
    CHECK_EQ(c.opens, 3);
    CHECK_EQ(c.file_maps, 3);
    CHECK_EQ(c.reads, 3);
    CHECK_EQ(c.bytes, 3 * sizeof elf);
    CHECK_EQ(state.live(), 1);
    CHECK_EQ(state.zones.payloads.high_water, residentBytes + PF_POOL_ALIGN);
    CHECK_EQ(state.zones.files.high_water, 0x2000);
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
        const uint64_t used = state.used();
        for (unsigned loop = 0; loop < 100; ++loop)
            openEnv(string("./liblibcalculator.so_skel.so"), string(";"), read, PF_EFAILED);
        CHECK_EQ(state.mapCalls, maps);
        CHECK_EQ(state.unmapCalls, unmaps);
        CHECK_EQ(c.opens, opens);
        CHECK_EQ(state.used(), used);
        CHECK_EQ(c.missing - missed, 100u);
        for (const auto &map : c.map) CHECK(!map.used);
        openEnv(name, string(";"), read);
        checkReply(0, firstFile, gVnode);
        close(PF_SERVE_MAP_FD_BASE);
        CHECK_EQ(state.used(), used);
    }

    // Keep both dependency maps live, close independently, then reuse the slots and DMA space.
    const auto largeName = string("libc++.so.1");
    const uint64_t largeBytes = (libcxx.size() + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1ull);
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        openEnv(largeName, string(";"), read);
        checkReply(0, firstFile, gLargeVnode);
        openEnv(name, string(";"), read);
        checkReply(1, firstFile + largeBytes, gVnode);
        checkMapped(0, firstFile, gLargeVnode);
        CHECK_EQ(state.used(), residentBytes + largeBytes + 0x2000);
        close(PF_SERVE_MAP_FD_BASE);
        CHECK_EQ(state.used(), residentBytes + 0x2000);
        checkMapped(1, firstFile + largeBytes, gVnode);
        close(PF_SERVE_MAP_FD_BASE + 1);
        CHECK_EQ(state.used(), residentBytes);
    }

    CHECK_EQ(PF_SERVE_MAPS, 16);
    pf_put32(in, 34);
    reverse(pf_sc(31, 4, 2), {{in, 24}, string(kStreamPath), read, string("extra")}, {16, 0}, PF_OK);
    CHECK_EQ(pf_get32(call.out[0].p), PF_SERVE_MAP_FD_BASE);
    CHECK_EQ(pf_get32(call.out[0].p + 4), sizeof elf);
    for (unsigned slot = 1; slot < PF_SERVE_MAPS; ++slot) {
        open(string(kStreamPath), read);
        checkReply(slot, firstFile + slot * 0x2000, gVnode);
    }
    const unsigned attemptsBeforeFull = state.mapAttempts;
    expectFallback(string(kStreamPath), gVnode);
    CHECK_EQ(state.mapAttempts, attemptsBeforeFull);
    CHECK_EQ(state.used(), residentBytes + PF_SERVE_MAPS * 0x2000);
    for (unsigned slot = PF_SERVE_MAPS; slot-- > 0;) close(PF_SERVE_MAP_FD_BASE + slot);
    CHECK_EQ(state.used(), residentBytes);
    CHECK_EQ(state.live(), 1);

    // Leave too little of the file zone for the file, then room for the file but no page for its RPC payload.
    const struct {PfPool *zone; uint64_t bytes;} pressure[] = {
        {&state.zones.files, PF_FILE_ZONE_BYTES - (1u << 20)}, {&state.zones.payloads, PF_PAYLOAD_ZONE_BYTES - residentBytes}};
    for (const auto &full : pressure) {
        uint64_t pressureBytes = 0;
        const int64_t pressureOff = pf_pool_alloc(full.zone, full.bytes, &pressureBytes);
        CHECK(pressureOff > 0);
        const unsigned poolFailures = full.zone->failed;
        expectFallback(string(kLargePath), gLargeVnode, true);
        CHECK_EQ(full.zone->failed, poolFailures + 1);
        CHECK_EQ(pf_pool_free(full.zone, (uint64_t)pressureOff, pressureBytes), 0);
    }
    CHECK_EQ(state.mapAttempts, attemptsBeforeFull + 2);
    CHECK_EQ(c.file_map_fallbacks, 7);

    const unsigned mapsBeforeErrors = state.mapCalls;
    gVnode.failRead = true;
    open(string(kStreamPath), read, PF_EFAILED);
    gVnode.failRead = false;
    CHECK_EQ(state.mapCalls, mapsBeforeErrors);
    CHECK_EQ(state.used(), residentBytes);
    state.failMap = true;
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 1);
    CHECK(!c.map[0].used);
    CHECK_EQ(state.used(), residentBytes);
    CHECK_EQ(state.live(), 1);
    state.failMap = false;

    state.zeroMap = true;
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 2);
    CHECK(!c.map[0].used);
    CHECK(state.quarantined);
    CHECK_EQ(state.used(), residentBytes + 0x2000);
    CHECK(pf_pool_holds(&state.zones.files, firstFile, 0x2000));
    open(string(kStreamPath), read, PF_EFAILED);
    CHECK_EQ(state.mapCalls, mapsBeforeErrors + 2);
    CHECK_EQ(state.used(), residentBytes + 0x2000);
    CHECK_EQ(c.file_map_fallbacks, 7);

    initPool();
    state.zeroMap = false;
    open(string(kStreamPath), read);
    checkReply(0, firstFile, gVnode);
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
    CHECK_EQ(state.used(), residentBytes + 0x2000);
    CHECK(pf_pool_holds(&state.zones.files, firstFile, 0x2000));
    close(PF_SERVE_MAP_FD_BASE, PF_EBADPARM);
    CHECK(c.map[0].kept);
    CHECK_EQ(state.used(), residentBytes + 0x2000);
    // A kept slot is never handed out again: the next map takes slot 1 and a fresh span.
    state.quarantined = false;
    state.failUnmap = false;
    open(string(kStreamPath), read);
    checkReply(1, firstFile + 0x2000, gVnode);
    CHECK(c.map[0].kept);
    close(PF_SERVE_MAP_FD_BASE + 1);
    CHECK(!c.map[1].used);
    CHECK_EQ(state.used(), residentBytes + 0x2000);
    // Every slot kept: further opens fall back to streams, nothing maps over a pinned span.
    state.failUnmap = true;
    for (unsigned slot = 1; slot < PF_SERVE_MAPS; ++slot) {
        state.quarantined = false;
        open(string(kStreamPath), read);
        checkReply(slot, firstFile + slot * 0x2000, gVnode);
        close(PF_SERVE_MAP_FD_BASE + slot);
        CHECK(c.map[slot].kept);
    }
    state.quarantined = false;
    state.failUnmap = false;
    expectFallback(string(kStreamPath), gVnode);
    CHECK_EQ(state.used(), residentBytes + PF_SERVE_MAPS * 0x2000);
    // The PD release (stopServe) frees the used slots' spans, then pf_serve_close forgets them.
    for (const auto &slot : c.map)
        if (slot.used) CHECK_EQ(pf_pool_free(&state.zones.files, slot.pool_off, slot.aligned_bytes), 0);
    pf_serve_close(&c);
    for (const auto &slot : c.map) CHECK(!slot.used && !slot.kept);
    CHECK_EQ(state.used(), residentBytes);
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
        LatePayload late{};
        uint32_t sequence = 0;
        const auto forward = [&](uint32_t handle, uint32_t sc, std::initializer_list<PfWireArg> args,
                                 bool timeout, const auto &dsp) {
            const uint64_t context = ((uint64_t)++sequence << 16) | (late.context ? 0x301 : 0x201);
            return calculator_invoke(state, late, context, handle, sc, args, timeout, dsp);
        };
        const auto reverseReply = [&](uint32_t expectedBytes, int32_t expected = PF_OK) {
            PfWireArg next[4];
            pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.zones.payloads.base), ++c.rctx, c.result,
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
                const uint64_t used = state.used();
                CHECK_EQ(forward(0, pf_sc(0, 2, 2), {{0, prim, 8, 0, 0}, {0, missing.p, missing.n, 0, 0},
                                 {0, out, 8, 0, 1}, {0, errText, sizeof errText, 0, 1}}, false, [&](auto arg) {
                    openEnv(string("libmissing_skel.so"), string(";"), read, PF_EFAILED);
                    PfWireArg next[4];
                    pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.zones.payloads.base), ++c.rctx, c.result,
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
                CHECK_EQ(state.used(), used);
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
                    const uint64_t usedMapped = state.used();
                    close(PF_SERVE_MAP_FD_BASE);
                    // The unmap was acknowledged and the span given back BEFORE the NEXT2 carries the reply.
                    CHECK_EQ(state.unmapCalls, unmaps + 1);
                    CHECK(!c.map[0].used);
                    CHECK(!pf_pool_holds(&state.zones.files, spanOff, spanBytes));
                    CHECK_EQ(state.used(), usedMapped - spanBytes);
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
            CHECK_EQ(state.used(), residentBytes + (scenario == LateDependency ? PF_POOL_ALIGN : 0));
            if (late.context) {
                CHECK_EQ(retire(&state.zones.payloads, &late, late.context + 0x10000), 0);
                CHECK(pf_pool_holds(&state.zones.payloads, late.offset, late.bytes));
            }
        }
        if (scenario == LateDependency) {
            uint8_t response[PF_RSP_BYTES]{};
            pf_put64(response, late.context);
            uint64_t ctx = 0;
            pf_rsp_parse(response, &ctx, nullptr);
            CHECK_EQ(retire(&state.zones.payloads, &late, ctx), 1);
            CHECK_EQ(retire(&state.zones.payloads, &late, ctx), 0);
        }
        CHECK_EQ(state.used(), residentBytes);
        CHECK_EQ(state.live(), 1);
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
        pf_next2_prepare(arena, pf_dsp_addr(PF_BANK, state.zones.payloads.base), c.rctx, c.result,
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
    checkReply(0, firstFile, gVnode);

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
    CHECK_EQ(state.used(), residentBytes);
    CHECK_EQ(state.live(), 1);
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
    CHECK_EQ(state.used(), residentBytes);
    CHECK_EQ(gVnode.opens, gVnode.closes);
}

// ---- a library file on a page that held a payload (REA-dsp-session-1223) ----
// The DSP's cache as the shell uses it: it keeps what it read of a payload, it maps a file without a cache operation, it drops
// a file's exact range at the unmap, and it drops everything when 1 MiB or more is unmapped at once.
struct DspCache {
    std::map<uint64_t, std::vector<uint8_t>> pages;            // by DSP address
    void read(uint64_t dsp, const uint8_t *memory, uint64_t bytes)
    {
        for (uint64_t at = 0; at < bytes; at += PF_POOL_ALIGN)
            pages.try_emplace(dsp + at, memory + at, memory + at + PF_POOL_ALIGN);
    }
    bool same(uint64_t dsp, const uint8_t *file, uint64_t bytes) const
    {
        for (uint64_t at = 0; at < bytes; at += PF_POOL_ALIGN)
            if (memcmp(pages.at(dsp + at).data(), file + at, PF_POOL_ALIGN)) return false;
        return true;
    }
    void unmapped(uint64_t dsp, uint64_t bytes)
    {
        if (bytes >= 0x100000) return pages.clear();
        for (uint64_t at = 0; at < bytes; at += PF_POOL_ALIGN) pages.erase(dsp + at);
    }
};

struct Sessions {
    PfPool *payloads, *files;
    std::vector<uint8_t> memory = std::vector<uint8_t>(PF_POOL_BYTES);
    DspCache cache{};
    std::set<uint64_t> payloadPages{}, filePages{};            // every page that ever held one, over all lives of the driver
    unsigned opens = 0, wrong = 0;

    struct Span {uint64_t off, bytes;};
    Span payload(uint64_t size, uint8_t with)
    {
        Span s{};
        const int64_t off = pf_pool_alloc(payloads, size, &s.bytes);
        CHECK(off >= 0);
        s.off = (uint64_t)off;
        memset(memory.data() + s.off, with, s.bytes);
        cache.read(payloads->base + s.off, memory.data() + s.off, s.bytes);
        for (uint64_t at = 0; at < s.bytes; at += PF_POOL_ALIGN) payloadPages.insert(s.off + at);
        return s;
    }
    void done(const Span &s) {CHECK_EQ(pf_pool_free(payloads, s.off, s.bytes), 0);}
    // One library through the file service, as the kext's trace shows it: the NEXT2 that brought the request is answered, the
    // file gets its span, MEM_MAP, NEXT2 with the reply, the loader reads, MEM_UNMAP. nested: a library it depends on.
    void library(Span &next2, unsigned pages, uint8_t with, unsigned nested = 0)
    {
        done(next2);
        Span file{};
        const int64_t off = pf_pool_alloc(files, pages * PF_POOL_ALIGN, &file.bytes);
        CHECK(off >= 0);
        file.off = (uint64_t)off;
        const std::vector<uint8_t> text(file.bytes, with);
        memcpy(memory.data() + file.off, text.data(), file.bytes);
        for (uint64_t at = 0; at < file.bytes; at += PF_POOL_ALIGN) filePages.insert(file.off + at);
        done(payload(904, 0xa1));
        next2 = payload(640, 0xa2);
        ++opens;
        cache.read(files->base + file.off, memory.data() + file.off, file.bytes);
        if (!cache.same(files->base + file.off, text.data(), file.bytes)) ++wrong;
        if (nested) library(next2, nested, (uint8_t)(with + 1));
        done(next2);
        done(payload(536, 0xa3));
        cache.unmapped(files->base + file.off, file.bytes);
        CHECK_EQ(pf_pool_free(files, file.off, file.bytes), 0);
        next2 = payload(640, 0xa4);
    }
    void life(unsigned sessions, uint64_t resident)
    {
        const Span fixed = payload(resident, 0x11);
        Span next2 = payload(640, 0xa0);                       // parked until the DSP's next reverse call
        std::vector<LatePayload> late;
        for (unsigned n = 0; n < sessions; ++n) {
            const Span open = payload(1280, 0xb0);
            const bool two = n % 5 == 3;                       // a second client is inside an invoke of its own
            const Span other = two ? payload(516, 0xb1) : Span{};
            library(next2, n % 2 ? 0xea : 2, (uint8_t)(0x40 + n % 7), n % 9 == 4 ? 3 : 0);
            done(open);
            // a queue session: the wait holds its page while the other thread's invokes come and go
            const Span wait = payload(516, 0xb2);
            for (const uint8_t with : {0xb3, 0xb4, 0xb5}) done(payload(904, with));
            if (n % 11 == 7) {                                 // the client dies here: its reply comes later or never
                late.push_back({n + 1u, wait.off, wait.bytes});
            } else {
                done(wait);
            }
            if (two) done(other);
            if (n % 6 == 5) done(payload(3 * PF_POOL_ALIGN, 0xb6));      // larger inline arguments
            if (n % 23 == 22) cache.unmapped(0, 0x100000);     // some client's 1 MiB buffer
            if (late.size() == 3) {
                CHECK_EQ(retire(payloads, &late.front(), late.front().context), 1);
                late.erase(late.begin());
            }
        }
        // the driver stops: the PD is gone, every span goes back
        for (auto &l : late) CHECK_EQ(retire(payloads, &l, l.context), 1);
        done(next2);
        done(fixed);
    }
};

static void library_pages()
{
    constexpr uint64_t base = 0x7e000000, resident = 0x766000;
    // One pool for both, as the kext had it up to 77d3ceb0f: the model must show the defect, or it proves nothing below.
    PfPool one;
    pf_pool_init(&one, base, 0, PF_POOL_BYTES);
    Sessions before{&one, &one};
    before.life(200, resident);
    CHECK(before.wrong > 0 && before.wrong < before.opens);
    CHECK_EQ(one.used_bytes, 0);

    PfArena zones;
    pf_arena_init(&zones, base, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);
    CHECK_EQ(zones.files.first, PF_PAYLOAD_ZONE_BYTES);
    CHECK_EQ(zones.files.base, zones.payloads.base);
    CHECK_EQ(zones.payloads.bytes + zones.files.bytes, PF_POOL_BYTES);
    Sessions now{&zones.payloads, &zones.files};
    for (unsigned life = 0; life < 3; ++life) {                // the next process at the same address, the DSP's cache kept
        now.life(200, resident);
        CHECK_EQ(pf_arena_used(&zones), 0);
        pf_arena_init(&zones, base, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);
    }
    CHECK_EQ(now.opens, 3 * before.opens);
    CHECK_EQ(now.wrong, 0);
    std::vector<uint64_t> both;
    std::set_intersection(now.payloadPages.begin(), now.payloadPages.end(), now.filePages.begin(), now.filePages.end(),
                          std::back_inserter(both));
    CHECK(both.empty());
    CHECK(*now.payloadPages.rbegin() < PF_PAYLOAD_ZONE_BYTES && *now.filePages.begin() >= PF_PAYLOAD_ZONE_BYTES);

    // Processes whose arenas overlap differently: one's payload pages are the next one's file zone. What keeps the files right
    // is that INIT_RELEASE drops the bank's cache lines, so nothing of a process may be used again before its answer.
    for (const bool answered : {false, true}) {
        Sessions next{&zones.payloads, &zones.files};
        for (unsigned life = 0; life < 4; ++life) {
            pf_arena_init(&zones, base + (life % 2) * PF_FILE_ZONE_BYTES, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);
            next.life(20, resident);                           // too short for some buffer's end to clear the cache
            if (answered) next.cache.pages.clear();
        }
        CHECK(answered ? !next.wrong : next.wrong > 0);
    }
    pf_arena_init(&zones, base, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);

    // Any order of requests, and full zones: a span lies in its own zone, and the other zone does not take it back.
    std::vector<std::pair<PfPool *, Sessions::Span>> live;
    uint32_t random = 1223;
    const auto next = [&](uint32_t below) {random = random * 1664525u + 1013904223u; return (random >> 8) % below;};
    unsigned refused = 0;
    for (unsigned step = 0; step < 20000; ++step) {
        PfPool *const zone = next(2) ? &zones.files : &zones.payloads;
        if (next(5) < 3 && live.size() < 40) {
            Sessions::Span s{};
            const int64_t off = pf_pool_alloc(zone, 1 + next(next(4) ? 0x4000 : 0x500000), &s.bytes);
            if (off < 0) {++refused; continue;}
            s.off = (uint64_t)off;
            CHECK(s.off >= zone->first && s.off + s.bytes <= zone->first + zone->bytes);
            live.push_back({zone, s});
        } else if (!live.empty()) {
            const size_t at = next((uint32_t)live.size());
            const auto [mine, s] = live[at];
            PfPool *const wrong = mine == &zones.files ? &zones.payloads : &zones.files;
            CHECK(!pf_pool_holds(wrong, s.off, s.bytes));
            CHECK_S(pf_pool_free(wrong, s.off, s.bytes), -1);
            CHECK_EQ(pf_pool_free(mine, s.off, s.bytes), 0);
            live.erase(live.begin() + (ptrdiff_t)at);
        }
    }
    CHECK(refused > 0);
    // A span over the border belongs to neither.
    CHECK(!pf_pool_holds(&zones.payloads, PF_PAYLOAD_ZONE_BYTES - PF_POOL_ALIGN, 2 * PF_POOL_ALIGN));
    CHECK_S(pf_pool_free(&zones.payloads, PF_PAYLOAD_ZONE_BYTES - PF_POOL_ALIGN, 2 * PF_POOL_ALIGN), -1);
    CHECK_S(pf_pool_free(&zones.files, PF_PAYLOAD_ZONE_BYTES - PF_POOL_ALIGN, 2 * PF_POOL_ALIGN), -1);

    // The kext takes library spans from the file zone, everything else from the payload zone, and bounds inline arguments by it.
    const std::string kext = sourceText("PianoFastrpcProcess.cpp"), client = sourceText("PianoFastrpcUserClient.cpp");
    const auto count = [](const std::string &text, const char *what) {
        unsigned n = 0;
        for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; ++at) ++n;
        return n;
    };
    const size_t map = kext.find("int fsFileMap("), unmap = kext.find("int fsFileUnmap("), end = kext.find("// ---- a process's thread", unmap);
    CHECK(map < unmap && unmap < end && end != std::string::npos);
    const std::string file = kext.substr(map, end - map);
    CHECK_EQ(count(file, "takeSpan("), count(file, "takeSpan(p, p->zones.files, "));
    CHECK_EQ(count(file, "takeSpan("), 1);
    CHECK_EQ(count(file, "freeSpan("), count(file, "freeSpan(p->zones.files, "));
    CHECK_EQ(count(kext, "zones.files, "), count(file, "zones.files, "));      // nobody else takes or frees there
    CHECK_EQ(count(client, "if (arg.length > PF_PAYLOAD_ZONE_BYTES - inlineBytes)"), 1);
}

static void dma_pool()
{
    // The stock shell and its init memory leave room for in-flight forward and listener messages.
    PfArena zones;
    pf_arena_init(&zones, 0x7e000000, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);
    PfPool &pool = zones.payloads;
    const uint64_t shell = 1334884;
    CHECK_EQ(pf_pool_alloc(&pool, PF_SERVE_BYTES, nullptr), 0);
    CHECK(pf_pool_alloc(&pool, shell, nullptr) > 0);
    CHECK(pf_pool_alloc(&pool, pf_init_mem_bytes(shell), nullptr) > 0);
    // Every invoke id with a payload of its own, and 4 MiB of inline arguments in one more.
    for (unsigned id = 1; id <= 255; ++id) CHECK(pf_pool_alloc(&pool, PF_POOL_ALIGN, nullptr) > 0);
    CHECK(pf_pool_alloc(&pool, 4u << 20, nullptr) > 0);
    // ggml's library beside a 10 MiB one, then ggml's beside the C++ library that it may hold until its close.
    for (const uint64_t other : {uint64_t(10) << 20, uint64_t(kLibcxxSize)}) {
        uint64_t bytes = 0;
        const int64_t ggml = pf_pool_alloc(&zones.files, 954400, &bytes);
        CHECK_S(ggml, (int64_t)PF_PAYLOAD_ZONE_BYTES);
        CHECK(pf_pool_alloc(&zones.files, other, nullptr) > ggml);
        pf_arena_init(&zones, 0x7e000000, PF_POOL_BYTES, PF_FILE_ZONE_BYTES);
    }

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
// ---- the shell's sources on an installed system: no FAT dsp_a, so the staged copy ----
static void shell_sources(void)
{
    CHECK_EQ(PF_FILE_ENOENT, ENOENT);
    // The staged copy answers only a missing file of another library directory.
    CHECK(!strcmp(PF_LIBDIR_DEFAULT, "/usr/lib/npu-dsp"));
    CHECK(!strcmp(PF_LIBDIR_STAGED, "/private/var/piano/npu-dsp"));
    CHECK(!strcmp(PF_LIBDIR_APPS, "/usr/local/lib/piano-dsp"));
    CHECK_EQ(pf_libdir_fallback(ENOENT, PF_LIBDIR_DEFAULT), 1);
    CHECK_EQ(pf_libdir_fallback(ENOENT, "/usr/local/share/npu"), 1);   // piano-fastrpc-libdir names its own
    CHECK_EQ(pf_libdir_fallback(ENOENT, PF_LIBDIR_STAGED), 0);        // the library directory is the staged copy: not twice
    CHECK_EQ(pf_libdir_fallback(ENXIO, PF_LIBDIR_DEFAULT), 0);        // only a missing file is looked up again
    CHECK_EQ(pf_libdir_fallback(EIO, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(EACCES, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(ENAMETOOLONG, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(0, PF_LIBDIR_DEFAULT), 0);
    CHECK_EQ(pf_libdir_fallback(ENOENT, nullptr), 0);

    // Search order: piano-fastrpc-libdir -> /private/var/piano/npu-dsp -> /usr/local/lib/piano-dsp (deduplicated).
    const char *dirs[3] = {};
    CHECK_EQ(pf_libdir_search(PF_LIBDIR_DEFAULT, dirs), 3u);
    CHECK(!strcmp(dirs[0], PF_LIBDIR_DEFAULT) && !strcmp(dirs[1], PF_LIBDIR_STAGED) && !strcmp(dirs[2], PF_LIBDIR_APPS));
    CHECK_EQ(pf_libdir_search(PF_LIBDIR_STAGED, dirs), 2u);
    CHECK(!strcmp(dirs[0], PF_LIBDIR_STAGED) && !strcmp(dirs[1], PF_LIBDIR_APPS));
    CHECK_EQ(pf_libdir_search(PF_LIBDIR_APPS, dirs), 2u);
    CHECK(!strcmp(dirs[0], PF_LIBDIR_APPS) && !strcmp(dirs[1], PF_LIBDIR_STAGED));
    CHECK_EQ(pf_libdir_search("", dirs), 3u);
    CHECK(!strcmp(dirs[0], PF_LIBDIR_DEFAULT));
    CHECK_EQ(pf_libdir_search(nullptr, nullptr), 0u);

}

// ---- the sysctl texts: the world-readable ready line carries state only ----
static void sysctl_texts(void)
{
    char ready[128], state[512];
    // The full state (root only), byte-exact.
    const PfStatusFacts f = {1, 8, 0, 1};
    CHECK(pf_state_header_text(state, sizeof state, &f) > 0);
    CHECK(!strcmp(state, "piano-fastrpc version=1 enabled=1 stage=8 (serving) error=0 up=1\n"));
    PfProcessFacts n{};
    n.limit = PF_CLIENTS; n.live = 2; n.most = 3; n.created = 14; n.failed = 1; n.died = 4; n.ended = 12; n.stuck = 1; n.refused = 5;
    n.create_error = 60; n.create_us_last = 19000; n.create_us_max = 27000; n.exit_notices = 11;
    n.calls = 6; n.calls_max = 9; n.owner_ends = 7; n.timeouts = 8;
    n.times = {4, 42, 30, 120};
    n.copied_in = 123; n.copied_out = 456; n.mapped = 5000000000ull; n.invoke_traces = 17;
    CHECK(pf_process_state_text(state, sizeof state, &n) > 0);
    CHECK(!strcmp(state,
        "processes live=2 most=3 limit=10 created=14 failed=1 died=4 ended=12 stuck=1 refused=5 create_us_last=19000 "
        "create_us_max=27000 create_error=60 exit_notices=11\n"
        "user calls=6 calls_max=9 owner_ends=7 timeouts=8 dma_uncertain=0\n"
        "forward samples=4 invoke_us_last=42 invoke_us_min=30 invoke_us_max=120\n"
        "transfer copied_in=123 copied_out=456 mapped=5000000000 invoke_traces=17\n"));
    n.serve = {9, 2, 1, 5, 0, 1, 1, 77, 3, 2, 1, 1, 1, 70000, "apps_std"};
    CHECK(pf_serve_state_text(state, sizeof state, &n.serve) > 0);
    CHECK(!strcmp(state,
        "serve calls=9 opens=2 missing=1 reads=5 refused=0 unknown=1 bytes=70000 note=\"apps_std\"\n"
        "reverse unknown_call=3 handle=0x1 method=77 file_maps=2 file_map_fallbacks=1 file_unmaps=1 file_unmaps_kept=1\n"));
    const PfProcessLine line = {3, "serving", 40, 1, 2, 1, 9, 0x7e000000, 0x766000, 0x800000, 0x2000, 0xe9000, 0, 1};
    CHECK(pf_process_line_text(state, sizeof state, &line) > 0);
    CHECK(!strcmp(state,
        "process id=3 state=serving calls=40 timeouts=1 waiting=2 next2_parked=1 reverse_calls=9 pool base=0x7e000000 "
        "used=0x766000 high=0x800000 failed=0 file_zone used=0x2000 high=0xe9000 failed=1\n"));
    CHECK(pf_shell_state_text(state, sizeof state, 0, 1334884) > 0);
    CHECK(!strcmp(state, "shell error=0 bytes=1334884\n"));
    CHECK(pf_transport_state_text(state, sizeof state, 1, 1, 77, 2) > 0);
    CHECK(!strcmp(state, "glink irq_requested=1 irq_armed=1 irq_wakes=77 poll_fallbacks=2\n"));
    {   // The longest texts: every field at its type's widest, and a process on every id. A reader's buffer holds them.
        PfStatusFacts wide;
        PfProcessFacts counts;
        PfDmaFacts memory;
        PfProcessLine process;
        memset(&wide, 0xff, sizeof wide);
        memset(static_cast<void *>(&counts), 0xff, sizeof counts);
        memset(&memory, 0xff, sizeof memory);
        memset(static_cast<void *>(&process), 0xff, sizeof process);
        wide.error = counts.create_error = INT32_MIN;
        memset(counts.serve.note, 'n', sizeof counts.serve.note - 1);
        counts.serve.note[sizeof counts.serve.note - 1] = 0;
        int header = 0;
        for (wide.stage = -12; wide.stage <= 12; ++wide.stage) header = std::max(header, pf_state_header_text(nullptr, 0, &wide));
        const int text = header + pf_shell_state_text(nullptr, 0, INT32_MIN, UINT64_MAX) + pf_process_state_text(nullptr, 0, &counts) +
                         pf_serve_state_text(nullptr, 0, &counts.serve) + pf_dma_state_text(nullptr, 0, &memory) +
                         pf_dma_pages_text(nullptr, 0, &memory) +
                         pf_transport_state_text(nullptr, 0, ~0u, ~0u, ~0ull, ~0ull);
        process.state = "starting";
        const int lines = (int)PF_CLIENTS * pf_process_line_text(nullptr, 0, &process);
        printf("   longest texts: state %d of %u bytes, processes %d of %u\n", text + 1, PF_STATE_TEXT_BYTES, lines + 1,
               PF_PROCESSES_TEXT_BYTES);
        CHECK(text + 1 <= (int)PF_STATE_TEXT_BYTES);
        CHECK(lines + 1 <= (int)PF_PROCESSES_TEXT_BYTES);
    }
    // Two processes' reverse calls add up, and the last unknown call's place is kept.
    PfServeCounts total{};
    pf_serve_counts_add(&total, &n.serve);
    n.serve.unknown = 0;
    n.serve.note[0] = 0;
    n.serve.unknown_method = 1;
    pf_serve_counts_add(&total, &n.serve);
    CHECK(total.calls == 18 && total.opens == 4 && total.missing == 2 && total.reads == 10 && total.unknown == 1);
    CHECK(total.file_maps == 4 && total.file_map_fallbacks == 2 && total.file_unmaps == 2 && total.file_unmaps_kept == 2);
    CHECK(total.bytes == 140000 && total.unknown_method == 77 && !strcmp(total.note, "apps_std"));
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
    pf_ready_text(ready, sizeof ready, -5, 60, 0);
    CHECK(!strcmp(ready, "stage=-5 (GLINK channel) up=0 error=60"));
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
    translation();
    address_range();
    init_create();
    wire();
    builders();
    invoke_option();
    dispatch_table();
    owner_death_wait();
    default_locking_off();
    pool();
    dma_budget();
    compute_cbs();
    dma_banks();
    dma_run();
    dma_banks_run();
    dma_import();
    dma_read_import();
    dma_wired_limit();
    dma_large_pages();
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
    library_pages();
    shell_sources();
    printf("PianoFastrpc host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
