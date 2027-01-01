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
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <latch>
#include <cstdio>
#include <functional>
#include <memory>
#include <thread>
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
    uint32_t failRead = 0, ddrWrites = 0, sh = 0, mc = 0, acv = 0;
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
            const uint32_t enabled = m.word(m.base + kEnable);
            bool isDdrWrite = false;
            for (unsigned i = 0; i < 16; ++i) {
                if (!(enabled & (1u << i))) continue;
                if (m.word(m.base + i * kCmdStride + kMsgId) != Sm8750RpmhMsgIdWrite) continue;
                const uint32_t addr = m.word(m.base + i * kCmdStride + kAddr);
                const uint32_t data = m.word(m.base + i * kCmdStride + kData);
                if (addr == 0x50008) { m.sh = data; isDdrWrite = true; }
                else if (addr == 0x50004) { m.mc = data; isDdrWrite = true; }
                else if (addr == 0x50000) { m.acv = data; isDdrWrite = true; }
            }
            if (isDdrWrite) {
                ++m.ddrWrites;
                if (m.holdWrite) {m.word(m.base + kStatus) = 0; return;}
            }
            m.word(m.base + kStatus) = m.completes ? 1 : 0;
            if (!m.completes) return;
            // Model a response arriving at trigger, before a later IRQ_ENABLE write.
            if (m.word(kIrqEnable) & m.bit) m.word(kIrqStatus) |= m.bit;
            for (unsigned i = 0; i < 16; ++i) {
                if (!(enabled & (1u << i))) continue;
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
    constexpr uint32_t sh = 0x50008, mc = 0x50004, acv = 0x50000;
    // SM8750 VCDs: MC0 vcd 0, ACV vcd 0 (commit), SH0 vcd 3 (commit); buswidths SH0=16, MC0=4.
    constexpr PianoCdspDdrBcms bcms = {sh, mc, acv, 1000000, 1000000, 3, 0, 0, 16, 4, 1};
    const Sm8750RpmhCmd changed[] = {{mc, 0x200280c8}, {acv, 0x60000004}, {sh, 0x60014064}};
    Sm8750RpmhResult result = {};
    for (const uint32_t fail : {sh, mc, acv}) {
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
        CHECK(m.mc == 0x20003fff && m.acv == 0x60000001 && m.sh == 0x60003fff);
        // A GPU/display change while the DSP is active keeps SH0/MC0 peak and ORs ACV mask, changing the underlying words.
        CHECK(!Sm8750RpmhWriteActive(&io, changed, 3, 6, &result));
        CHECK(m.mc == 0x2002bfff && m.acv == 0x60000005 && m.sh == 0x60017fff);
        CHECK(!d.tick(io, 0, false, 42000, true));
        CHECK(!d.installed && m.mc == changed[0].data && m.acv == changed[1].data && m.sh == changed[2].data);
        CHECK(!d.tick(io, 1, false, 42000, true));
        CHECK(!d.tick(io, 1, false, 0, false));
        CHECK(!d.installed && m.ddrWrites == 5);
        CHECK(d.stop(io));
    }
    {
        // All three clients share the current baseline on SH0, MC0 and ACV. Drop CDSP first, retaining CPU peak and ADSP average.
        Rsc m(0);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = bcms;
        const Sm8750RpmhRequest cpu = {{{mc, 0x20000200}, {acv, 0x60000001}, {sh, 0x60000180}}, 3, 6};
        const Sm8750RpmhRequest adsp = {{{mc, 0x20004001}, {acv, 0x60000002}, {sh, 0x60008001}}, 3, 6};
        CHECK(!Sm8750RpmhCpuIcc(&io, &cpu, 2, &result));
        CHECK(!d.tick(io, 1, false, 42000, true));
        CHECK(!Sm8750RpmhAdspIcc(&io, &adsp, 2, &result));
        CHECK(!Sm8750RpmhWriteActive(&io, changed, 3, 6, &result));
        CHECK(m.mc == 0x2002ffff && m.acv == 0x60000007 && m.sh == 0x6001ffff);
        CHECK(d.stop(io));
        CHECK(m.mc == 0x2002c200 && m.acv == 0x60000007 && m.sh == 0x6001c180);
        CHECK(!Sm8750RpmhCpuIcc(&io, nullptr, 0, &result));
        CHECK(m.mc == 0x2002c0c8 && m.acv == 0x60000006 && m.sh == 0x6001c064);
        CHECK(!Sm8750RpmhAdspIcc(&io, nullptr, 0, &result));
        CHECK(m.mc == changed[0].data && m.acv == changed[1].data && m.sh == changed[2].data);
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
        CHECK(!d.installed && m.ddrWrites == 2 && m.mc == 0x20000001 && m.acv == 0x60000001 && m.sh == 0x60000001);
    }
}

