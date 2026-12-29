// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCdsp calls the same A830 transaction engine as PianoDpu. Exercise its MMIO
// stream against the Linux SM8750 v3 layout, PianoPower and PianoVideo.
#include "../PianoCdspPlan.h"
#include "../../PianoVideo/VideoRpmh.h"
#include "QcomRpmh.h"
#include "Sm8750Rpmh.h"
#include "PianoCdspDdr.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace {
constexpr uint32_t kId = 0x30800;
constexpr uint32_t kIrqEnable = 0xd00, kIrqStatus = 0xd04, kIrqClear = 0xd08;
constexpr uint32_t kTcsStride = 0x2a0, kCmdStride = 0x18;
constexpr uint32_t kWait = 0x20, kControl = 0x24, kStatus = 0x28, kEnable = 0x2c;
constexpr uint32_t kMsgId = 0x34, kAddr = 0x38, kData = 0x3c, kCmdStatus = 0x40, kResp = 0x44;
constexpr uint32_t kAmc = 1u << 16, kTrigger = 1u << 24;
constexpr uint32_t kMxc = 0x300a0, kCo0 = 0x5004c;
unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

struct Write {
    uint32_t reg, value;
    bool operator==(const Write &) const = default;
};

struct Rsc {
    std::array<uint32_t, 0x1600 / 4> regs = {};
    std::vector<Write> writes;
    std::vector<uint32_t> reads;
    const uint32_t slot, base, bit;
    bool completes = true, holdWrite = false;
    uint32_t failRead = 0, ddrWrites = 0, mc = 0, acv = 0;
    void completeLate() {
        holdWrite = false;
        word(base + kStatus) = 1;
        word(kIrqStatus) |= bit;
    }
    uint32_t cmdStatus = Sm8750RpmhCmdComplete, response = 0x60000001;

    explicit Rsc(unsigned selected)
        : slot(selected), base(kIrqEnable + selected * kTcsStride), bit(1u << selected)
    {
        word(0) = kId;
        word(0xc) = (3u << 12) | (16u << 27);
        word(kIrqEnable) = 0x80;  // another owner's enable must survive
        for (unsigned i = 0; i < 3; ++i)
            word(kIrqEnable + i * kTcsStride + kStatus) = i == slot;
    }

    uint32_t &word(uint32_t reg) {return regs.at(reg / 4);}
    bool read(uint32_t reg) const {return std::find(reads.begin(), reads.end(), reg) != reads.end();}

    Sm8750RpmhIo io() {
        return {this, [](void *ctx, uint32_t reg) {
            auto &m = *static_cast<Rsc *>(ctx);
            m.reads.push_back(reg);
            return m.word(reg);
        }, [](void *ctx, uint32_t reg, uint32_t value) {
            auto &m = *static_cast<Rsc *>(ctx);
            m.writes.push_back({reg, value});
            const uint32_t old = m.word(reg);
            if (reg == m.base + kAddr && value == m.failRead && m.word(m.base + kMsgId) == Sm8750RpmhMsgIdRead)
                return; // force a programming readback error
            m.word(reg) = value;
            if (reg == kIrqClear) m.word(kIrqStatus) &= ~value;
            if (reg != m.base + kControl || !(value & kTrigger) || (old & kTrigger)) return;

            CHECK(old == kAmc);
            CHECK(!(m.word(m.base + kWait) & ~m.word(m.base + kEnable)));
            if (m.word(m.base + kMsgId) == Sm8750RpmhMsgIdWrite && m.word(m.base + kAddr) == 0x50004) {
                ++m.ddrWrites;
                m.mc = m.word(m.base + kData);
                m.acv = m.word(m.base + kCmdStride + kData);
                if (m.holdWrite) {m.word(m.base + kStatus) = 0; return;}
            }
            m.word(m.base + kStatus) = m.completes ? 1 : 0;
            if (!m.completes) return;
            // Model a response arriving at trigger, before a later IRQ_ENABLE write.
            if (m.word(kIrqEnable) & m.bit) m.word(kIrqStatus) |= m.bit;
            for (unsigned i = 0; i < 2; ++i) {
                if (!(m.word(m.base + kEnable) & (1u << i))) continue;
                m.word(m.base + kCmdStatus + i * kCmdStride) = m.cmdStatus;
                m.word(m.base + kResp + i * kCmdStride) = m.response;
            }
        }, [](void *, uint32_t) {}};
    }

    std::vector<Write> cleanup(uint32_t originalIrq = 0x80) const {
        return {{base + kControl, kAmc}, {base + kControl, 0}, {base + kEnable, 0},
                {base + kWait, 0}, {kIrqClear, bit}, {kIrqEnable, originalIrq}};
    }
};

