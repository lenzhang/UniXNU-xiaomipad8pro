// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoCdsp's plan host tests (the NPU lane's S2): the boot-argument gate (on by default, piano-cdsp=0 off), the step
// table under the knobs, the two PAS images' order and their exact SCM words, MXC vote sharing and the NSP
// and nsp_noc BCM "CO0" votes, the GLINK edge "cdsp"'s descriptor wiring and its
// version handshake against a model DSP, and the SMP2P item ownership, ready and stop handshakes.
// PianoCdspPlan.c plus the shared protocol
// code it drives in the kernel (QcomRpmh.c, QcomGlink.c, QcomSmp2p.c from package/PianoPower).
#include "../PianoCdspPlan.h"
#include "../PianoCdspIrq.h"
#include "QcomRpmh.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#include <PianoMmVotes.h>
#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <stdio.h>
#include <string.h>
#include <string>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
#define CHECK_EQ(a, b) do { const unsigned long long va_ = (unsigned long long)(a), vb_ = (unsigned long long)(b); \
    ++checks; if (va_ != vb_) { ++failures; printf("FAIL line %d: %s == %s (%#llx != %#llx)\n", __LINE__, #a, #b, va_, vb_); } } while (0)

static void gate(void)
{
    // On by default (S47+): the default knobs are enabled; piano-cdsp=0 (any value but 1) turns it off.
    PianoCdspKnobs k = piano_cdsp_knobs_default();
    CHECK_EQ(k.enabled, 1);
    CHECK_EQ(k.delay, 15);
    CHECK_EQ(k.qmp, 1);
    CHECK_EQ(k.rpmh, 1);
    CHECK_EQ(k.trace, 1);
    CHECK_EQ(k.irq, 1);
    CHECK(piano_cdsp_requested(&k));                    // the default is on
    CHECK(!piano_cdsp_requested(nullptr));
    k.enabled = 2; CHECK(!piano_cdsp_requested(&k));   // 2 is not the gate; nothing may map
    k.enabled = 0; CHECK(!piano_cdsp_requested(&k));   // piano-cdsp=0 turns it off
    // The gated-off path: with enabled 0 no step runs at all (no window mapped, no doorbell, no vote, no PAS call).
    PianoCdspKnobs off = piano_cdsp_knobs_default();
    off.enabled = 0;
    for (int step = 0; step <= 40; ++step) CHECK(!piano_cdsp_step_allowed(&off, step));
    // The skip rules: load_state needs piano-cdsp-qmp, the rails need piano-cdsp-rpmh. The default knobs are on.
    PianoCdspKnobs on = piano_cdsp_knobs_default();
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_MAPPED));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_SURVEYED));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_FIRMWARE));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_SMP2P));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_DOORBELLS));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_LOAD_STATE));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_RAILS));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_READY));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_GLINK));
    on.qmp = 0;
    CHECK(!piano_cdsp_step_allowed(&on, PIANO_CDSP_LOAD_STATE));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_RAILS));
    on.qmp = 1; on.rpmh = 0;
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_LOAD_STATE));
    CHECK(!piano_cdsp_step_allowed(&on, PIANO_CDSP_RAILS));
    CHECK(piano_cdsp_step_allowed(&on, PIANO_CDSP_DTB_META));
    // piano-cdsp-stop=N truncates before step N; the earlier steps stay.
    PianoCdspKnobs stop = on; stop.rpmh = 1; stop.stop = PIANO_CDSP_LOAD_STATE;
    CHECK(piano_cdsp_step_allowed(&stop, PIANO_CDSP_DOORBELLS));
    CHECK(!piano_cdsp_step_allowed(&stop, PIANO_CDSP_LOAD_STATE));
    CHECK(!piano_cdsp_step_allowed(&stop, PIANO_CDSP_STOPPED));
    stop.stop = 1;
    CHECK(!piano_cdsp_step_allowed(&stop, PIANO_CDSP_MAPPED));
    // Out-of-range steps are never allowed.
    stop.stop = 0;
    CHECK(!piano_cdsp_step_allowed(&stop, 0));
    CHECK(!piano_cdsp_step_allowed(&stop, PIANO_CDSP_STOPPED + 1));
    // The names the console and the sysctl print.
    CHECK(!strcmp(piano_cdsp_stage_name(PIANO_CDSP_READY), "DSP ready"));
    CHECK(!strcmp(piano_cdsp_stage_name(-PIANO_CDSP_RAILS), piano_cdsp_stage_name(PIANO_CDSP_RAILS)));
    CHECK(!strcmp(piano_cdsp_stage_name(PIANO_CDSP_STOPPED), "stopped"));
    CHECK(!strcmp(piano_cdsp_stage_name(9999), "?"));
}

static void doorbells()
{
    using namespace cdspirq;
    constexpr uint32_t glink = adspipcc::kEvGlink, smp2p = adspipcc::kEvSmp2p, send = 8;
    auto guard = pianoirq::missGuard(adspipcc::kMissLimit);
    CHECK(requested(true, true));
    CHECK(requested(true, true, true));
    CHECK(!requested(true, true, false)); // piano-fastrpc-irq=0
    CHECK(requested(true, false, false)); // no FastRPC client
    CHECK(!requested(false, true, true)); // piano-cdsp-irq=0 wins
    CHECK(!shouldArm(false, true, true, guard));
    CHECK(!shouldArm(true, false, true, guard));  // kill switch
    CHECK(!shouldArm(true, true, false, guard));  // absent owner, refused attach or storm
    CHECK(shouldArm(true, true, true, guard));    // includes a late ADSP attach
    CHECK_EQ(sliceMs(1000, false), 1000);
    CHECK_EQ(sliceMs(1000, true), 20);
    CHECK_EQ(sliceMs(3, true), 3);
    // The quiet watchdog: armed, healthy doorbells, no bridge retry (pad2 idle: 47.6 wakes/s at 20 ms).
    {
        auto healthy = pianoirq::missGuard(adspipcc::kMissLimit);
        CHECK(quietWatchdog(true, healthy, false));
        CHECK(!quietWatchdog(false, healthy, false));        // polling edge: the short period
        CHECK(!quietWatchdog(true, healthy, true));          // a bridge send/close waits for room
        auto missed = healthy;
        missed.miss();
        CHECK(!missed.dead && !quietWatchdog(true, missed, false));  // a missed doorbell: back to kPollMs
        missed.delivered();
        CHECK(quietWatchdog(true, missed, false));           // a delivered doorbell ends the run
        CHECK_EQ(sliceMs(1000, true, true), kQuietWatchdogMs);
        CHECK_EQ(sliceMs(1000, true, false), kPollMs);
        CHECK_EQ(sliceMs(100, true, true), 100);              // shorter waits keep their own bound
        CHECK_EQ(sliceMs(1000, false, true), 1000);           // no edge: unchanged
        CHECK(1000 / kQuietWatchdogMs <= 4 && kQuietWatchdogMs > kPollMs);
    }
    CHECK_EQ(events(0, false, false, true), 0);
    CHECK_EQ(events(0, true, false, true), kPoll);
    CHECK_EQ(events(send, true, false, false), send | kPoll);
    CHECK_EQ(events(smp2p, true, true, false), smp2p);
    CHECK_EQ(events(glink | send, true, true, false), glink | send);
    CHECK_EQ(events(0, true, true, true), kPoll | kWatchdog);

    const uint32_t expired = events(0, true, true, true);
    for (unsigned i = 0; i < 4; ++i) CHECK(!fellBack(guard, expired, false, false));
    CHECK_EQ(guard.total, 0);  // quiet watchdogs do not trip the guard
    CHECK(!fellBack(guard, expired, false, true));
    CHECK(!fellBack(guard, kPolledBell, false, false));
    CHECK_EQ(guard.run, 1);  // recovering the already serviced ID counts nothing
    CHECK(!fellBack(guard, kPolledBell, false, true));
    CHECK_EQ(guard.run, 2);
    CHECK(!fellBack(guard, send, false, true));
    CHECK_EQ(guard.run, 2);  // local send activity is not delivery
    CHECK(!fellBack(guard, expired, true, true));  // IRQ raced a watchdog
    CHECK_EQ(guard.run, 0);
    CHECK(!fellBack(guard, expired, false, true));
    CHECK(!fellBack(guard, expired, false, false));
    CHECK(!fellBack(guard, kPolledBell, false, true));
    CHECK(fellBack(guard, expired, false, true));
    CHECK_EQ(guard.total, 5);
    CHECK(!shouldArm(true, true, true, guard));
    CHECK_EQ(events(0, true, false, true), kPoll);
    CHECK(!fellBack(guard, kPoll, false, true));   // ordinary polls no longer judge the line
}