struct StopClock {
    uint64_t ms = 0;
    std::function<void()> step;
    uint64_t now() const { return ms; }
    uint64_t ticks(unsigned delay) const { return delay; }
    uint64_t deadline(unsigned delay) const { return ms + delay; }
    void sleepUntil(PianoCdspStopWait &, uint64_t deadline) {
        // Include spurious wakes. None may restart the budget.
        ms = std::min(ms + 1000, deadline);
        if (step) step();
    }
};

// IOKit common error 0x2bd. Keep this test portable to non-Darwin hosts.
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);

struct Service {
    unsigned &acks;
    PianoCdspPower power;
    unsigned attempts = 0, reject = 0, expiredLogs = 0, rejectedLogs = 0, unacceptedLogs = 0;
    bool queued = false, closed = false;
    uint64_t at = 0;
    std::function<void()> duringAck;
    explicit Service(unsigned &count) : acks(count) {}
    void queuePower(uint64_t when) {
        CHECK(!closed && !queued);
        queued = true;
        at = when;
    }
    int32_t acknowledgeSetPowerState() {
        CHECK(!closed);
        ++attempts;
        if (duringAck) duringAck();
        if (attempts <= reject) return kIOReturnNoMemory;
        ++acks;
        return 0;
    }
    void expired() { ++expiredLogs; }
    void rejected(int32_t result, bool retry) {
        CHECK(result == kIOReturnNoMemory && !acks);
        ++rejectedLogs;
        if (!retry) ++unacceptedLogs;
    }
    void fire(PianoCdspStopWait &active, StopClock &clock) {
        CHECK(!closed && queued);
        queued = false;
        clock.ms = std::max(clock.ms, at);
        if (power.run(active, clock, *this)) {
            CHECK(!queued && power.draining.active());
            closed = true;
            power.draining.finish();
        }
    }
};

struct RetryCall {
    unsigned delay = 0, disposed = 0;
    void schedule(unsigned ms) {
        CHECK(!disposed && !delay && ms == 1000);
        delay = ms;
    }
    void dispose() {
        CHECK(!disposed && !delay);
        ++disposed;
    }
    void fire(StopClock &clock, PianoCdspDdr &d, const Sm8750RpmhIo &io) {
        CHECK(!disposed && delay == 1000);
        clock.ms += delay;
        delay = 0;
        const bool done = d.retryWithdrawal(io, *this);
        CHECK(done == !!disposed && !Sm8750RpmhDrv2Owner());
    }
};