void crossCheckLayouts()
{
    const QcomRscLayout power = qcom_rsc_layout(kId);
    CHECK(Sm8750RpmhTcsBase == kIrqEnable);
    CHECK(Sm8750RpmhTcsStride == kTcsStride);
    CHECK(power.tcs_stride == kTcsStride && power.cmd_stride == kCmdStride);
    CHECK(kIrqEnable + power.irq_status == kIrqStatus);
    CHECK(kIrqEnable + power.irq_clear == kIrqClear);
    CHECK(power.wait_for_cmpl == kWait);
    CHECK(power.control == kControl);
    CHECK(power.status == kStatus);
    CHECK(power.cmd_enable == kEnable);
    CHECK(power.cmd_msgid == kMsgId);
    CHECK(power.cmd_addr == kAddr);
    CHECK(power.cmd_data == kData);
    CHECK(power.cmd_data + 4 == kCmdStatus);
    CHECK(power.cmd_data + 8 == kResp);
}

void votes(unsigned slot)
{
    Rsc mock(slot);
    const Sm8750RpmhIo io = mock.io();
    Sm8750RpmhResult result = {};
    const Sm8750RpmhCmd commands[] = {{kMxc, 9}, {kCo0, PIANO_CDSP_CO0_ON}};
    CHECK(Sm8750RpmhWriteActive(&io, commands, 2, 3, &result) == Sm8750RpmhOk);
    CHECK(result.hardware == kId && result.tcs == slot && result.step == Sm8750RpmhStepDone);
    CHECK(result.irq_status == mock.bit && result.status == 1);
    CHECK(result.command[0] == Sm8750RpmhCmdComplete && result.command[1] == Sm8750RpmhCmdComplete);

    const uint32_t base = mock.base;
    std::vector<Write> expected = {
        {kIrqEnable, 0x80 | mock.bit},
        {base + kMsgId, 0x10108}, {base + kAddr, kMxc}, {base + kData, 9},
        {base + kCmdStride + kMsgId, 0x10108}, {base + kCmdStride + kAddr, kCo0},
        {base + kCmdStride + kData, PIANO_CDSP_CO0_ON},
        {base + kWait, 3}, {base + kEnable, 3}, {base + kControl, kAmc},
        {base + kControl, kAmc | kTrigger}
    };
    const auto reclaim = mock.cleanup();
    expected.insert(expected.end(), reclaim.begin(), reclaim.end());
    CHECK(mock.writes == expected);
    CHECK(mock.read(kIrqStatus) && mock.read(base + kStatus));
    CHECK(mock.read(base + kCmdStatus) && mock.read(base + kCmdStride + kCmdStatus));
    CHECK(mock.word(kIrqStatus) == 0 && mock.word(kIrqEnable) == 0x80);
    CHECK(mock.word(base + kControl) == 0 && mock.word(base + kEnable) == 0 && mock.word(base + kWait) == 0);

    uint32_t data = 0;
    CHECK(Sm8750RpmhReadActive(&io, kCo0, &data, &result) == Sm8750RpmhOk);
    CHECK(data == mock.response && mock.read(base + kResp));
}