static void images_and_scm_words(void)
{
    // The two images in bring-up order: the DTB first, then the DSP; the S0-freed carve-out whole.
    PianoCdspImage img[2];
    piano_cdsp_images(img);
    CHECK_EQ((uintptr_t)img[0].pas, PIANO_CDSP_PAS_DTB);
    CHECK_EQ((uintptr_t)img[1].pas, PIANO_CDSP_PAS);
    CHECK_EQ(img[0].base, 0x9eb00000ull);
    CHECK_EQ(img[0].size, 0x80000ull);
    CHECK_EQ(img[1].base, PIANO_CDSP_MEM);
    CHECK_EQ(img[1].size, PIANO_CDSP_MEM_BYTES);
    CHECK(!strcmp(img[0].name, "DTB"));
    CHECK(!strcmp(img[1].name, "DSP"));
    CHECK_EQ(img[1].base + img[1].size, img[0].base);  // the DTB memory starts where the DSP carve-out ends

    // One image's three PAS ops in order, with the plan's arguments.
    PianoCdspOp op;
    CHECK(!piano_cdsp_image_op(&img[1], 0, 0xabcdef000ull, 0, &op));
    CHECK_EQ((uintptr_t)op.op, (uintptr_t)PIANO_CDSP_OP_INIT);
    CHECK_EQ((uintptr_t)op.pas, PIANO_CDSP_PAS);
    CHECK_EQ(op.a0, 0xabcdef000ull);
    CHECK(!piano_cdsp_image_op(&img[1], 1, 0, 0x300000ull, &op));
    CHECK_EQ((uintptr_t)op.op, (uintptr_t)PIANO_CDSP_OP_MEMSETUP);
    CHECK_EQ(op.a0, PIANO_CDSP_MEM);
    CHECK_EQ(op.a1, 0x300000ull);
    CHECK(!piano_cdsp_image_op(&img[1], 2, 0, 0, &op));
    CHECK_EQ((uintptr_t)op.op, (uintptr_t)PIANO_CDSP_OP_AUTH);
    CHECK(piano_cdsp_image_op(&img[1], 3, 0, 0, &op) == -1);
    CHECK(piano_cdsp_image_op(nullptr, 0, 0, 0, &op) == -1);

    // The exact SCM words (the fids and ARGINFO of Sm8750Scm's PAS helpers, as Sm8750Scm.h pins them).
    uint32_t fid = 0, arginfo = 0;
    uint64_t args[4] = {0, 0, 0, 0};
    CHECK(!piano_cdsp_image_op(&img[1], 0, 0xabcde000ull, 0, &op) && !piano_cdsp_op_words(&op, &fid, &arginfo, args));
    CHECK_EQ(fid, SM8750_SCM_PAS_INIT_IMAGE);
    CHECK_EQ(fid, 0x42000201ull);
    CHECK_EQ(arginfo, SM8750_SCM_ARGS(2, Sm8750ScmVal, Sm8750ScmRw, 0, 0));
    CHECK_EQ(args[0], PIANO_CDSP_PAS);
    CHECK_EQ(args[1], 0xabcde000ull);
    // The metadata must be 4 KiB aligned; the plan refuses what the secure world would refuse.
    CHECK(!piano_cdsp_image_op(&img[1], 0, 0xabcde123ull, 0, &op) && piano_cdsp_op_words(&op, &fid, &arginfo, args) == -2);
    CHECK(!piano_cdsp_image_op(&img[1], 1, 0, 0x300000ull, &op) && !piano_cdsp_op_words(&op, &fid, &arginfo, args));
    CHECK_EQ(fid, SM8750_SCM_PAS_MEM_SETUP);
    CHECK_EQ(fid, 0x42000202ull);
    CHECK_EQ(arginfo, SM8750_SCM_ARGS(3, 0, 0, 0, 0));
    CHECK_EQ(args[0], PIANO_CDSP_PAS);
    CHECK_EQ(args[1], PIANO_CDSP_MEM);
    CHECK_EQ(args[2], 0x300000ull);
    CHECK(!piano_cdsp_image_op(&img[1], 1, 0, 0x300001ull, &op) && piano_cdsp_op_words(&op, &fid, &arginfo, args) == -2);
    CHECK(!piano_cdsp_image_op(&img[1], 2, 0, 0, &op) && !piano_cdsp_op_words(&op, &fid, &arginfo, args));
    CHECK_EQ(fid, SM8750_SCM_PAS_AUTH_AND_RESET);
    CHECK_EQ(fid, 0x42000205ull);
    CHECK_EQ(arginfo, SM8750_SCM_ARGS(1, 0, 0, 0, 0));
    CHECK_EQ(args[0], PIANO_CDSP_PAS);

    // The stop's shutdowns: the DSP first, then its DTB; the words the ADSP driver's shutdownPas uses.
    PianoCdspOp off[2];
    CHECK_EQ((uintptr_t)piano_cdsp_shutdown_ops(1, 1, off), 2);
    CHECK_EQ((uintptr_t)off[0].op, (uintptr_t)PIANO_CDSP_OP_SHUTDOWN);
    CHECK_EQ((uintptr_t)off[0].pas, PIANO_CDSP_PAS);
    CHECK_EQ((uintptr_t)off[1].pas, PIANO_CDSP_PAS_DTB);
    CHECK_EQ((uintptr_t)piano_cdsp_shutdown_ops(1, 0, off), 1);
    CHECK_EQ((uintptr_t)piano_cdsp_shutdown_ops(0, 1, off), 1);
    CHECK_EQ((uintptr_t)off[0].pas, PIANO_CDSP_PAS_DTB);
    CHECK_EQ((uintptr_t)piano_cdsp_shutdown_ops(0, 0, off), 0);
    CHECK(!piano_cdsp_op_words(&off[0], &fid, &arginfo, args));
    CHECK_EQ(fid, SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06));
    CHECK_EQ(fid, 0x42000206ull);
    CHECK_EQ(arginfo, SM8750_SCM_ARGS(1, 0, 0, 0, 0));
    CHECK_EQ(args[0], off[0].pas);
    CHECK_EQ(args[1], 0);
    CHECK(piano_cdsp_op_words(nullptr, &fid, &arginfo, args) == -1);
}