void stopDeadlines()
{
    constexpr auto budget = PianoCdspStopWait::budgetMs;
    constexpr auto cleanup = budget - PianoCdspPower::retryReserveMs;
    static_assert(budget * 1000 < PianoCdspStopWait::estimateUs && PianoCdspStopWait::estimateUs <= 8000000);
    // Run every case with both an unconfirmed peak and an unconfirmed withdrawal.
    // The normal IRQ at 2.03 s must still precede the ack. Otherwise keep the
    // TCS stalled through both watchdogs, including after destroying the service.
    enum Scenario { Normal, Resume, Stalled, SlowWorker };
    for (auto scenario : {Normal, Resume, Stalled, SlowWorker}) for (bool lateApply : {false, true}) {
        Rsc m(1);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = {0x50008, 0x50004, 0x50000, 1000000, 1000000, 3, 0, 0, 16, 4, 1};
        m.holdWrite = lateApply;
        CHECK(d.tick(io, 1, false, 42000, true) == (lateApply ? Sm8750RpmhTimeout : Sm8750RpmhOk));
        m.holdWrite = true;
        PianoCdspStopWait active = {}, running = {};
        active.begin();
        running.begin();
        unsigned acks = 0;
        auto service = std::unique_ptr<Service>(new Service{acks});
        StopClock clock;
        RetryCall call;
        CHECK(active.suspend());
        CHECK(!d.stop(io));
        d.finishStop(io, [&](unsigned ms) {
            CHECK(ms == 10 && clock.ms < 30 && !acks && active.active());
            clock.ms += ms;
        });
        CHECK(clock.ms == 30 && !Sm8750RpmhDrv2Owner());
        if (scenario == SlowWorker) clock.ms += 5500;  // handshake, PAS, QMP or delayed scheduling
        clock.step = [&] {
            CHECK(!acks && d.installed && d.bcms.valid && !d.releases);
            CHECK(m.ddrWrites == (lateApply ? 1u : 2u));
            if (scenario == Normal && clock.ms == 2030) m.completeLate();
            if (d.stop(io)) active.finish();
            CHECK(!Sm8750RpmhDrv2Owner());
        };
        CHECK(service->power.submit(budget, *service));
        service->fire(active, clock);
        CHECK(service->expiredLogs == (scenario != Normal) && !service->queued);
        CHECK(acks == 1 && clock.ms == (scenario == Normal ? 2030 : scenario == SlowWorker ? 5530 : cleanup));
        CHECK(clock.ms < 8000 && clock.ms < 30000);
        CHECK(active.active() == (scenario != Normal));
        if (scenario == Resume) {
            active.requestRestart();
            for (unsigned i = 0; i < 35; ++i) {
                clock.ms += PianoCdspDdr::retryMs;
                CHECK(!d.stop(io) && !active.takeRestart());
                CHECK(d.installed && d.bcms.valid && !d.releases && acks == 1);
            }
            CHECK(clock.ms > 30000);
            m.completeLate();
            CHECK(d.stop(io));
            active.finish();
            CHECK(active.takeRestart() && active.active());
            CHECK(!active.takeRestart() && acks == 1);
        }
        const auto stopStart = clock.ms;
        auto workerExit = [&] {
            d.handoff(call);
            active.finish();
            running.finish();
        };
        clock.step = [&] { if (scenario != SlowWorker) workerExit(); };
        CHECK(running.waitUntil(stopStart + budget, clock) == (scenario != SlowWorker));
        CHECK(clock.ms - stopStart < 8000 && clock.ms - stopStart < 30000);
        service.reset();
        clock.step = {};
        if (scenario == SlowWorker) {
            CHECK(running.active() && d.installed && !call.delay && !call.disposed);
            // The worker can finish after even the service-stop deadline.
            std::thread lateExit(workerExit);
            lateExit.join();
        }
        CHECK(!running.active());
        if (scenario == Stalled || scenario == SlowWorker) {
            for (unsigned i = 0; i < 35; ++i) {
                call.fire(clock, d, io);
                CHECK(d.bcms.valid && d.installed && !d.releases && !call.disposed);
                CHECK(m.ddrWrites == (lateApply ? 1u : 2u));
            }
            CHECK(clock.ms > stopStart + 30000 && acks == 1);
            m.completeLate();
            call.fire(clock, d, io);
        }
        CHECK(acks == 1 && call.disposed == 1 && !call.delay);
        CHECK(!d.installed && !d.bcms.valid && d.releases == 1);
        CHECK(m.ddrWrites == 2 && m.mc == 0x20000001 && m.acv == 0x60000001 && m.sh == 0x60000001);
        CHECK(!m.word(kIrqStatus) && !m.word(m.base + kEnable));
    }
}

void rejectedAcks()
{
    // Inject both after a confirmed stop and after a stalled withdrawal.
    for (bool busy : {false, true}) for (unsigned reject : {1u, 7u, 16u, 64u, ~0u}) {
        PianoCdspStopWait active = {};
        if (busy) active.begin();
        StopClock clock;
        unsigned acks = 0;
        Service service(acks);
        service.reject = reject;
        clock.ms = 1234;
        const auto due = clock.deadline(6000);
        CHECK(service.power.submit(due, service));
        service.fire(active, clock);
        CHECK(!acks && !service.expiredLogs && service.rejectedLogs == 1);
        CHECK(clock.ms == (busy ? due - PianoCdspPower::retryReserveMs : 1234u));
        while (service.queued && clock.ms < due) {
            CHECK(!acks && service.at > clock.ms && service.at <= clock.ms + 250 && service.at <= due);
            service.fire(active, clock);
        }
        // No kOn or close to cancel retries. Sixteen rejections recover,
        // a longer finite burst and permanent OOM both exhaust the budget.
        CHECK(!service.queued && !service.closed && !service.power.work && !service.power.powerDeadline);
        if (reject <= 16) {
            CHECK(acks == 1 && service.attempts == reject + 1 && clock.ms <= due);
            CHECK(service.expiredLogs == busy && !service.unacceptedLogs);
        } else {
            CHECK(!acks && !service.expiredLogs && service.attempts >= 16 && clock.ms == due);
            CHECK(service.unacceptedLogs == 1 && service.rejectedLogs == 2);
        }
        const auto attempts = service.attempts;
        const auto end = clock.deadline(6000);
        service.power.close(end, service);
        service.fire(active, clock);
        CHECK(service.closed && !service.queued && !service.power.draining.active());
        CHECK(service.attempts == attempts);
        CHECK(!service.power.submit(end + 6000, service) && !service.queued);
    }

    // Memory recovers after 16 failures, but the scheduler dispatches the
    // next retry late. Retire the rejection without a stale submission.
    PianoCdspStopWait active = {};
    active.begin();
    StopClock clock;
    unsigned acks = 0;
    Service service(acks);
    service.reject = 16;
    CHECK(service.power.submit(clock.deadline(6000), service));
    for (unsigned i = 0; i < 16; ++i) service.fire(active, clock);
    CHECK(service.queued && service.at <= 6000 && !acks);
    clock.ms = 6001;
    service.fire(active, clock);
    CHECK(service.attempts == 16 && !acks && !service.queued && !service.closed);
    CHECK(service.unacceptedLogs == 1 && !service.expiredLogs && !service.power.powerDeadline);
}