void ddrOwnership()
{
    constexpr uint32_t mc = 0x50004, acv = 0x50000;
    constexpr PianoCdspDdrBcms bcms = {mc, acv, 1000000, 0, 0, 4, 1};
    const Sm8750RpmhCmd changed[] = {{mc, 0x200280c8}, {acv, 0x60000004}};
    Sm8750RpmhResult result = {};
    for (const uint32_t fail : {mc, acv}) {
        Rsc m(0);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        m.failRead = fail;
        CHECK(d.tick(io, 1, false, 42000, true) != 0);
        CHECK(d.stop(io));
        CHECK(m.ddrWrites == 0); // no peak and no fabricated zero baseline
    }
    {
        Rsc m(1);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        CHECK(!d.tick(io, 1, false, 0, false));
        CHECK(m.writes.empty());
        CHECK(!d.tick(io, 1, false, 42000, true));
        CHECK(m.ddrWrites == 1 && d.installed);
        // A GPU/display change while the DSP is active keeps peak but changes the underlying words.
        CHECK(!Sm8750RpmhWriteActive(&io, changed, 2, 2, &result));
        CHECK(m.mc == 0x2002bfff && m.acv == 0x60000005);
        CHECK(!d.tick(io, 0, false, 42000, true));
        CHECK(!d.installed && m.mc == changed[0].data && m.acv == changed[1].data);
        CHECK(!d.tick(io, 1, false, 42000, true));
        CHECK(!d.tick(io, 1, false, 0, false));
        CHECK(!d.installed && m.ddrWrites == 5);
        CHECK(d.stop(io));
    }
    {
        // All three clients share the current baseline. Drop CDSP first, retaining CPU peak and ADSP average.
        Rsc m(0);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        const Sm8750RpmhRequest cpu = {{{mc, 0x20000200}, {acv, 0x60000001}}, 2, 2};
        const Sm8750RpmhRequest adsp = {{{mc, 0x20004001}, {acv, 0x60000002}}, 2, 2};
        CHECK(!Sm8750RpmhCpuIcc(&io, &cpu, 2, &result));
        CHECK(!d.tick(io, 1, false, 42000, true));
        CHECK(!Sm8750RpmhAdspIcc(&io, &adsp, 2, &result));
        CHECK(!Sm8750RpmhWriteActive(&io, changed, 2, 2, &result));
        CHECK(m.mc == 0x2002ffff && m.acv == 0x60000007);
        CHECK(d.stop(io));
        CHECK(m.mc == 0x2002c200 && m.acv == 0x60000007);
        CHECK(!Sm8750RpmhCpuIcc(&io, nullptr, 0, &result));
        CHECK(m.mc == 0x2002c0c8 && m.acv == 0x60000006);
        CHECK(!Sm8750RpmhAdspIcc(&io, nullptr, 0, &result));
        CHECK(m.mc == changed[0].data && m.acv == changed[1].data);
    }
    for (bool suspend : {false, true}) {
        Rsc m(2);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        m.holdWrite = true;
        CHECK(d.tick(io, 1, false, 42000, true) == Sm8750RpmhTimeout);
        CHECK(d.installed && m.ddrWrites == 1);
        if (suspend) CHECK(!d.stop(io));
        else CHECK(d.tick(io, 1, false, 48000, true) != 0);
        CHECK(d.bcms.valid && d.installed && m.ddrWrites == 1);
        m.completeLate();
        if (suspend) CHECK(d.stop(io));
        else CHECK(!d.tick(io, 1, false, 48000, true));
        CHECK(!d.installed && m.ddrWrites == 2 && m.mc == 0x20000001 && m.acv == 0x60000001);
    }
    // Suspend with a stalled withdrawal, and final service stop with a stalled apply.
    // Deliver the IRQ from the worker's sleep hook, after all three short retries.
    for (bool lateApply : {false, true}) {
        Rsc m(1);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        volatile uint32_t up = 1, pending = lateApply ? 0u : 1u;
        m.holdWrite = lateApply;
        CHECK(d.tick(io, 1, false, 42000, true) == (lateApply ? Sm8750RpmhTimeout : Sm8750RpmhOk));
        m.holdWrite = true;
        CHECK(!d.stop(io));  // before PAS shutdown
        unsigned waits = 0;
        d.finishStop(io, up, [&](unsigned ms) {
            CHECK(__atomic_load_n(&up, __ATOMIC_ACQUIRE));  // no implied suspend ack
            CHECK(!d.takePowerAck(pending));
            CHECK(pending == (lateApply ? 0u : 1u));
            CHECK(d.bcms.valid && d.installed && !d.releases);
            CHECK(m.ddrWrites == (lateApply ? 1u : 2u));
            CHECK(ms == (waits < 3 ? 10u : 1000u));
            if (++waits == 5) m.completeLate();
        });
        // Only here can the worker acknowledge suspend or return to the service-stop join.
        CHECK(waits == 5 && !__atomic_load_n(&up, __ATOMIC_ACQUIRE));
        CHECK(d.takePowerAck(pending) == !lateApply);
        CHECK(!d.takePowerAck(pending));
        CHECK(!d.installed && !d.bcms.valid && d.releases == 1);
        CHECK(m.ddrWrites == 2 && m.mc == 0x20000001 && m.acv == 0x60000001);
    }
}

void firstSiliconRegression()
{
    // The original one-command MXC sequence on TCS 1 could complete without
    // setting the IRQ status because the IRQ was armed after the trigger.
    Rsc late(1);
    const auto io = late.io();
    const auto power = qcom_rsc_layout(kId);
    const uint32_t level = 9;
    QcomRpmhWrite legacy[9];
    const unsigned n = qcom_rpmh_active_request(&power, 1, &kMxc, &level, 1, legacy, 9);
    CHECK(n == 9);
    for (unsigned i = 0; i < n; ++i)
        io.write(io.context, kIrqEnable + legacy[i].offset, legacy[i].value);
    io.write(io.context, kIrqEnable, 0x80 | late.bit);
    CHECK(late.word(kIrqStatus) == 0);
    CHECK(late.word(late.base + kCmdStatus) & (1u << 16));

    Sm8750RpmhResult result = {};
    const Sm8750RpmhCmd cmd = {kMxc, level};
    Rsc armed(1);
    const auto armedIo = armed.io();
    CHECK(Sm8750RpmhWriteActive(&armedIo, &cmd, 1, 1, &result) == Sm8750RpmhOk);
    CHECK(result.tcs == 1 && result.irq_status == armed.bit);

    Rsc timeout(1);
    timeout.completes = false;
    const auto timeoutIo = timeout.io();
    CHECK(Sm8750RpmhWriteActive(&timeoutIo, &cmd, 1, 1, &result) == Sm8750RpmhTimeout);
    CHECK(timeout.word(timeout.base + kControl) == (kAmc | kTrigger));
    CHECK(timeout.word(timeout.base + kEnable) == 1 && (timeout.word(kIrqEnable) & timeout.bit));
    CHECK(Sm8750RpmhWriteActive(&timeoutIo, &cmd, 1, 1, &result) == Sm8750RpmhBusy);
}
}  // namespace

int main()
{
    crossCheckLayouts();
    Sm8750RpmhSetIrqOnly(1);
    for (unsigned slot = 0; slot < 3; ++slot) votes(slot);
    firstSiliconRegression();
    ddrOwnership();
    std::printf("PianoCdsp RPMh host tests: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