static void global_sync(void)
{
    PianoCdspShare share = {};
    uint64_t regs[4] = {};
    constexpr uint64_t phys = 0x1234a000;
    piano_cdsp_share(&share, phys, regs);
    CHECK_EQ(share.source, 3);
    CHECK_EQ(share.base, 0x82600000);
    CHECK_EQ(share.size, 0x100000);
    CHECK_EQ(share.dest[0].vmid, 3);
    CHECK_EQ(share.dest[1].vmid, 0x1e);
    for (const auto &dest : share.dest) {
        CHECK_EQ(dest.perm, 6);
        CHECK_EQ(dest.context, 0);
        CHECK_EQ(dest.context_size, 0);
        CHECK_EQ(dest.reserved, 0);
    }
    CHECK_EQ(regs[0], phys + 64);
    CHECK_EQ(regs[1], 16);
    CHECK_EQ(regs[2], phys);
    CHECK_EQ(regs[3], phys + 192);
    CHECK_EQ(share.indirect[0], 4);
    CHECK_EQ(share.indirect[1], phys + 128);
    CHECK_EQ(share.indirect[2], 48);
    for (unsigned i = 3; i < 7; ++i) CHECK_EQ(share.indirect[i], 0);

    struct Model {uint64_t *args; unsigned calls; uint64_t result;} model = {regs, 0, 0};
    const Sm8750ScmOps ops = {&model, [](void *ctx, uint64_t raw[8]) {
        auto &m = *static_cast<Model *>(ctx);
        CHECK_EQ(raw[0], 0x42000c16);
        CHECK_EQ(raw[1], 7 | (1u << 4) | (1u << 8) | (1u << 12));
        for (unsigned i = 0; i < 4; ++i) CHECK_EQ(raw[i + 2], m.args[i]);
        raw[0] = 0;
        raw[1] = m.result;
        ++m.calls;
        return 0;
    }, [](void *) -> uint64_t {return 0;}, [](void *, uint32_t) {}, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    Sm8750Scm scm = {};
    Sm8750ScmInit(&scm, &ops);
    CHECK(Sm8750ScmCallIndirect(&scm, PIANO_CDSP_SHARE_FID, PIANO_CDSP_SHARE_ARGINFO, regs, nullptr) == Sm8750ScmOk);
    model.result = 1;
    CHECK(Sm8750ScmCallIndirect(&scm, PIANO_CDSP_SHARE_FID, PIANO_CDSP_SHARE_ARGINFO, regs, nullptr) == Sm8750ScmResultError);
    CHECK(Sm8750ScmCall(&scm, PIANO_CDSP_SHARE_FID, PIANO_CDSP_SHARE_ARGINFO, regs, nullptr) == Sm8750ScmArgument);
    ++regs[3];
    CHECK(Sm8750ScmCallIndirect(&scm, PIANO_CDSP_SHARE_FID, PIANO_CDSP_SHARE_ARGINFO, regs, nullptr) == Sm8750ScmArgument);
    CHECK_EQ(model.calls, 2);
}

// A cmd-db resource the way qcom_cmd_db_find would fill it: address and the aux words (levels) as LE u16s.
static QcomRpmhResource rail(uint32_t address, const uint16_t *levels, unsigned n)
{
    QcomRpmhResource r = {};
    r.address = address;
    r.level_count = n;
    for (unsigned i = 0; i < n && i < QCOM_RPMH_MAX_LEVELS; ++i) r.levels[i] = levels[i];
    return r;
}

static void votes(void)
{
    const uint16_t mxcLevels[] = {0, 192, 448}, nspLevels[] = {0, 512};
    QcomRpmhResource mxc = rail(0x300a0, mxcLevels, 3), nsp = rail(0x30100, nspLevels, 2);
    uint32_t mxcIndex = 99, nspIndex = 99;
    CHECK(!qcom_rpmh_level_index(&mxc, UINT32_MAX, &mxcIndex));
    CHECK(!qcom_rpmh_level_index(&nsp, UINT32_MAX, &nspIndex));
    CHECK_EQ(mxcIndex, 2);
    CHECK_EQ(nspIndex, 1);

    struct Bus {
        QcomRpmhResource mxc;
        uint32_t address;
        uint32_t data;
        unsigned writes;
    } bus = {mxc, 0, 0, 0};
    const PianoMmVotesOps ops = {
        &bus,
        [](void *ctx, unsigned) {return static_cast<Bus *>(ctx)->mxc.address;},
        [](void *ctx, unsigned, uint32_t vlvl, uint32_t *level) {
            return qcom_rpmh_level_index(&static_cast<Bus *>(ctx)->mxc, vlvl, level);
        },
        [](void *ctx, const PianoMmCmd *commands, unsigned count) {
            CHECK_EQ(count, 1);
            Bus &b = *static_cast<Bus *>(ctx);
            b.address = commands[0].addr;
            b.data = commands[0].data;
            ++b.writes;
            return 0;
        },
        [](void *, uint32_t) {}, nullptr,
    };
    volatile uint32_t words[PIANO_MM_WORDS] = {}, owner = 0;
    PianoMmVotes video = {}, cdsp = {};
    video.words = cdsp.words = words;
    video.lock = cdsp.lock = &owner;
    video.ops = cdsp.ops = &ops;
    video.client = PIANO_MM_VIDEO;
    video.tag = PianoMmTagVideo;
    cdsp.client = PIANO_MM_CDSP;
    cdsp.tag = 0x43445350u;
    const uint32_t videoNeed[PIANO_MM_RESOURCES] = {192, 0, 0};
    const uint32_t proxyNeed[PIANO_MM_RESOURCES] = {mxc.levels[mxcIndex], 0, 0};
    const uint32_t off[PIANO_MM_RESOURCES] = {};
    const uint32_t mask = 1u << PIANO_MM_MXC;
    CHECK_EQ(piano_mm_votes_update(&video, mask, videoNeed), 0);
    CHECK_EQ(bus.address, mxc.address);
    CHECK_EQ(bus.data, 1);
    CHECK_EQ(piano_mm_votes_update(&cdsp, mask, proxyNeed), 0);
    CHECK_EQ(bus.data, mxcIndex);
    CHECK_EQ(piano_mm_holders(&cdsp, PIANO_MM_MXC), (1u << PIANO_MM_CDSP) | (1u << PIANO_MM_VIDEO));
    CHECK_EQ(piano_mm_votes_update(&cdsp, mask, off), 0);
    CHECK_EQ(bus.data, 1);
    CHECK_EQ(piano_mm_votes_update(&video, mask, off), 0);
    CHECK_EQ(bus.data, 0);
    CHECK_EQ(bus.writes, 4);
    CHECK_EQ(owner, 0);

    // CO0 is an enable-mask BCM just like MM1. Only the command-address lookup
    // depends on cmd-db, so these words do not depend on the aux values.
    CHECK_EQ(PIANO_CDSP_CO0_ON, 0x60000001u);
    CHECK_EQ(PIANO_CDSP_CO0_OFF, 0x40000000u);

}

// The GLINK edge: the descriptor wiring, then the version handshake against a model DSP (QcomGlink.c drives it, as the
// kernel shell does once the DSP is up).
static unsigned kicks;
static void kick(void *) { ++kicks; }
static void glink_edge(void)
{
    // The native transport's items: the descriptor's words 0-1 are our tail/head, 2-3 the remote's; FIFO_0 is ours.
    static volatile uint32_t desc[4];
    static volatile uint8_t txf[PIANO_CDSP_GLINK_FIFO], rxf[4096];
    memset((void *)desc, 0, sizeof desc);
    memset((void *)txf, 0, sizeof txf);
    QcomGlinkFifo tx = {}, rx = {};
    piano_cdsp_glink_wire(desc, txf, PIANO_CDSP_GLINK_FIFO, &tx, &rx);
    CHECK(tx.head == &desc[1] && tx.tail == &desc[0]);
    CHECK(tx.data == txf && tx.length == PIANO_CDSP_GLINK_FIFO);
    CHECK(rx.head == &desc[3] && rx.tail == &desc[2]);
    CHECK(rx.data == nullptr && rx.length == 0);
    // The sizes the SMEM allocation makes once the edge opens (qcom_glink_smem: 32-byte descriptor, 16 KiB FIFO_0).
    CHECK_EQ(PIANO_CDSP_GLINK_TX, 479);
    CHECK_EQ(PIANO_CDSP_GLINK_RX, 480);
    CHECK_EQ(PIANO_CDSP_GLINK_FIFO, 0x4000);

    QcomGlink g;
    qcom_glink_init(&g, tx, rx, kick, nullptr);
    // First poll: the VERSION goes out on our FIFO (and the remote's FIFO is not there yet).
    CHECK(qcom_glink_poll(&g) >= 0);
    CHECK(g.version_sent);
    CHECK(!g.version_agreed);
    CHECK(desc[0] != desc[1]);  // our tail moved: something was written

    // The model DSP answers VERSION_ACK and makes its own FIFO; the edge agrees.
    desc[2] = 0;
    desc[3] = 8;
    enum { GLINK_VERSION_1 = 1 };  // QcomGlink.c's
    uint8_t msg[8] = {(uint8_t)QCOM_GLINK_VERSION_ACK, 0, (uint8_t)GLINK_VERSION_1, 0, 0, 0, 0, 0};
    qcom_glink_set_rx(&g, rxf, sizeof rxf);
    for (unsigned i = 0; i < 8; ++i) rxf[i] = msg[i];
    CHECK(qcom_glink_poll(&g) >= 1);
    CHECK(g.version_agreed);
    // Replay the startup burst before the client registers. Put FastRPC first
    // in the burst to also catch eviction by the remaining four services.
    const char *const names[] = {"fastrpcglink-apps-dsp", "LOOPBACK_CTL_CDSP", "IPCRTR",
                                 "cdsprmglink-apps-dsp", "cvp-glink-apps-dsp"};
    auto push = [&](const uint8_t *packet, unsigned bytes) {
        const uint32_t at = desc[3];
        for (unsigned i = 0; i < bytes; ++i) rxf[(at + i) % sizeof rxf] = packet[i];
        desc[3] = (at + ((bytes + 7) & ~7u)) % sizeof rxf;
    };
    constexpr unsigned remoteId = 0x1234;
    auto remoteOpen = [&](const char *name, unsigned id) {
        uint8_t open[64] = {QCOM_GLINK_OPEN, 0, uint8_t(id), uint8_t(id >> 8), uint8_t(strlen(name) + 1)};
        memcpy(open + 8, name, strlen(name) + 1);
        push(open, 8 + (unsigned)strlen(name) + 1);
    };
    for (unsigned i = 0; i < (sizeof names / sizeof names[0]); ++i) remoteOpen(names[i], remoteId + i);
    CHECK_EQ(qcom_glink_poll(&g), (sizeof names / sizeof names[0]));
    CHECK_EQ(g.unknown_opens, (sizeof names / sizeof names[0]));
    CHECK(strstr(g.unknown_names, names[0]) != nullptr);

    unsigned up = 0;
    QcomGlinkClient client = {
        [](void *context, QcomGlinkChannel *, int ready) {*static_cast<unsigned *>(context) = ready;},
        [](void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
            CHECK_EQ(length, 16);
            CHECK_EQ(data[0], 1);
        },
    };
    uint8_t storage[64];
    auto *channel = qcom_glink_channel(&g, names[0], sizeof storage, 1, storage, &client, &up, 1);
    CHECK(channel);
    if (!channel) return;
    CHECK_EQ(channel->rcid, remoteId);
    CHECK_EQ(g.late_opens, 1);
    const uint32_t ackAt = *tx.head;
    CHECK_EQ(qcom_glink_poll(&g), 0);
    CHECK_EQ(txf[ackAt], QCOM_GLINK_OPEN_ACK);
    CHECK_EQ(txf[ackAt + 2] | (unsigned(txf[ackAt + 3]) << 8), remoteId);
    CHECK_EQ(txf[ackAt + 8], QCOM_GLINK_OPEN);
    CHECK_EQ(txf[ackAt + 10] | (unsigned(txf[ackAt + 11]) << 8), channel->lcid);
    CHECK_EQ(up, 0);
    uint8_t ack[8] = {QCOM_GLINK_OPEN_ACK, 0, uint8_t(channel->lcid), uint8_t(channel->lcid >> 8)};
    push(ack, sizeof ack);
    uint8_t intent[16] = {QCOM_GLINK_INTENT, 0, uint8_t(remoteId & 0xff), uint8_t(remoteId >> 8), 1, 0, 0, 0,
                          64, 0, 0, 0, 7};
    push(intent, sizeof intent);
    CHECK_EQ(qcom_glink_poll(&g), 2);
    CHECK_EQ(up, 1);
    remoteOpen(names[0], remoteId);
    CHECK_EQ(qcom_glink_poll(&g), 1);
    CHECK_EQ(up, 1);
    CHECK_EQ(qcom_glink_send(&g, channel, "rpc", 3), QcomGlinkOk);
    // Feed one reply through the shared IRQ, lose the next edge, then
    // repeat with the FastRPC switch off. No local send wakes the receiver.
    struct Port {
        uint32_t id = adspipcc::id(6, 0);
        uint32_t recvId() {return id;}
        void clear(uint32_t value) {CHECK_EQ(value, id); id = adspipcc::kNone;}
        bool stray() {CHECK(false); return false;}
        void wake(uint32_t) {CHECK(false);} // no LPASS or AOP
    } port;
    static uint32_t pending;
    adspipcc::Core core{};
    adspipcc::setLive(core, true);
    cdspirq::GlinkWakes wakes{};
    auto guard = pianoirq::missGuard(adspipcc::kMissLimit);
    for (unsigned round = 0; round < 3; ++round) {
        const bool armed = cdspirq::shouldArm(true, cdspirq::requested(true, true, round != 2),
                                             adspipcc::lineLive(core), guard);
        if (armed) core.cdsp.set([](uint32_t bits, bool irq) {pending |= irq ? bits : cdspirq::kPolledBell;});
        else core.cdsp.set(nullptr);
        pending = 0;
        uint8_t reply[32] = {QCOM_GLINK_TX_DATA, 0, uint8_t(remoteId), uint8_t(remoteId >> 8), 1, 0, 0, 0, 16};
        reply[16] = 1;
        push(reply, sizeof reply);
        if (!round) adspipcc::service(port, core);
        CHECK_EQ(pending, round ? 0 : adspipcc::kEvGlink);
        const uint32_t bits = cdspirq::events(pending, true, armed, !pending);
        CHECK_EQ(bits, !round ? adspipcc::kEvGlink : round == 1 ? cdspirq::kPoll | cdspirq::kWatchdog : cdspirq::kPoll);
        const int received = qcom_glink_poll(&g);
        CHECK_EQ(received, 1);
        CHECK_EQ(g.rx_data, round + 1);
        wakes.record(bits, received > 0);
        CHECK_EQ(wakes.irq, 1);
        CHECK_EQ(wakes.recovered, round);
    }
    wakes.record(cdspirq::kWatchdog | cdspirq::kPoll, false);
    wakes.record(adspipcc::kEvSmp2p, true);
    CHECK_EQ(wakes.irq, 1);
    CHECK_EQ(wakes.recovered, 2);
    wakes.record(cdspirq::kPolledBell, true);
    wakes.record(cdspirq::kPoll | adspipcc::kEvGlink, true);
    CHECK_EQ(wakes.irq, 2);
    CHECK_EQ(wakes.recovered, 3);
    const uint32_t closeAt = *tx.head;
    CHECK_EQ(qcom_glink_unregister(&g, channel, 1), QcomGlinkOk);
    CHECK_EQ(txf[closeAt], QCOM_GLINK_CLOSE);
    CHECK_EQ(txf[closeAt + 2] | (unsigned(txf[closeAt + 3]) << 8), channel->lcid);
    CHECK_EQ(up, 0);
    CHECK(!channel->used);
    CHECK_EQ(qcom_glink_send(&g, channel, "rpc", 3), QcomGlinkNotOpen);
}

// Publish and discover the SMP2P items by ID in the modeled APPS/CDSP SMEM partition.
static void smp2p_handshake(void)
{
    CHECK_EQ(PIANO_CDSP_STOP_SET, PIANO_CDSP_MASTER_STOP);
    CHECK_EQ(PIANO_CDSP_MASTER_STOP, 1u << 0);
    CHECK_EQ(PIANO_CDSP_STOP_WAIT, PIANO_CDSP_SLAVE_STOP_ACK);
    CHECK_EQ(PIANO_CDSP_SLAVE_STOP_ACK, 1u << 3);
    CHECK_EQ(PIANO_CDSP_SLAVE_FATAL, 1u << 0);
    CHECK_EQ(PIANO_CDSP_SLAVE_READY, 1u << 1);
    CHECK_EQ(PIANO_CDSP_SLAVE_HANDOVER, 1u << 2);
    CHECK_EQ(PIANO_CDSP_SLAVE_SHUTDOWN_ACK, 1u << 7);
    // Firmware computes each item as table[source] + destination, independently of the APPS plan.
    constexpr unsigned dsp_rx = 427 + 5;
    constexpr unsigned dsp_tx = 94 + 0;
    CHECK_EQ(PIANO_CDSP_SMP2P_OUT, dsp_rx);
    CHECK_EQ(PIANO_CDSP_SMP2P_IN, dsp_tx);
    CHECK_EQ(PIANO_CDSP_REMOTE_PID, 5);
    CHECK_EQ(PIANO_CDSP_IPCC_CLIENT, 6);
    CHECK_EQ(PIANO_CDSP_PAS, 18);
    CHECK_EQ(PIANO_CDSP_PAS_DTB, 0x25);
    CHECK_EQ(PIANO_CDSP_CRASH_ITEM, 601);

    std::map<unsigned, std::array<uint32_t, QCOM_SMP2P_ITEM_BYTES / 4>> smem;
    auto lookup = [&smem](unsigned id) -> volatile uint32_t * {
        const auto item = smem.find(id);
        return item == smem.end() ? nullptr : item->second.data();
    };
    QcomSmp2p mine = {}, theirs = {};
    qcom_smp2p_init_out(&mine, smem[PIANO_CDSP_SMP2P_OUT].data(), 0, PIANO_CDSP_REMOTE_PID);
    const int entry = qcom_smp2p_add_entry(&mine, "master-kernel");
    CHECK(entry >= 0);
    const int master_header = qcom_smp2p_check_in(lookup(dsp_rx), 5, 0);
    CHECK_EQ(master_header, 0);
    CHECK(lookup(dsp_tx) == nullptr);
    if (master_header || entry < 0) return;

    qcom_smp2p_init_out(&theirs, smem[dsp_tx].data(), 5, 0);
    const int slave_entry = qcom_smp2p_add_entry(&theirs, "slave-kernel");
    CHECK(slave_entry >= 0);
    theirs.in = lookup(dsp_rx);
    const int seen = qcom_smp2p_find_in(&theirs, "master-kernel");
    CHECK(seen >= 0);
    mine.in = lookup(PIANO_CDSP_SMP2P_IN);
    const int slave_header = qcom_smp2p_check_in(mine.in, 0, PIANO_CDSP_REMOTE_PID);
    CHECK_EQ(slave_header, 0);
    if (slave_header || seen < 0 || slave_entry < 0) return;
    CHECK_EQ(qcom_smp2p_in_value(&theirs, seen), 0);

    uint32_t value = 0, changed = 0;
    (void)qcom_smp2p_service(&mine, "slave-kernel", &value, &changed);
    CHECK_EQ(value, 0);
    CHECK_EQ(changed, 0);
    CHECK_EQ(qcom_smp2p_update(&theirs, slave_entry, 1u << 1, 1u << 1), 1);
    (void)qcom_smp2p_service(&mine, "slave-kernel", &value, &changed);
    CHECK_EQ(changed & value, PIANO_CDSP_SLAVE_READY);
    (void)qcom_smp2p_service(&mine, "slave-kernel", &value, &changed);
    CHECK_EQ(value, PIANO_CDSP_SLAVE_READY);
    CHECK_EQ(changed, 0);

    // We set the stop bit; the DSP's view of master-kernel moves.
    CHECK(qcom_smp2p_update(&mine, entry, PIANO_CDSP_STOP_SET, PIANO_CDSP_STOP_SET) == 1);
    CHECK_EQ(qcom_smp2p_in_value(&theirs, seen), 1u << 0);
    // The DSP raises stop-ack without clearing ready.
    CHECK_EQ(qcom_smp2p_update(&theirs, slave_entry, 1u << 3, 1u << 3), 1);
    (void)qcom_smp2p_service(&mine, "slave-kernel", &value, &changed);
    CHECK_EQ(changed & value, PIANO_CDSP_STOP_WAIT);
    // The stop is taken back after the shutdowns (the item returns to its cleared state).
    CHECK(qcom_smp2p_update(&mine, entry, PIANO_CDSP_STOP_SET, 0) == 1);
    CHECK_EQ(qcom_smp2p_in_value(&theirs, seen), 0);
}

// One bounded bring-up retry after a full tear-down (condition 5d): the pure state pinned here. The weak old-behaviour
// fallbacks let this test run against a Plan.c without the retry gate yet (failure shape first); Plan.c's strong symbols win.
extern "C" __attribute__((weak)) void piano_cdsp_retry_init(PianoCdspRetryState *s)
{
    if (s) *s = (PianoCdspRetryState){};
}
extern "C" __attribute__((weak)) int piano_cdsp_retry_after_teardown(PianoCdspRetryState *, int, int, int, int)
{
    return 0;
}
static void retry_gate()
{
    PianoCdspRetryState s;
    piano_cdsp_retry_init(&s);
    CHECK_EQ(s.retries, 0);
    CHECK_EQ(s.failures, 0);
    // First failure after a full tear-down, no stop: retry once, counted, first reason kept.
    CHECK_EQ(piano_cdsp_retry_after_teardown(&s, 1, 0, -15, -5), 1);
    CHECK_EQ(s.retries, 1);
    CHECK_EQ(s.failures, 1);
    CHECK_EQ(s.first_stage, -15);
    CHECK_EQ(s.first_error, -5);
    CHECK_EQ(s.last_stage, -15);
    CHECK_EQ(s.last_error, -5);
    // The retry fails too: park as today, once only, both reasons kept.
    CHECK_EQ(piano_cdsp_retry_after_teardown(&s, 1, 0, -19, -5), 0);
    CHECK_EQ(s.retries, 1);
    CHECK_EQ(s.failures, 2);
    CHECK_EQ(s.first_stage, -15);
    CHECK_EQ(s.first_error, -5);
    CHECK_EQ(s.last_stage, -19);
    CHECK_EQ(s.last_error, -5);
    // No third attempt ever.
    CHECK_EQ(piano_cdsp_retry_after_teardown(&s, 1, 0, -14, -5), 0);
    CHECK_EQ(s.retries, 1);
    CHECK_EQ(s.failures, 3);
    // Incomplete tear-down: no retry, parks with the first reason recorded.
    piano_cdsp_retry_init(&s);
    CHECK_EQ(piano_cdsp_retry_after_teardown(&s, 0, 0, -15, -5), 0);
    CHECK_EQ(s.retries, 0);
    CHECK_EQ(s.failures, 1);
    CHECK_EQ(s.first_stage, -15);
    CHECK_EQ(s.first_error, -5);
    // A stop requested: no retry.
    piano_cdsp_retry_init(&s);
    CHECK_EQ(piano_cdsp_retry_after_teardown(&s, 1, 1, -15, -5), 0);
    CHECK_EQ(s.retries, 0);
    CHECK_EQ(s.first_stage, -15);
    CHECK_EQ(s.first_error, -5);
    // NULL state is refused, not dereferenced.
    CHECK_EQ(piano_cdsp_retry_after_teardown(nullptr, 1, 0, -15, -5), 0);
    piano_cdsp_retry_init(nullptr);
}

// F1: the stall line's GIC snapshot against a fake device: every access is recorded and checked (32-bit reads
// 4-aligned, 64-bit reads 8-aligned, inside GICD 0x10000 or the calling CPU's 0x40000 GICR frame, mapped windows only).
struct GicFake {
    unsigned cpu = 0;
    bool have_gicd = true, have_gicr = true;
    unsigned gicd_reads = 0, gicr_reads = 0, reads64 = 0;
    std::map<unsigned long long, uint32_t> w32;
    std::map<unsigned long long, uint64_t> w64;
    static unsigned long long key(int win, uint32_t off) { return (win == PIANO_CDSP_GIC_GICR ? 1ull << 40 : 0) | off; }
    void set32(int win, uint32_t off, uint32_t v) { w32[key(win, off)] = v; }
    void set64(int win, uint32_t off, uint64_t v) { w64[key(win, off)] = v; }
    uint32_t get32(int win, uint32_t off) const { const auto it = w32.find(key(win, off)); return it == w32.end() ? 0 : it->second; }
    uint64_t get64(int win, uint32_t off) const { const auto it = w64.find(key(win, off)); return it == w64.end() ? 0 : it->second; }
};
static uint32_t gicFakeRead32(void *c, int win, uint32_t off)
{
    GicFake &f = *static_cast<GicFake *>(c);
    CHECK((off & 3u) == 0);
    if (win == PIANO_CDSP_GIC_GICD) {
        CHECK(f.have_gicd);
        CHECK(off <= PIANO_CDSP_GIC_GICD_BYTES - 4);
        f.gicd_reads++;
    } else {
        CHECK(win == PIANO_CDSP_GIC_GICR);
        CHECK(f.have_gicr && f.cpu < PIANO_CDSP_GIC_CPUS);
        const uint32_t base = f.cpu * (uint32_t)PIANO_CDSP_GIC_GICR_BYTES;
        CHECK(off >= base && off <= base + PIANO_CDSP_GIC_GICR_BYTES - 4);
        f.gicr_reads++;
    }
    return f.get32(win, off);
}
static uint64_t gicFakeRead64(void *c, int win, uint32_t off)
{
    GicFake &f = *static_cast<GicFake *>(c);
    CHECK((off & 7u) == 0);
    CHECK(win == PIANO_CDSP_GIC_GICD && f.have_gicd);
    CHECK(off <= PIANO_CDSP_GIC_GICD_BYTES - 8);
    f.reads64++;
    return f.get64(win, off);
}
static size_t gicLine(char *buf, size_t size, unsigned cpu, uint64_t hppir1, const PianoCdspGicSnapshot &s)
{
    const PianoCdspGicLine line = {cpu, 0x3c0, 0xff, hppir1, 1, 2, 0xabc, 20, 20};
    return piano_cdsp_gic_format(buf, size, &line, &s);
}
/* Failure-shape seam: the unchanged Plan.c has no baseline formatter; its strong definition replaces this one. */
extern "C" __attribute__((weak)) size_t piano_cdsp_gic_baseline_format(char *buf, size_t size,
                                                                       const PianoCdspGicLine *, const PianoCdspGicSnapshot *)
{
    if (!buf || !size) return 0;
    return (size_t)snprintf(buf, size, "smc: gic baseline unavailable");
}
static size_t gicBaseline(char *buf, size_t size, const PianoCdspGicSnapshot &s)
{
    const PianoCdspGicLine line = {s.cpu, 0, 0xff, 1023, 0, 0, 0, 0, 0};
    return piano_cdsp_gic_baseline_format(buf, size, &line, &s);
}
static void gic_snapshot()
{
    char buf[PIANO_CDSP_GIC_REPORT_MAX];
    // 1. Nothing pending: the field names are kept, the GICR frame of CPU 0 is read (3 words), GICD words 1..31 are read.
    {
        GicFake f;
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        CHECK(s.gicd_ok && s.gicr_ok && s.pending == 0 && s.listed == 0 && s.top_word == 0);
        CHECK_EQ(f.gicr_reads, 3);
        CHECK_EQ(f.gicd_reads, 65);
        CHECK_EQ(f.reads64, 1);
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "smc: stall 1/") == buf);
        CHECK(strstr(buf, "resumes=1") != nullptr && strstr(buf, "calls=2") != nullptr && strstr(buf, "session=0xabc") != nullptr);
        CHECK(strstr(buf, "min_us=20") != nullptr && strstr(buf, "max_us=20") != nullptr);
        CHECK(strstr(buf, "cpu=0") != nullptr && strstr(buf, "daif=0x3c0") != nullptr && strstr(buf, "I=1") != nullptr);
        CHECK(strstr(buf, "ICC_PMR_EL1=0xff") != nullptr && strstr(buf, "ICC_HPPIR1_EL1=1023") != nullptr && strstr(buf, "top=1023") != nullptr);
        CHECK(strstr(buf, "GICR_ISPENDR0=0") != nullptr && strstr(buf, "GICR_ISACTIVER0=0") != nullptr && strstr(buf, "GICR_ISENABLER0=0") != nullptr);
        CHECK(strstr(buf, "GICD_ISPENDR=0") != nullptr && strstr(buf, "GICD_ISACTIVER=0") != nullptr && strstr(buf, "pending=0[]") != nullptr);
        CHECK(strstr(buf, "(id[e=GICD_ISENABLER a=active g=group p=priority r=GICD_IROUTER])") != nullptr);
        CHECK(strstr(buf, "unmapped") == nullptr && strstr(buf, "more)") == nullptr);
        CHECK(strstr(buf, "wq994=[e0 a0 p0 g0 p00 r0]") != nullptr);
    }
    // 2. One pending SPI for each id & 3 value (1016..1019): the aligned priority word is read and the right byte is
    //    reported for each; the listed fields are there; a valid highest pending interrupt is passed through as top.
    {
        GicFake f;
        f.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4 * 31, 0x0f000000u);   // GICD_ISPENDR word 31: INTID 1016..1019
        f.set32(PIANO_CDSP_GIC_GICD, 0x100 + 4 * 31, 0x0f000000u);   // GICD_ISENABLER
        f.set32(PIANO_CDSP_GIC_GICD, 0x080 + 4 * 31, 0x05000000u);   // GICD_IGROUPR (1016 and 1018)
        f.set32(PIANO_CDSP_GIC_GICD, 0x400 + 1016, 0x44332211u);     // GICD_IPRIORITYR bytes for 1016..1019
        for (unsigned id = 1016; id <= 1019; ++id) f.set64(PIANO_CDSP_GIC_GICD, 0x6000 + 8 * id, 0x1234);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        CHECK(s.pending == 4 && s.listed == 4);
        const uint32_t pri[4] = {0x11, 0x22, 0x33, 0x44}, grp[4] = {1, 0, 1, 0};
        for (unsigned i = 0; i < 4 && i < s.listed; ++i) {
            CHECK_EQ(s.first[i].id, 1016 + i);
            CHECK_EQ(s.first[i].pri, pri[i]);
            CHECK_EQ(s.first[i].grp, grp[i]);
            CHECK_EQ(s.first[i].en, 1);
            CHECK_EQ(s.first[i].act, 0);
            CHECK_EQ(s.first[i].router, 0x1234);
        }
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "pending=4[1016[e1 a0 g1 p11 r1234]") != nullptr);
        CHECK(strstr(buf, "1017[e1 a0 g0 p22 r1234]") != nullptr && strstr(buf, "1018[e1 a0 g1 p33 r1234]") != nullptr);
        CHECK(strstr(buf, "1019[e1 a0 g0 p44 r1234]") != nullptr && strstr(buf, "more)") == nullptr);
        CHECK(strstr(buf, "(id[e=GICD_ISENABLER") != nullptr);
        gicLine(buf, sizeof buf, 0, 45, s);
        CHECK(strstr(buf, "top=45") != nullptr);
    }
    // 3. INTID 1019 and bits above it in word 31: 1020..1023 are ignored (count, list, top = 1019); bits above only = none.
    {
        GicFake f;
        f.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4 * 31, 0xf8000000u);
        f.set32(PIANO_CDSP_GIC_GICD, 0x100 + 4 * 31, 0x08000000u);
        f.set32(PIANO_CDSP_GIC_GICD, 0x400 + 1016, 0xaa000000u);
        f.set64(PIANO_CDSP_GIC_GICD, 0x6000 + 8 * 1019, 0x77);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        CHECK(s.pending == 1 && s.listed == 1 && s.first[0].id == 1019 && s.first[0].pri == 0xaa && s.first[0].router == 0x77);
        CHECK(s.top_word == 0x08000000u && s.top_word_at == 31);
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "top=1019") != nullptr && strstr(buf, "GICD_ISPENDR=w31=f8000000") != nullptr);
        CHECK(strstr(buf, "1019[e1 a0 g0 paa r77]") != nullptr && strstr(buf, "1020[") == nullptr);
        GicFake g;
        g.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4 * 31, 0xf0000000u);
        PianoCdspGicSnapshot t{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &g, 0, 1, 1, &t);
        CHECK(t.pending == 0 && t.listed == 0 && t.top_word == 0);
        gicLine(buf, sizeof buf, 0, 1023, t);
        CHECK(strstr(buf, "top=1023") != nullptr && strstr(buf, "pending=0[]") != nullptr);
    }
    // 4. More than four pending: four are listed, the pending count is all six, and "+more" marks the rest.
    {
        GicFake f;
        f.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4, 0x3fu);   // GICD_ISPENDR word 1: INTID 32..37
        f.set32(PIANO_CDSP_GIC_GICD, 0x100 + 4, 0x3fu);
        f.set32(PIANO_CDSP_GIC_GICD, 0x400 + 32, 0x44332211u);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        CHECK(s.pending == 6 && s.listed == 4 && s.first[0].id == 32 && s.first[3].id == 35);
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "pending=6[32[e1 a0 g0 p11 r0]") != nullptr && strstr(buf, "35[e1 a0 g0 p44 r0]") != nullptr);
        CHECK(strstr(buf, "(+2 more)") != nullptr);
        CHECK(strstr(buf, "(id[e=GICD_ISENABLER a=active g=group p=priority r=GICD_IROUTER])") != nullptr);
    }
    // 5. 31 words all ones: 988 pending SPIs (30*32 + 28), the text buffers never overflow and the line is terminated
    //    and inside its buffer, also when the caller's buffer is small.
    {
        GicFake f;
        for (unsigned w = 1; w <= 31; ++w) {
            f.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4 * w, 0xffffffffu);
            f.set32(PIANO_CDSP_GIC_GICD, 0x300 + 4 * w, 0xffffffffu);
            f.set32(PIANO_CDSP_GIC_GICD, 0x100 + 4 * w, 0xffffffffu);
            f.set32(PIANO_CDSP_GIC_GICD, 0x080 + 4 * w, 0xffffffffu);
            f.set32(PIANO_CDSP_GIC_GICD, 0x400 + 4 * w, 0xffffffffu);
        }
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        CHECK(s.pending == 30u * 32u + 28u && s.listed == 4 && s.top_word == 0x0fffffffu);
        const PianoCdspGicLine ln = {0, 0, 0, 1023, 1, 2, 0, 0, 0};
        memset(buf, 0xaa, sizeof buf);
        const size_t n = piano_cdsp_gic_format(buf, sizeof buf, &ln, &s);
        CHECK(n < sizeof buf && memchr(buf, 0, sizeof buf) != nullptr && strlen(buf) < sizeof buf);
        CHECK(strstr(buf, "GICD_ISPENDR=w1=ffffffff,") != nullptr && strstr(buf, "w2=ffffffff,") != nullptr);
        CHECK(strstr(buf, "pending=988[") != nullptr && strstr(buf, "(+984 more)") != nullptr);
        char small[72];
        memset(small, 0xaa, sizeof small);
        (void)piano_cdsp_gic_format(small, 64, &ln, &s);
        CHECK(memchr(small, 0, 64) != nullptr && strlen(small) < 64);
        for (unsigned i = 64; i < sizeof small; ++i) CHECK((unsigned char)small[i] == 0xaa);
        char tiny[16];
        memset(tiny, 0xaa, sizeof tiny);
        (void)piano_cdsp_gic_format(tiny, 8, &ln, &s);
        CHECK(tiny[7] == 0);
        for (unsigned i = 8; i < sizeof tiny; ++i) CHECK((unsigned char)tiny[i] == 0xaa);
        char one[4] = {(char)0xaa, (char)0xaa, (char)0xaa, (char)0xaa};
        (void)piano_cdsp_gic_format(one, 1, &ln, &s);
        CHECK(one[0] == 0 && (unsigned char)one[1] == 0xaa && (unsigned char)one[2] == 0xaa && (unsigned char)one[3] == 0xaa);
    }
    // 6. CPU 7: its own GICR frame (7 * 0x40000) is read; top falls back to the highest pending PPI/SGI in it.
    {
        GicFake f;
        f.cpu = 7;
        const uint32_t base = 7u * (uint32_t)PIANO_CDSP_GIC_GICR_BYTES;
        f.set32(PIANO_CDSP_GIC_GICR, base + 0x10200, 0x80000000u);
        f.set32(PIANO_CDSP_GIC_GICR, base + 0x10300, 0x40000000u);
        f.set32(PIANO_CDSP_GIC_GICR, base + 0x10100, 0x80000000u);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 7, 1, 1, &s);
        CHECK(s.gicr_ok && s.gicr_pend == 0x80000000u && s.gicr_act == 0x40000000u && s.gicr_en == 0x80000000u);
        CHECK_EQ(f.gicr_reads, 3);
        gicLine(buf, sizeof buf, 7, 1023, s);
        CHECK(strstr(buf, "cpu=7") != nullptr && strstr(buf, "top=31") != nullptr);
        CHECK(strstr(buf, "GICR_ISPENDR0=0x80000000") != nullptr && strstr(buf, "GICR_ISACTIVER0=0x40000000") != nullptr);
        CHECK(strstr(buf, "GICR_ISENABLER0=0x80000000") != nullptr);
        CHECK(strstr(buf, "gicr=unmapped") == nullptr);
    }
    // 7. CPU 8: no GICR read at all (8 frames), GICR reported as unmapped.
    {
        GicFake f;
        f.cpu = 8;
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 8, 1, 1, &s);
        CHECK(!s.gicr_ok && f.gicr_reads == 0 && s.gicr_pend == 0 && s.gicr_act == 0 && s.gicr_en == 0);
        gicLine(buf, sizeof buf, 8, 1023, s);
        CHECK(strstr(buf, "GICR_ISPENDR0=0") != nullptr && strstr(buf, "gicr=unmapped") != nullptr);
    }
    // 8. GICD unmapped: no distributor read; the rest of the line is still printed.
    {
        GicFake f;
        f.have_gicd = false;
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 0, 1, &s);
        CHECK(!s.gicd_ok && f.gicd_reads == 0 && f.reads64 == 0 && f.gicr_reads == 3 && s.pending == 0);
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "GICD_ISPENDR=unmapped") != nullptr && strstr(buf, "GICD_ISACTIVER=unmapped") != nullptr);
        CHECK(strstr(buf, "pending=0[]") != nullptr);
    }
    // 9. GICR unmapped: no redistributor read; GICR fields zero and " gicr=unmapped".
    {
        GicFake f;
        f.have_gicr = false;
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 0, &s);
        CHECK(!s.gicr_ok && f.gicr_reads == 0 && f.gicd_reads == 65);
        gicLine(buf, sizeof buf, 0, 1023, s);
        CHECK(strstr(buf, "GICR_ISPENDR0=0") != nullptr && strstr(buf, "GICR_ISACTIVER0=0") != nullptr);
        CHECK(strstr(buf, "GICR_ISENABLER0=0") != nullptr && strstr(buf, "gicr=unmapped") != nullptr);
    }
}