void concurrentStopDeadlines()
{
    // Stop before dispatch, while waiting, or inside the XNU call itself.
    // The latter two must leave closure to the next ONCE invocation.
    for (unsigned stage : {0u, 1u, 2u, 3u}) for (unsigned reject : {0u, 1u, 2u, ~0u}) {
        PianoCdspStopWait active = {}, running = {};
        active.begin();
        running.begin();
        StopClock clock;
        unsigned acks = 0;
        Service service(acks);
        service.reject = reject;
        CHECK(service.power.submit(clock.deadline(6000), service));
        uint64_t end = 0;
        auto stop = [&] {
            if (end) return;
            end = clock.deadline(6000);
            service.power.close(end, service);
        };
        clock.ms = stage == 3 ? 0 : 500;
        if (!stage || stage == 3) stop();
        if (stage == 1) clock.step = stop;
        if (stage == 2) service.duringAck = stop;
        service.fire(active, clock);
        CHECK(clock.ms == 6000 - PianoCdspPower::retryReserveMs && service.attempts == 1 && end);
        if (stage == 1 || stage == 2) CHECK(!service.closed && service.queued);
        if (stage == 3 && reject == 2) {
            // Coincident kOff and stop. PMstop must wait for attempt three.
            service.fire(active, clock);
            CHECK(!acks && service.attempts == 2 && service.queued && !service.closed && clock.ms < end);
            service.fire(active, clock);
            CHECK(acks == 1 && service.attempts == 3 && service.closed && clock.ms < end);
        }
        while (service.queued && clock.ms <= end) service.fire(active, clock);
        CHECK(service.closed && !service.queued && clock.ms <= end && clock.ms <= 6000);
        CHECK(acks == (reject != ~0u) && service.expiredLogs == acks);
        CHECK(service.unacceptedLogs == !acks);
        if (acks) CHECK(clock.ms < 8000 && service.attempts == reject + 1);
        CHECK(!running.waitUntil(end, clock) && clock.ms == end);
        CHECK(active.active() && running.active());
    }
}

