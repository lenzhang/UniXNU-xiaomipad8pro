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
#include <map>
#include <stdio.h>
#include <string.h>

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
    }, [](void *) -> uint64_t {return 0;}, [](void *, uint32_t) {}, nullptr, nullptr, nullptr, nullptr, nullptr};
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

int main()
{
    gate();
    doorbells();
    images_and_scm_words();
    global_sync();
    votes();
    glink_edge();
    smp2p_handshake();
    retry_gate();
    printf("PianoCdsp plan host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