static void gic_baseline()
{
    char buf[PIANO_CDSP_GIC_REPORT_MAX];
    constexpr unsigned id = PIANO_CDSP_GIC_WAITQ_INTID, word = id / 32, bit = 1u << (id % 32);
    static_assert(id == 994 && word == 31 && bit == 4);  // repository constant: SPI 962 + 32 = INTID 994
    const uint32_t pend = 0x200 + 4 * word, active = 0x300 + 4 * word, enable = 0x100 + 4 * word;
    const uint32_t group = 0x080 + 4 * word, priority = 0x400 + (id & ~3u), router = 0x6000 + 8 * id;

    // Enabled, not pending: the wq state is present even though the generic pending list is empty.
    {
        GicFake f;
        f.set32(PIANO_CDSP_GIC_GICD, enable, bit);
        f.set32(PIANO_CDSP_GIC_GICD, priority, 0x00800000u);  // byte 2, INTID 994
        f.set64(PIANO_CDSP_GIC_GICD, router, 0x1234);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        const size_t n = gicBaseline(buf, sizeof buf, s);
        CHECK(n < sizeof buf && strstr(buf, "smc: gic baseline 1/") == buf);
        CHECK(strstr(buf, "cpu=0") != nullptr && strstr(buf, "daif=0") != nullptr && strstr(buf, "I=0") != nullptr);
        CHECK(strstr(buf, "ICC_PMR_EL1=0xff") != nullptr && strstr(buf, "ICC_HPPIR1_EL1=1023") != nullptr && strstr(buf, "top=1023") != nullptr);
        CHECK(strstr(buf, "GICR_ISPENDR0=0") != nullptr && strstr(buf, "GICR_ISACTIVER0=0") != nullptr && strstr(buf, "GICR_ISENABLER0=0") != nullptr);
        CHECK(strstr(buf, "GICD_ISPENDR=0") != nullptr && strstr(buf, "GICD_ISACTIVER=0") != nullptr && strstr(buf, "pending=0[]") != nullptr);
        CHECK(strstr(buf, "wq994=[e1 a0 p0 g0 p80 r1234]") != nullptr);
        CHECK(strstr(buf, "resumes=") == nullptr && strstr(buf, "calls=") == nullptr && strstr(buf, "session=") == nullptr);
        CHECK(strstr(buf, "min_us=") == nullptr && strstr(buf, "max_us=") == nullptr && strstr(buf, "unmapped") == nullptr);
        CHECK_EQ(s.wq.en, 1); CHECK_EQ(s.wq.act, 0); CHECK_EQ(s.wq.grp, 0); CHECK_EQ(s.wq.pri, 0x80);
        CHECK_EQ(f.gicd_reads, 65); CHECK_EQ(f.reads64, 1);
    }
    // Enabled, pending and active, Group1: it appears both in pending=1[...] and in the unconditional wq field.
    {
        GicFake f;
        f.cpu = 3;
        f.set32(PIANO_CDSP_GIC_GICD, pend, bit);
        f.set32(PIANO_CDSP_GIC_GICD, active, bit);
        f.set32(PIANO_CDSP_GIC_GICD, enable, bit);
        f.set32(PIANO_CDSP_GIC_GICD, group, bit);
        f.set32(PIANO_CDSP_GIC_GICD, priority, 0x00400000u);
        f.set64(PIANO_CDSP_GIC_GICD, router, 0xabcdef);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 3, 1, 1, &s);
        gicBaseline(buf, sizeof buf, s);
        CHECK(strstr(buf, "smc: gic baseline 1/") == buf && strstr(buf, "cpu=3") != nullptr);
        CHECK(strstr(buf, "GICD_ISPENDR=w31=00000004") != nullptr && strstr(buf, "GICD_ISACTIVER=w31=00000004") != nullptr);
        CHECK(strstr(buf, "pending=1[994[e1 a1 g1 p40 rabcdef]") != nullptr);
        CHECK(strstr(buf, "wq994=[e1 a1 p1 g1 p40 rabcdef]") != nullptr && strstr(buf, "top=994") != nullptr);
        CHECK(s.wq.id == id && s.wq.en == 1 && s.wq.act == 1 && s.wq.grp == 1 && s.wq.pri == 0x40);
    }
    // Disabled: all three state bits are zero, but priority and routing still identify the line.
    {
        GicFake f;
        f.set32(PIANO_CDSP_GIC_GICD, priority, 0x00a00000u);
        f.set64(PIANO_CDSP_GIC_GICD, router, 0x55);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        gicBaseline(buf, sizeof buf, s);
        CHECK(strstr(buf, "wq994=[e0 a0 p0 g0 pa0 r55]") != nullptr);
    }
    // Every pending word set: formatting remains terminated and wholly inside its caller's buffer.
    {
        GicFake f;
        for (unsigned w = 1; w <= 31; ++w) f.set32(PIANO_CDSP_GIC_GICD, 0x200 + 4 * w, 0xffffffffu);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 1, &s);
        memset(buf, 0xaa, sizeof buf);
        const size_t n = gicBaseline(buf, sizeof buf, s);
        CHECK(n < sizeof buf && memchr(buf, 0, sizeof buf) != nullptr && strlen(buf) < sizeof buf);
        CHECK(strstr(buf, "GICD_ISPENDR=w1=ffffffff,") != nullptr && strstr(buf, "w2=ffffffff,") != nullptr);
        CHECK(strstr(buf, "pending=988[") != nullptr && strstr(buf, "(+984 more)") != nullptr);
    }
    // Either mapping may fail independently; the other half and the wq/unmapped diagnosis are still printed.
    {
        GicFake f;
        f.have_gicd = false;
        f.set32(PIANO_CDSP_GIC_GICR, 0x10200, 1);
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 0, 1, &s);
        gicBaseline(buf, sizeof buf, s);
        CHECK(strstr(buf, "GICR_ISPENDR0=0x1") != nullptr && strstr(buf, "gicr=unmapped") == nullptr);
        CHECK(strstr(buf, "GICD_ISPENDR=unmapped") != nullptr && strstr(buf, "GICD_ISACTIVER=unmapped") != nullptr);
        CHECK(strstr(buf, "pending=0[]") != nullptr);
        CHECK(strstr(buf, "wq994=unmapped") != nullptr && f.gicd_reads == 0 && f.reads64 == 0 && f.gicr_reads == 3);
    }
    {
        GicFake f;
        f.have_gicr = false;
        PianoCdspGicSnapshot s{};
        piano_cdsp_gic_snapshot(gicFakeRead32, gicFakeRead64, &f, 0, 1, 0, &s);
        gicBaseline(buf, sizeof buf, s);
        CHECK(strstr(buf, "GICD_ISPENDR=0") != nullptr && strstr(buf, "GICD_ISACTIVER=0") != nullptr);
        CHECK(strstr(buf, "wq994=[") != nullptr);
        CHECK(strstr(buf, "gicr=unmapped") != nullptr && f.gicr_reads == 0 && f.gicd_reads == 65);
    }
}