// Run the driver entry points with a real clock, a serialized call queue and
// reference-counted service. Only the main test thread makes CHECKs.
namespace threaded {
using IOReturn = int32_t;
constexpr auto kIOPMAckImplied = 0;
namespace pianopower { constexpr unsigned kOn = 1; }
constexpr unsigned kEvStop = 1, kEvRestart = 2;
bool gServiceStopping;
unsigned gStopRequested;
PianoCdspStopWait gActive, gThreadRunning;
using Steady = std::chrono::steady_clock;
// Spend 6.5 s in ordinary builds. PIANO_CDSP_REALTIME=1 uses unscaled
// 5 s cleanup, 6 s drain and 15 s XNU waits on the same monotonic clock.
const auto tick = std::chrono::microseconds(std::getenv("PIANO_CDSP_REALTIME") ? 1000 : 250);
struct Clock {
    Steady::time_point origin = Steady::now();
    uint64_t now() const { return (Steady::now() - origin) / tick; }
    uint64_t ticks(unsigned delay) const { return delay; }
    uint64_t deadline(unsigned delay) const { return now() + delay; }
    void sleepUntil(PianoCdspStopWait &, uint64_t at) const {
        std::this_thread::sleep_until(origin + tick * at);
    }
    void finish(PianoCdspStopWait &event) const { event.finish(); }
} kStopClock;

std::latch accepted{1}, returnFromAck{1}, paused{1}, resumeOff{1};
std::atomic<unsigned> pending, destroyed, retired, attempts;
uint64_t acceptedAt, pmElapsed;
void wake(unsigned event) {
    if (event == kEvStop && !__atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE) && accepted.try_wait()) {
        paused.count_down();
        resumeOff.wait(); // paused after the stopping check, before submit
    }
}
void thread_call_free(int *call) {
    delete call;
    ++retired;
}
struct IOService {
    void stop(IOService *) {}
};
struct PianoCdsp : IOService {
    PianoCdspPower power;
    bool resume = false;
    int *powerCall = new int(0);
    std::atomic<unsigned> references{1};
    void retain() { ++references; }
    void release() { if (--references == 0) { ++destroyed; delete this; } }
    void queuePower(uint64_t at) {
        *powerCall = 1; // ASan checks the lifetime on a late submission
        if (at) kStopClock.sleepUntil(gActive, at);
        ++pending;
    }
    int32_t acknowledgeSetPowerState() {
        if (++attempts == 1) return kIOReturnNoMemory;
        acceptedAt = kStopClock.now();
        accepted.count_down(); // XNU can process the ack before the call returns
        returnFromAck.wait();
        return 0;
    }
    void PMstop() {
        const auto start = kStopClock.now();
        kStopClock.sleepUntil(power.draining, start + 15000);
        pmElapsed = kStopClock.now() - start;
    }
    static void powerAck(void *, void *);
    void stop(IOService *);
    IOReturn setPowerState(unsigned long, IOService *);
    void rejected(IOReturn, bool);
    void expired();
};
void log(const char *, ...) {}
#define say(...) log(__VA_ARGS__)
#include "../PianoCdspPower.h"
#undef say

void contention()
{
    Rsc m(1);
    const auto io = m.io();
    PianoCdspDdr d = {};
    d.bcms = {0x50008, 0x50004, 0x50000, 1000000, 1000000, 3, 0, 0, 16, 4, 1};
    CHECK(!d.tick(io, 1, false, 42000, true));
    m.holdWrite = true;
    CHECK(!d.stop(io) && d.installed);
    gActive.begin();
    gThreadRunning.begin();
    auto *service = new PianoCdsp;
    const auto start = kStopClock.now();
    CHECK(service->setPowerState(0, nullptr) == 8000000);
    std::thread callback([&] {
        while (pending) {
            --pending;
            PianoCdsp::powerAck(service, nullptr);
        }
        // A late dispatch can exhaust the budget before attempt two.
        // Unblock the test so it reports that failure instead of hanging.
        if (!acceptedAt) accepted.count_down();
    });
    accepted.wait();
    CHECK(attempts == 2 && acceptedAt >= start + 5000 && acceptedAt <= start + 6000);
    if (!acceptedAt) {
        callback.join();
        thread_call_free(service->powerCall);
        service->release();
        return;
    }
    CHECK(service->setPowerState(pianopower::kOn, nullptr) == kIOPMAckImplied);
    IOReturn result = -1;
    std::thread driver([&] { result = service->setPowerState(0, nullptr); });
    paused.wait();
    const auto stopStart = kStopClock.now();
    service->stop(nullptr);
    const auto elapsed = kStopClock.now() - stopStart;
    CHECK(elapsed >= 6000 && elapsed < 8000 && pending == 1);
    CHECK(service->power.draining.active() && gThreadRunning.active() && gActive.active());
    service->release(); // only the callback and paused driver still own it
    CHECK(!destroyed && !retired && !d.stop(io) && d.installed);
    returnFromAck.count_down();
    callback.join();
    CHECK(pmElapsed >= 15000 && retired == 1 && !destroyed && !pending);
    resumeOff.count_down();
    driver.join();
    CHECK(result == kIOPMAckImplied && destroyed == 1 && attempts == 2 && !pending);
    CHECK(!d.stop(io) && d.installed && !d.releases && !Sm8750RpmhDrv2Owner());
    m.completeLate();
    CHECK(d.stop(io) && !d.installed && d.releases == 1);
    std::printf("PM contention (%lld us/tick): ack %llu, stop %llu, PMstop %llu ticks\n",
                (long long)tick.count(), (unsigned long long)(acceptedAt - start),
                (unsigned long long)elapsed, (unsigned long long)pmElapsed);
}
} // namespace threaded