static size_t occurrences(const char *hay, const char *needle)
{
    size_t n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != nullptr; p += strlen(needle)) ++n;
    return n;
}

/* Every line of a GIC report: the shared prefix, a sequential P/N part tag, and at most 200 printed bytes once the
 * kext's "PianoCdsp: " prefix and the newline are added. Returns the number of lines. */
static void check_gic_lines(const char *buf, const char *base, unsigned *lines)
{
    unsigned count = 0, total = 0;
    const char *p = buf;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') ++e;
        const size_t len = (size_t)(e - p);
        CHECK(len > 0 && len <= PIANO_CDSP_GIC_LINE_MAX);
        CHECK(strlen("PianoCdsp: ") + len + 1 <= PIANO_CDSP_GIC_CONSOLE_LINE_MAX);
        char line[1024];
        CHECK(len < sizeof line);
        const size_t copy = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, p, copy);
        line[copy] = 0;
        char head[64];
        snprintf(head, sizeof head, "smc: %s ", base);
        const size_t hl = strlen(head);
        CHECK(strncmp(line, head, hl) == 0);
        unsigned part = 0, parts = 0;
        CHECK(line[hl] && sscanf(line + hl, "%u/%u: ", &part, &parts) == 2);
        if (!count) total = parts;
        CHECK(parts == total);
        ++count;
        CHECK(part == count && part <= total);
        p = *e ? e + 1 : e;
    }
    CHECK(count > 0 && count == total);
    CHECK(buf[0] && buf[strlen(buf) - 1] != '\n');
    *lines = count;
}

/* Worst case: every printed field at its maximum width, the longest pending list (all 31 GICD words and all four
 * detailed INTIDs), and more pending SPIs than listed. Every line stays within 200 printed bytes, every field appears,
 * the wq state leads and the pending list continues on further lines with an explicit (+N more). */
static void gic_worst_case()
{
    const PianoCdspGicLine line = {0xffffffffu, ~0ull, ~0ull, ~0ull, 0xffffffffu, 0xffffffffu, ~0ull, 0xffffffffu,
                                   0xffffffffu};
    PianoCdspGicSnapshot s{};
    s.cpu = 0xffffffffu;
    s.gicd_ok = 1;
    s.gicr_ok = 1;
    s.gicr_pend = s.gicr_act = s.gicr_en = 0xffffffffu;
    for (unsigned w = 0; w < 31; ++w) s.pend[w] = s.act[w] = 0xffffffffu;
    s.pending = 0xffffffffu;
    s.listed = 4;
    for (unsigned i = 0; i < 4; ++i)
        s.first[i] = (PianoCdspGicPending){0xffffffffu - 3 + i, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
                                           ~0ull, 0xffffffffu};
    s.top_word = 0x0fffffffu;
    s.top_word_at = 31;
    s.wq = (PianoCdspGicPending){0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, ~0ull, 0xffffffffu};
    char buf[PIANO_CDSP_GIC_REPORT_MAX];
    for (int baseline = 0; baseline <= 1; ++baseline) {
        memset(buf, 0xaa, sizeof buf);
        const size_t n = baseline ? piano_cdsp_gic_baseline_format(buf, sizeof buf, &line, &s)
                                  : piano_cdsp_gic_format(buf, sizeof buf, &line, &s);
        CHECK(n < sizeof buf && strlen(buf) == n && buf[n] == 0);
        unsigned lines = 0;
        check_gic_lines(buf, baseline ? "gic baseline" : "stall", &lines);
        CHECK(lines >= 5);  // the long pending words and details continue on further lines
        CHECK(strstr(buf, "wq4294967295=[e4294967295 a4294967295 p4294967295 g4294967295 pffffffff rffffffffffffffff]") != nullptr);
        CHECK(strstr(buf, "cpu=4294967295") != nullptr && strstr(buf, "daif=0xffffffffffffffff") != nullptr);
        CHECK(strstr(buf, "I=1") != nullptr && strstr(buf, "ICC_PMR_EL1=0xffffffffffffffff") != nullptr);
        CHECK(strstr(buf, "ICC_HPPIR1_EL1=16777215") != nullptr && strstr(buf, "top=31") != nullptr);
        CHECK(strstr(buf, "GICR_ISPENDR0=0xffffffff") != nullptr && strstr(buf, "GICR_ISACTIVER0=0xffffffff") != nullptr);
        CHECK(strstr(buf, "GICR_ISENABLER0=0xffffffff") != nullptr && strstr(buf, "gicr=unmapped") == nullptr);
        CHECK(strstr(buf, "GICD_ISPENDR=w1=ffffffff,") != nullptr && strstr(buf, "GICD_ISACTIVER=w1=ffffffff,") != nullptr);
        for (unsigned w = 1; w <= 31; ++w) {
            char tok[32];
            snprintf(tok, sizeof tok, w < 31 ? "w%u=ffffffff," : "w%u=ffffffff", w);
            CHECK_EQ(occurrences(buf, tok), 2);  // both pending and active word lists
        }
        CHECK(strstr(buf, "pending=4294967295[") != nullptr && strstr(buf, "(+4294967291 more)") != nullptr);
        CHECK(strstr(buf, "(id[e=GICD_ISENABLER a=active g=group p=priority r=GICD_IROUTER])") != nullptr);
        for (unsigned i = 0; i < 4; ++i) {
            char detail[128];
            snprintf(detail, sizeof detail, "%u[e4294967295 a4294967295 g4294967295 pffffffff rffffffffffffffff]",
                     0xffffffffu - 3 + i);
            CHECK(strstr(buf, detail) != nullptr);
        }
        if (baseline) {
            CHECK(strstr(buf, "resumes=") == nullptr && strstr(buf, "calls=") == nullptr && strstr(buf, "session=") == nullptr);
            CHECK(strstr(buf, "min_us=") == nullptr && strstr(buf, "max_us=") == nullptr);
        } else {
            CHECK(strstr(buf, "resumes=4294967295") != nullptr && strstr(buf, "calls=4294967295") != nullptr);
            CHECK(strstr(buf, "session=0xffffffffffffffff") != nullptr && strstr(buf, "min_us=4294967295") != nullptr);
            CHECK(strstr(buf, "max_us=4294967295") != nullptr);
        }
    }
}