void restartAndSuspend()
{
    PianoCdspStopWait event = {};
    CHECK(!event.suspend());
    // kOff before or after a restart is claimed, including during a slow drain.
    event.begin();
    event.requestRestart();
    CHECK(event.suspend() && event.active());
    event.finish();
    CHECK(!event.takeRestart());
    event.requestRestart();
    CHECK(event.suspend() && !event.active() && !event.takeRestart());
    event.requestRestart();
    CHECK(event.takeRestart() && event.suspend() && event.active());
    event.finish();

    // Exercise the claim/cancel race under TSan. Both orderings must report
    // work to kOff and agree on whether a new stop handshake is required.
    for (unsigned i = 0; i < 32; ++i) {
        event.requestRestart();
        bool claimed = false;
        std::thread worker([&] { claimed = event.takeRestart(); });
        CHECK(event.suspend());
        worker.join();
        CHECK(event.active() == claimed && !event.takeRestart());
        event.finish();
    }
}

// A system sleep with the CDSP up: the worker withdraws our DDR vote, holds, and goes on with everything still there.
void sleepWithCdspUp()
{
    for (bool late : {false, true}) {
        Rsc m(1);
        const auto io = m.io();
        PianoCdspDdr d = {};
        d.bcms = {0x50008, 0x50004, 0x50000, 1000000, 1000000, 3, 0, 0, 16, 4, 1};
        CHECK(!d.tick(io, 1, false, 42000, true) && d.installed == PIANO_CDSP_DDR_HELD);
        m.holdWrite = late;   // the RSC does not answer: bounded, still owned, and said so
        unsigned slept = 0;
        CHECK(d.pause(io, [&](unsigned ms) { slept += ms; }) == !late);
        CHECK(slept == (late ? 30u : 0u) && !!d.installed == late);
        if (late) {
            m.completeLate();
            m.holdWrite = false;
        }
        // The wake: the BCMs are still known, so a live session gets its vote back (stop() would have forgotten them).
        CHECK(d.bcms.valid);
        for (unsigned i = 0; i < 2; ++i) d.tick(io, 1, false, 42000, true);
        CHECK(d.installed == PIANO_CDSP_DDR_HELD);
        CHECK(d.stop(io) && !d.bcms.valid);
    }

    // What the run loop sees of the power changes. kOff as setPowerState does it: suspend(), then the request.
    struct Port {
        PianoCdspStopWait event = {};
        std::vector<std::function<void()>> script;   // what happens while the worker waits, one step per wait
        unsigned finished = 0, requested = 1, waits = 0;
        bool stops = false;
        bool stopping() const { return stops; }
        void finish(PianoCdspStopWait &e) { ++finished; e.finish(); }
        void clearStop() { requested = 0; }
        void wait() {
            CHECK(waits < script.size() && !event.active());   // acknowledged before the worker parks, and never parked for good
            if (waits < script.size()) script[waits++]();
            else stops = true;
        }
        void off() { CHECK(event.suspend()); requested = 1; }
        void on() { event.requestRestart(); }
    };
    {
        Port p;
        p.event.begin();
        p.off();
        p.script = {[] {}, [&] { p.on(); }};   // a stray doorbell first
        CHECK(p.event.holdUntilRestart(p) && p.event.active() && p.finished == 1 && p.waits == 2 && !p.requested);
        p.off();   // the next sleep is seen as a new one
        p.script.push_back([&] { p.on(); });
        CHECK(p.event.holdUntilRestart(p) && p.event.active() && p.finished == 2);
    }
    {
        Port p;   // kOn before the worker got as far as the hold
        p.event.begin();
        p.off();
        p.on();
        CHECK(p.event.holdUntilRestart(p) && p.event.active() && !p.waits && !p.requested);
    }
    {
        Port p;   // kOn and the next kOff before the worker ran: it stays in the sleep
        p.event.begin();
        p.off();
        p.script = {[&] { p.on(); p.off(); }, [&] { p.on(); }};
        CHECK(p.event.holdUntilRestart(p) && p.waits == 2 && !p.requested);
    }
    for (bool before : {false, true}) {
        Port p;   // the service stops, before the hold or in it
        p.event.begin();
        p.off();
        p.stops = before;
        p.script = {[&] { p.stops = true; }};
        CHECK(!p.event.holdUntilRestart(p) && p.finished == !before);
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
    stopDeadlines();
    rejectedAcks();
    concurrentStopDeadlines();
    threaded::contention();
    restartAndSuspend();
    sleepWithCdspUp();
    std::printf("PianoCdsp RPMh host tests: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