// The active-session DDR bandwidth vote (Linux SM8750 CDSP interconnect: SH0 + MC0 peak + ACV, 45/48/55 C thermal latch).
static void ddr_vote()
{
    uint32_t unit = 0; uint16_t width = 0; uint8_t vcd = 0xff;
    const uint8_t aux[8] = {0x40, 0x42, 0x0f, 0x00, 0x10, 0x00, 0x02, 0x00};   // unit 1000000, width 16, vcd 2
    CHECK_EQ(piano_cdsp_bcm_aux(aux, sizeof aux, &unit, &width, &vcd), 0);
    CHECK_EQ(unit, 1000000u); CHECK_EQ(width, 16); CHECK_EQ(vcd, 2);
    CHECK_EQ(piano_cdsp_bcm_aux(aux, 7, &unit, &width, &vcd), -1);
    CHECK_EQ(piano_cdsp_bcm_aux(nullptr, 8, &unit, &width, &vcd), -1);
    CHECK_EQ(piano_cdsp_bcm_aux(aux, 8, nullptr, &width, &vcd), -1);
    // Linux bcm_aggregate's field: x = avg*width/(buswidth*channels)*1000/unit, y = peak*width/buswidth*1000/unit.
    CHECK_EQ(piano_cdsp_ddr_field(0, 4, 1000000, PIANO_CDSP_DDR_MC_BUSWIDTH), 0);
    CHECK_EQ(piano_cdsp_ddr_field(1, 4, 1000000, PIANO_CDSP_DDR_MC_BUSWIDTH), 1);
    CHECK_EQ(piano_cdsp_ddr_field(2136718, 16, 4800000, PIANO_CDSP_DDR_MC_BUSWIDTH), 1780);   // MC0 buswidth 4: 1780.59
    CHECK_EQ(piano_cdsp_ddr_field(2136718, 16, 4800000, PIANO_CDSP_DDR_SH_BUSWIDTH), 445);    // SH0 buswidth 16: 445.14
    CHECK_EQ(piano_cdsp_ddr_field(UINT32_MAX, 16, 1000000, PIANO_CDSP_DDR_SH_BUSWIDTH), 0x3fff);
    CHECK_EQ(piano_cdsp_ddr_field(UINT32_MAX, 4, 1000000, PIANO_CDSP_DDR_MC_BUSWIDTH), 0x3fff);
    CHECK_EQ(piano_cdsp_ddr_field(1000000, 0, 1000000, 4), 0);
    CHECK_EQ(piano_cdsp_ddr_field(1000000, 4, 0, 4), 0);
    // 45/48/55 C bands with hysteresis; an invalid reading holds the latch.
    int hot = 0;
    hot = piano_cdsp_ddr_hot(hot, 44000, 1); CHECK_EQ(hot, 0);
    hot = piano_cdsp_ddr_hot(hot, 45000, 1); CHECK_EQ(hot, 0);
    hot = piano_cdsp_ddr_hot(hot, 47999, 1); CHECK_EQ(hot, 0);
    hot = piano_cdsp_ddr_hot(hot, 48000, 1); CHECK_EQ(hot, 1);
    hot = piano_cdsp_ddr_hot(hot, 45000, 1); CHECK_EQ(hot, 1);
    hot = piano_cdsp_ddr_hot(hot, 44999, 1); CHECK_EQ(hot, 0);
    hot = piano_cdsp_ddr_hot(hot, 55000, 1); CHECK_EQ(hot, 1);
    hot = piano_cdsp_ddr_hot(hot, -32768, 0); CHECK_EQ(hot, 1);
    hot = piano_cdsp_ddr_hot(hot, 20000, 1); CHECK_EQ(hot, 0);
    hot = piano_cdsp_ddr_hot(hot, 56000, 0); CHECK_EQ(hot, 0);
    // A missing sample blocks peak even with an unlatched thermal state.
    CHECK(!piano_cdsp_ddr_wanted(1, 0, 0, 0));
    CHECK(!piano_cdsp_ddr_wanted(0, 0, 0, 1));
    CHECK(piano_cdsp_ddr_wanted(1, 0, 0, 1));
    CHECK(piano_cdsp_ddr_wanted(3, 0, 0, 1));
    CHECK(!piano_cdsp_ddr_wanted(1, 1, 0, 1));
    CHECK(!piano_cdsp_ddr_wanted(1, 0, 1, 1));
    CHECK_EQ(piano_cdsp_ddr_wanted(1, 0, 0, 1), 1);

    PianoCdspDdrBcms b = {0x50008, 0x50004, 0x50000, 1000000, 1000000, 0, 0, 0, 16, 4, 1};
    PianoCdspDdrWords w = {};
    // Equal VCDs keep stable {SH0, MC0, ACV} order and commit the last (ACV).
    CHECK_EQ(piano_cdsp_ddr_active_words(&b, &w), 0);
    CHECK_EQ(w.count, 3); CHECK_EQ(w.wait_mask, 4);
    CHECK_EQ(w.cmd[0].addr, 0x50008); CHECK_EQ(w.cmd[0].data, 0x20003fffu);
    CHECK_EQ(w.cmd[1].addr, 0x50004); CHECK_EQ(w.cmd[1].data, 0x20003fffu);
    CHECK_EQ(w.cmd[2].addr, 0x50000); CHECK_EQ(w.cmd[2].data, 0x60000001u);
    // SM8750 silicon VCDs: MC0 (vcd 0), ACV (vcd 0, commits VCD 0), SH0 (vcd 3, commits VCD 3).
    PianoCdspDdrBcms sm8750 = b; sm8750.sh0_vcd = 3; sm8750.mc0_vcd = 0; sm8750.acv_vcd = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&sm8750, &w), 0);
    CHECK_EQ(w.count, 3); CHECK_EQ(w.wait_mask, 6);
    CHECK_EQ(w.cmd[0].addr, 0x50004); CHECK_EQ(w.cmd[0].data, 0x20003fffu);
    CHECK_EQ(w.cmd[1].addr, 0x50000); CHECK_EQ(w.cmd[1].data, 0x60000001u);
    CHECK_EQ(w.cmd[2].addr, 0x50008); CHECK_EQ(w.cmd[2].data, 0x60003fffu);
    // Three distinct VCDs: ACV (vcd 1) -> MC0 (vcd 2) -> SH0 (vcd 3), each commits its own VCD.
    PianoCdspDdrBcms ordered = b; ordered.sh0_vcd = 3; ordered.mc0_vcd = 2; ordered.acv_vcd = 1;
    CHECK_EQ(piano_cdsp_ddr_active_words(&ordered, &w), 0);
    CHECK_EQ(w.cmd[0].addr, 0x50000); CHECK_EQ(w.cmd[0].data, 0x60000001u);
    CHECK_EQ(w.cmd[1].addr, 0x50004); CHECK_EQ(w.cmd[1].data, 0x60003fffu);
    CHECK_EQ(w.cmd[2].addr, 0x50008); CHECK_EQ(w.cmd[2].data, 0x60003fffu);
    CHECK_EQ(w.wait_mask, 7);
    // Bad BCM records.
    PianoCdspDdrBcms bad = b; bad.valid = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.sh0_addr = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.mc0_addr = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.acv_addr = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.sh0_addr = bad.mc0_addr;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.sh0_width = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.sh0_unit = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.mc0_width = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    bad = b; bad.mc0_unit = 0;
    CHECK_EQ(piano_cdsp_ddr_active_words(&bad, &w), -1);
    CHECK_EQ(piano_cdsp_ddr_active_words(nullptr, &w), -1);

    // Open/close/idle/suspend symmetry, retries after a failed send, heat drop and cool recovery.
    int installed = 0;
    CHECK_EQ(piano_cdsp_ddr_action(installed, 0, 0, 0, 1), (int)PIANO_CDSP_DDR_NOTHING);
    int action = piano_cdsp_ddr_action(installed, 1, 0, 0, 1);
    CHECK_EQ(action, (int)PIANO_CDSP_DDR_APPLY);
    installed = piano_cdsp_ddr_commit(installed, action, 0);          // a failed send is tried again
    CHECK_EQ(installed, (int)PIANO_CDSP_DDR_UNCERTAIN);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 1, 0, 0, 1), (int)PIANO_CDSP_DDR_APPLY);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 1, 0, 1, 1), (int)PIANO_CDSP_DDR_RELEASE);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 1, 1, 0, 1), (int)PIANO_CDSP_DDR_RELEASE);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 1, 0, 0, 0), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_APPLY, 1);
    CHECK_EQ(installed, 1);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 2, 0, 0, 1), (int)PIANO_CDSP_DDR_NOTHING);   // a second session: no re-vote
    CHECK_EQ(piano_cdsp_ddr_action(installed, 1, 0, 0, 1), (int)PIANO_CDSP_DDR_NOTHING);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 0, 0, 0, 1), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_RELEASE, 0);             // failed release retries
    CHECK_EQ(installed, (int)PIANO_CDSP_DDR_UNCERTAIN);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 0, 0, 0, 1), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_RELEASE, 1);
    CHECK_EQ(installed, 0);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 0, 0, 0, 1), (int)PIANO_CDSP_DDR_NOTHING);
    // Suspend releases with sessions still open; a later session applies again.
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_APPLY, 1);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 3, 1, 0, 1), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_RELEASE, 1);
    CHECK_EQ(installed, 0);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 3, 0, 0, 1), (int)PIANO_CDSP_DDR_APPLY);
    // Heat drops the vote and cooling brings it back.
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_APPLY, 1);
    hot = piano_cdsp_ddr_hot(0, 48500, 1);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 3, 0, hot, 1), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_RELEASE, 1);
    CHECK_EQ(installed, 0);
    hot = piano_cdsp_ddr_hot(hot, 44000, 1);
    CHECK_EQ(piano_cdsp_ddr_action(installed, 3, 0, hot, 1), (int)PIANO_CDSP_DDR_APPLY);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_APPLY, 1);
    // Suspend while hot and installed still releases.
    CHECK_EQ(piano_cdsp_ddr_action(installed, 3, 1, 1, 1), (int)PIANO_CDSP_DDR_RELEASE);
    installed = piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_RELEASE, 1);
    CHECK_EQ(installed, 0);
    CHECK_EQ(piano_cdsp_ddr_commit(installed, PIANO_CDSP_DDR_NOTHING, 1), 0);
}

static void gic_start_source()
{
    std::string path = __FILE__;
    const size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) path.resize(slash + 1);
    path += "../PianoCdsp.cpp";
    std::ifstream stream(path);
    const std::string src((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    CHECK(stream.good() || stream.eof());
    const size_t start = src.find("extern \"C\" void piano_cdsp_start(void)");
    const size_t gicd = src.find("mapWindow(gDiagGicd", start);
    const size_t gicr = src.find("mapWindow(gDiagGicr", gicd);
    const size_t baseline = src.find("scmGicLog(true, nullptr)", gicr);
    const size_t init = src.find("Sm8750ScmInit(&gScm", gicr);
    CHECK(start != std::string::npos && gicd > start && gicr > gicd && baseline > gicr && init > baseline);
    CHECK(baseline != std::string::npos && src.find("scmGicLog(true, nullptr)", baseline + 1) == std::string::npos);
    const size_t log = src.find("void scmLog("), ops = src.find("const Sm8750ScmOps", log);
    const size_t stall = src.find("scmGicLog(false, r)", log);
    CHECK(log != std::string::npos && stall > log && stall < ops);
    auto count = [&src](const char *needle) {
        size_t n = 0, at = 0;
        while ((at = src.find(needle, at)) != std::string::npos) { ++n; at += strlen(needle); }
        return n;
    };
    CHECK_EQ(count("piano_cdsp_gic_cpu("), 1);  // scmGicLog is the only kernel caller of the two-part walk
    CHECK_EQ(count("piano_cdsp_gic_dist("), 1);
}

// F5: the "DSP is running already" guard: only a first boot with a known READY bit refuses; a restart after a stop and
// the gated retry after a complete tear-down (stale READY) go.
static void already_running_guard()
{
    CHECK_EQ(piano_cdsp_already_running(1, -1), 0);                                        // first boot, bits unknown -> go
    CHECK_EQ(piano_cdsp_already_running(1, PIANO_CDSP_SLAVE_READY), 1);                    // first boot + READY -> refuse
    CHECK_EQ(piano_cdsp_already_running(1, PIANO_CDSP_SLAVE_READY | PIANO_CDSP_SLAVE_HANDOVER), 1);
    CHECK_EQ(piano_cdsp_already_running(1, 0), 0);                                         // first boot, not ready
    CHECK_EQ(piano_cdsp_already_running(1, PIANO_CDSP_SLAVE_FATAL), 0);
    CHECK_EQ(piano_cdsp_already_running(0, PIANO_CDSP_SLAVE_READY), 0);                    // restart after a stop -> go
    CHECK_EQ(piano_cdsp_already_running(0, PIANO_CDSP_SLAVE_READY), 0);                    // gated retry, stale READY -> go
    CHECK_EQ(piano_cdsp_already_running(0, -1), 0);
}

// A system sleep leaves only a CDSP up that is up, handed over and healthy; the run loop asks before it stops one.
static void sleeps_running()
{
    for (int i = 0; i < 16; ++i)
        CHECK_EQ(piano_cdsp_sleeps_running(i & 1, i & 2, i & 4, i & 8), i == 3);

    std::string path = __FILE__;
    path.resize(path.find_last_of('/') + 1);
    std::ifstream stream(path + "../PianoCdsp.cpp");
    const std::string src((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    const size_t loop = src.find("void runCdsp()"), ask = src.find("&& !sleepWithCdspUp()) break;", loop);
    CHECK(loop != std::string::npos && ask != std::string::npos && src.find("stopHandshake();", loop) > ask);
    // Inside: our votes go before kOff is acknowledged, and come back after kOn.
    const size_t body = src.find("bool sleepWithCdspUp()"), ddr = src.find("gDdr.pause(", body), off = src.find("voteBcm(false)", body),
                 hold = src.find("holdUntilRestart(", body), on = src.find("voteBcm(true)", body), read = src.find("service(kEvSend)", body);
    CHECK(body != std::string::npos && body < ddr && ddr < off && off < hold && hold < on && on < read && read < loop);
}

int main()
{
    gate();
    sleeps_running();
    doorbells();
    images_and_scm_words();
    global_sync();
    votes();
    glink_edge();
    smp2p_handshake();
    retry_gate();
    gic_snapshot();
    gic_baseline();
    gic_worst_case();
    gic_start_source();
    already_running_guard();
    ddr_vote();
    printf("PianoCdsp plan host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
