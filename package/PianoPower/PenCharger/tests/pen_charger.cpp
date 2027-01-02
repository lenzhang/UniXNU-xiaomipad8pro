// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the pen charger's state machine over the wire: the SC96231's framing and decoding, the dock's Hall rule, the
// order at attach and at every way out (removal, protection, full, no receiver, a lost supply, sleep), and the link's bridge.
// After yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/board/erhai/pen-charger/tests/pen_charger.cpp and drivers/soc/power/tests/pen_link.cpp (UPSTREAM).
#include "PenModel.h"
#include "../PenChargerSession.h"
#include <cstdio>
#include <cstring>

using namespace pianopen;
using pianopen::test::Chip;

namespace {
unsigned gChecks, gFailed;
const char *gCase = "";
#define CHECK(x) do { ++gChecks; if (!(x)) { ++gFailed; std::printf("FAIL %s: line %d: %s\n", gCase, __LINE__, #x); } } while (0)

constexpr uint64_t kMac = 0x123456789abcull;   // synthetic

using Log = std::vector<std::string>;

// The session, its chip and a supply that takes 5 ms each way through the real bridge.
struct Rig {
    Log log;
    Chip chip{&log};
    bool hall[kHalls] = {};
    bool lid = false, back = false;
    PenLinkBridge link;
    bool ready = true;
    uint32_t pd = 1;
    SupplyStatus answer = SupplyStatus::Ok;
    uint64_t now = 1000, supplyAt = 0;
    bool event = false, woken = true;
    uint32_t delay = 0;
    uint64_t delayFrom = 0;
    unsigned steps = 0;
    uint64_t enabledAt = 0;
    uint32_t startMs = 0;              // the chip answers from here on after the enable line
    unsigned busyReads = 0;            // the next reads find the bus held
    unsigned reads = 0;
    Session s;

    Rig() : s(hardware()) { chip.started = [this] { return now >= enabledAt + startMs; }; }
    Hardware hardware()
    {
        return {this,
            [](void *c, uint16_t r, uint8_t *d, unsigned n) {
                auto *rig = static_cast<Rig *>(c);
                ++rig->reads;
                if (rig->busyReads) return --rig->busyReads, int(sm8750i2c::kI2cBusy);
                return readRegs(rig->chip.i2c, kI2cAddress, r, d, n);
            },
            [](void *c, uint16_t r, const uint8_t *d, unsigned n) { return writeRegs(static_cast<Rig *>(c)->chip.i2c, kI2cAddress, r, d, n); },
            [](void *c, bool high) {
                auto *r = static_cast<Rig *>(c);
                if (high) r->enabledAt = r->now;
                r->chip.setEnable(high);
            },
            [](void *c) { auto *r = static_cast<Rig *>(c); return hallDocked(r->hall, r->lid, r->back); },
            [](void *c) { auto *r = static_cast<Rig *>(c); r->chip.latched = false; r->chip.armed = true; },
            [](void *c) { static_cast<Rig *>(c)->chip.armed = false; },
            [](void *c, bool on) { return static_cast<Rig *>(c)->link.submit(on); }};
    }
    void supply()
    {
        woken |= link.onReset(pd, ready);
        if (!ready && chip.railMv) { chip.setRail(0); log.push_back("rail lost"); }
        const auto act = link.nextAction();
        woken |= act.notify;
        if (act.start) supplyAt = now + 5;
        if (!link.inFlight || now < supplyAt) return;
        const bool on = link.inFlightOn, ok = answer == SupplyStatus::Ok;
        if (ok) { chip.setRail(on ? 6500 : 0); log.push_back(on ? "rail on" : "rail off"); }
        woken |= link.finish(on || !ok ? answer : SupplyStatus::Ok, ok ? 0 : -60);
    }
    // One millisecond at a time; the session runs only when something woke it or its delay is over, as its thread does.
    void run(uint32_t ms)
    {
        for (const uint64_t end = now + ms; now < end; ++now) {
            supply();
            const bool irq = chip.armed && chip.latched;
            if (irq) chip.latched = false;
            if (!irq && !event && !woken && (delay == Session::kIdle || now < delayFrom + delay)) continue;
            const bool e = irq || event;
            event = woken = false;
            delay = s.step(now, link.snapshot(), e);
            delayFrom = now;
            ++steps;
        }
    }
    void dock(bool on) { hall[kHallN3] = on; event = true; }
    void irq(uint32_t bits) { chip.raise(bits); }
    // A pen on the coil, identified and charging.
    void charging(uint8_t soc = 40)
    {
        dock(true);
        run(100);
        chip.pen(kMac, soc);
        irq(kIrqRxDetected | kIrqBleConnect | kIrqSoc);
        run(30);
        log.clear();
    }
};

void wire()
{
    gCase = "wire";
    Log log;
    Chip c(&log);
    c.setRail(6500);
    c.setEnable(true);
    const uint8_t out[4] = {1, 2, 3, kHandshake};
    uint8_t in[8] = {};
    CHECK(writeRegs(c.i2c, kI2cAddress, kRegI2cCheck, out, 4) == 0);
    CHECK(c.wire.regs[0x01cc] == 1 && c.wire.regs[0x01cf] == 0x55);          // big-endian address, bytes in order
    CHECK(readRegs(c.i2c, kI2cAddress, kRegI2cCheck, in, 4) == 0 && !std::memcmp(in, out, 4));
    CHECK(readRegs(c.i2c, kI2cAddress, kRegFwVersion, in, 4) == 0 && le32(in) == c.version);
    CHECK(readRegs(c.i2c, 0x39, kRegFwVersion, in, 4) == sm8750i2c::kI2cNxio);
    c.setEnable(false);
    CHECK(readRegs(c.i2c, kI2cAddress, kRegFwVersion, in, 4) == sm8750i2c::kI2cNxio);   // no enable line: no answer
}

void decoding()
{
    gCase = "decoding";
    const uint8_t raw[8] = {9, 9, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12};
    char text[18];
    formatBleMac(decodeMac(raw), text);
    CHECK(decodeMac(raw) == kMac && !std::strcmp(text, "12:34:56:78:9A:BC"));  // synthetic; privacy-scan: ok
    const uint8_t zero[8] = {1, 1}, ones[8] = {0, 0, 255, 255, 255, 255, 255, 255};
    CHECK(decodeMac(zero) == 0 && decodeMac(ones) == 0);
    CHECK(!decodeSoc(0, 0).valid && decodeSoc(0, kIrqSoc).valid && decodeSoc(0, kIrqSoc).percent == 0);
    CHECK(decodeSoc(0x80 | 100, 0).full && decodeSoc(100, 0).percent == 100 && !decodeSoc(100, 0).full && !decodeSoc(101, 0).valid);
}

void hallRule()
{
    gCase = "hall";
    const auto docked = [](std::initializer_list<unsigned> on, bool lid = false, bool back = false) {
        bool h[kHalls] = {};
        for (unsigned i : on) h[i] = true;
        return hallDocked(h, lid, back);
    };
    CHECK(!docked({}) && docked({kHallN3}) && docked({kHallN4}) && docked({kHallN3, kHallN4}));
    for (unsigned wrong : {kHallS3, kHallPpeN, kHallPpeS}) CHECK(!docked({kHallN3, wrong}) && !docked({kHallN3, wrong}, true, true));
    CHECK(!docked({kHallN3, kHallS4}) && docked({kHallN3, kHallS4}, true) && docked({kHallN3, kHallS4}, false, true));
    CHECK(!docked({kHallS4}, true));
}

void attach()
{
    gCase = "attach";
    Rig r;
    r.run(200);
    CHECK(r.log.empty() && r.s.status().phase == Phase::Undocked && r.delay == Session::kIdle);   // nothing powered, no timer
    r.dock(true);
    r.run(19);
    CHECK(!r.s.status().docked);                       // the edge settles for 20 ms
    r.run(81);
    CHECK((r.log == Log{"rail on", "enable 1", "tx on"}));
    CHECK(r.s.status().phase == Phase::Running && r.s.status().charging && !r.s.status().attached);   // magnets are no pen
    CHECK(r.s.status().fwVersion == r.chip.version);
    r.irq(kIrqRxDetected);
    r.run(30);
    CHECK(!r.s.status().attached && r.chip.get(kRegIrqStatus) == 0);
    r.chip.pen(kMac, 0);
    r.irq(kIrqConfig);
    r.run(30);
    CHECK(r.s.status().attached && r.s.status().bleMac == kMac && r.s.status().penSoc == -1);
    r.chip.pen(kMac, 43);
    r.irq(kIrqSoc);
    r.run(30);
    CHECK(r.s.status().penSoc == 43 && r.s.status().charging);
    const unsigned steps = r.steps;
    r.run(3600000);
    CHECK(r.steps == steps && r.chip.transmitting);    // no time limit on a charge and no wake-up during one
}

// The address arrives in two parts: half of one would be another pen's (a user's report: the pairing program said "another pen").
void halfAddress()
{
    gCase = "half address";
    for (const uint64_t half : {kMac & uint64_t{0xffff}, kMac & ~uint64_t{0xffff}}) {
        Rig r;
        r.dock(true);
        r.run(100);
        r.chip.pen(half, 0);
        r.irq(kIrqConfig);
        r.run(1000);
        CHECK(!r.s.status().attached && !r.s.status().bleMac);
        r.chip.pen(kMac, 43);
        r.irq(kIrqBleConnect | kIrqSoc);
        r.run(30);
        CHECK(r.s.status().attached && r.s.status().bleMac == kMac && r.s.status().penSoc == 43);
        Rig zero;                                      // a pen whose address has a zero half charges on all the same
        zero.dock(true);
        zero.run(100);
        zero.chip.pen(half, 43);
        zero.irq(kIrqBleConnect | kIrqSoc);
        zero.run(30000);
        CHECK(zero.s.status().attached && zero.s.status().bleMac == half && zero.chip.transmitting);
    }
}

void bounce()
{
    gCase = "bounce";
    Rig r;
    r.run(50);
    for (unsigned i = 0; i < 10; ++i) { r.dock(i % 2 == 0); r.run(10); }
    r.run(100);
    CHECK(r.log.empty());                              // it came to rest without a pen: never powered
}

void removal()
{
    gCase = "removal";
    Rig r;
    r.charging();
    r.dock(false);
    r.run(60);
    CHECK((r.log == Log{"tx off", "enable 0", "rail off"}));
    CHECK(r.s.status().phase == Phase::Undocked && !r.s.status().attached && r.s.status().penSoc == -1 && !r.s.status().bleMac);
    // Put on the wrong way round it is not a seat.
    r.log.clear();
    r.hall[kHallN3] = r.hall[kHallS3] = true;
    r.event = true;
    r.run(200);
    CHECK(r.log.empty());
    // Taken away while the rail is still coming up: the transmitter is never enabled and the rail goes.
    Rig q;
    q.run(50);
    q.dock(true);
    q.run(22);
    CHECK(q.s.status().phase == Phase::SupplyOn);
    q.s.step(q.now + 40, q.link.snapshot(), false);
    q.hall[kHallN3] = false;
    q.s.step(q.now + 41, q.link.snapshot(), true);
    q.now += 70;
    q.woken = true;
    q.run(100);
    CHECK((q.log == Log{"rail off"} || q.log == Log{"rail on", "rail off"}));
    CHECK(q.s.status().phase == Phase::Undocked && !q.chip.railMv);
}

void protection()
{
    gCase = "protection";
    for (const uint32_t bit : {kIrqEpt, kIrqFod, kIrqCepTimeout}) {
        Rig r;
        r.charging();
        r.irq(bit);
        r.run(60);
        CHECK((r.log == Log{"tx off", "enable 0", "rail off"}));
        CHECK(r.s.status().phase == Phase::Stopped && r.s.status().stopReason == StopReason::Protection && r.s.status().stopIrq == bit);
        CHECK(!r.s.status().attached && !r.s.status().charging);
        r.event = true;                                // a Hall edge with the pen still there does not lift it
        r.run(600000);
        CHECK(!r.chip.railMv && r.s.status().phase == Phase::Stopped);
        r.dock(false);
        r.run(50);
        r.log.clear();
        r.dock(true);
        r.run(100);
        CHECK((r.log == Log{"rail on", "enable 1", "tx on"}) && r.s.status().stopReason == StopReason::None);
    }
}

void full()
{
    gCase = "full";
    Rig r;
    r.charging(99);
    r.chip.pen(kMac, 0x80 | 100);
    r.irq(kIrqSoc);
    r.run(60);
    CHECK((r.log == Log{"tx off", "enable 0", "rail off"}));
    CHECK(r.s.status().full && r.s.status().attached && r.s.status().penSoc == 100 && r.s.status().stopReason == StopReason::Full);
    // 100 % without the bit: three minutes, on the timer alone.
    Rig q;
    q.charging(100);
    q.run(179000);
    CHECK(q.chip.transmitting && !q.s.status().full);
    q.run(1200);
    CHECK(!q.chip.railMv && q.s.status().full && q.s.status().phase == Phase::Stopped);
}

void noReceiver()
{
    gCase = "no receiver";
    Rig r;
    r.dock(true);
    r.run(19900);
    CHECK(r.chip.transmitting);
    r.log.clear();
    r.run(300);
    CHECK((r.log == Log{"tx off", "enable 0", "rail off"}) && r.s.status().stopReason == StopReason::NoReceiver);
}

void lostSupply()
{
    gCase = "lost supply";
    Rig r;
    r.charging();
    r.ready = false;                                   // a cable: PianoPower takes the rail itself
    r.run(2);
    CHECK(!r.chip.transmitting && !r.chip.enable && !r.s.status().attached && r.s.status().phase == Phase::WaitReady);
    CHECK(r.s.status().docked);                        // still on the edge: what the touch side goes by (piano-pen/PenSession.h)
    r.run(600000);
    CHECK((r.log == Log{"rail lost", "enable 0"}));
    r.log.clear();
    r.ready = true;                                    // the cable leaves: the same pen charges on
    r.run(100);
    CHECK((r.log == Log{"rail on", "enable 1", "tx on"}));
    // The charger firmware restarts between two looks: ready again, but another generation.
    r.log.clear();
    r.pd = 2;
    r.run(100);
    CHECK(r.log.size() >= 5 && r.log[0] == "tx off" && r.log[1] == "enable 0" && r.log.back() == "tx on");
}

void faults()
{
    gCase = "faults";
    Rig dead;
    dead.chip.dead = true;
    dead.dock(true);
    dead.run(200);
    CHECK((dead.log == Log{"rail on", "enable 1", "enable 0", "rail off"}));
    CHECK(dead.s.status().stopReason == StopReason::Bus && dead.s.status().lastError == sm8750i2c::kI2cNxio);
    Rig stuck;
    stuck.chip.handshakeStuck = true;
    stuck.dock(true);
    stuck.run(200);
    CHECK(stuck.s.status().stopReason == StopReason::Bus && !stuck.chip.railMv);
    Rig blank;
    blank.chip.version = 0;
    blank.dock(true);
    blank.run(200);
    CHECK(blank.s.status().stopReason == StopReason::Bus && !blank.chip.railMv && !blank.chip.enable);
    Rig refused;
    refused.answer = SupplyStatus::Refused;
    refused.dock(true);
    refused.run(200);
    CHECK(refused.log.empty() && refused.s.status().stopReason == StopReason::Supply && refused.s.status().supplyErrors == 1);
    // It dies while it transmits: the enable line and the rail still go.
    Rig r;
    r.charging();
    r.chip.dead = true;
    r.chip.latched = true;
    r.run(60);
    CHECK((r.log == Log{"enable 0", "rail off"}) && r.s.status().stopReason == StopReason::Bus);
}

// The stock driver's three looks for the chip, 20, 40 and 60 ms after the enable line. The first answer starts it.
void looks()
{
    gCase = "looks";
    const Log started = {"rail on", "enable 1", "tx on"};
    for (const uint32_t startMs : {0u, 20u, 21u, 40u, 41u, 60u}) {
        Rig r;
        r.startMs = startMs;
        r.dock(true);
        r.run(200);
        const int32_t answer = startMs <= 20 ? 20 : startMs <= 40 ? 40 : 60;
        CHECK(r.log == started && r.s.status().phase == Phase::Running && r.s.status().charging);
        CHECK(r.s.status().answerMs == answer && r.s.status().stopReason == StopReason::None && !r.s.status().lastError);
    }

    Rig never;
    never.startMs = 61;
    never.dock(true);
    while (!never.chip.enable && never.now < 2000) never.run(1);
    never.run(uint32_t(never.enabledAt + 60 - never.now));
    CHECK(never.reads == 2 && never.chip.enable && never.chip.railMv == 6500 && never.s.status().phase == Phase::EnableSettle);
    never.run(1);                                       // the third silent look: the enable line at once, the rail with PianoPower's answer
    CHECK(never.reads == 3 && !never.chip.enable && never.s.status().phase == Phase::Stopped);
    never.run(20);
    CHECK((never.log == Log{"rail on", "enable 1", "enable 0", "rail off"}) && !never.chip.railMv);
    CHECK(never.s.status().stopReason == StopReason::Bus && never.s.status().lastError == sm8750i2c::kI2cNxio && never.s.status().answerMs == -1);
    never.run(5000);
    CHECK(never.reads == 3 && never.delay == Session::kIdle && never.log.size() == 4);   // no look after that
    // Seated again: three looks of its own.
    never.dock(false);
    never.run(100);
    never.startMs = 50;
    never.log.clear();
    never.dock(true);
    never.run(200);
    CHECK(never.log == started && never.s.status().answerMs == 60);

    // Taken away between two looks: off at once, and nobody looks again.
    Rig lifted;
    lifted.chip.dead = true;
    lifted.dock(true);
    while (!lifted.reads && lifted.now < 2000) lifted.run(1);
    lifted.hall[kHallN3] = false;
    lifted.event = true;
    lifted.run(200);
    CHECK((lifted.log == Log{"rail on", "enable 1", "enable 0", "rail off"}) && !lifted.chip.railMv && lifted.reads <= 2);
    CHECK(lifted.s.status().phase == Phase::Undocked && lifted.s.status().stopReason == StopReason::None && lifted.s.status().answerMs == -1);

    // A cable between two looks: off, and three looks of its own once the cable has gone.
    Rig cable;
    cable.startMs = 30;
    cable.dock(true);
    while (!cable.reads && cable.now < 2000) cable.run(1);
    cable.ready = false;
    cable.run(100);
    CHECK(cable.reads == 1 && !cable.chip.enable && !cable.chip.railMv && cable.s.status().phase == Phase::WaitReady);
    cable.log.clear();
    cable.ready = true;
    cable.run(200);
    CHECK(cable.log == started && cable.s.status().answerMs == 40);

    // Another error than "nobody answered" is a look without success too, as in the stock driver.
    Rig held;
    held.busyReads = 1;
    held.dock(true);
    held.run(200);
    CHECK(held.log == started && held.s.status().answerMs == 40 && !held.s.status().lastError);
    Rig stuck;
    stuck.busyReads = 3;
    stuck.dock(true);
    stuck.run(200);
    CHECK((stuck.log == Log{"rail on", "enable 1", "tx off", "enable 0", "rail off"}) && !stuck.chip.railMv);
    CHECK(stuck.s.status().stopReason == StopReason::Bus && stuck.s.status().lastError == sm8750i2c::kI2cBusy && stuck.s.status().answerMs == -1);
}

void sleep()
{
    gCase = "sleep";
    Rig r;
    r.charging();
    r.s.beginSuspend(r.link.snapshot());
    CHECK(!r.s.sleepAckReady() && !r.chip.enable && !r.chip.transmitting);
    r.woken = true;
    r.run(20);
    CHECK(r.s.sleepAckReady() && (r.log == Log{"tx off", "enable 0", "rail off"}));
    r.dock(false);                                     // moves while asleep are not acted on
    r.dock(true);
    r.run(1000);
    CHECK(!r.chip.railMv && r.s.status().docked);
    r.log.clear();
    r.s.resume();
    r.woken = true;
    r.run(1);
    CHECK(r.s.status().docked && !r.s.status().attached);   // no moment without the dock in the first look after a sleep
    r.run(100);
    CHECK((r.log == Log{"rail on", "enable 1", "tx on"}));
    // Without a rail there is nothing to wait for.
    Rig idle;
    idle.run(50);
    idle.s.beginSuspend(idle.link.snapshot());
    CHECK(idle.s.sleepAckReady());
    // The pen left just before: sleep waits for the drop already on its way.
    Rig late;
    late.charging();
    late.dock(false);
    late.run(21);
    CHECK(late.chip.railMv && !late.chip.enable);
    late.s.beginSuspend(late.link.snapshot());
    CHECK(!late.s.sleepAckReady());
    late.woken = true;
    late.run(20);
    CHECK(late.s.sleepAckReady() && !late.chip.railMv);
    // A sleep called off before the rail is down.
    Rig off;
    off.charging();
    off.s.beginSuspend(off.link.snapshot());
    off.s.resume();
    off.woken = true;
    off.run(150);
    CHECK((off.log == Log{"tx off", "enable 0", "rail off", "rail on", "enable 1", "tx on"}));
    // Full before the sleep: a fresh look after it.
    Rig f;
    f.charging(0x80 | 100);
    CHECK(f.s.status().phase == Phase::Stopped);
    f.s.beginSuspend(f.link.snapshot());
    f.woken = true;
    f.run(20);
    f.s.resume();
    f.woken = true;
    f.run(100);
    CHECK(f.chip.transmitting && !f.s.status().full);
}

void bridge()
{
    gCase = "bridge";
    PenLinkBridge b;
    const uint32_t early = b.submit(true);
    CHECK(b.nextAction().notify && b.doneSeq == early && b.status == SupplyStatus::NotReady);
    CHECK(b.onReset(1, true) && !b.onReset(1, true));
    const uint32_t on = b.submit(true);
    auto a = b.nextAction();
    CHECK(a.start && a.on && a.seq == on && !b.nextAction().start);
    const uint32_t off = b.submit(false);
    CHECK(b.nextAction().superseded);
    CHECK(b.finish(SupplyStatus::Superseded, 0) && b.doneSeq == on);
    a = b.nextAction();
    CHECK(a.start && !a.on && a.seq == off);
    CHECK(b.onReset(1, false) && b.inFlight);          // the way down outlives the readiness
    CHECK(b.finish(SupplyStatus::Ok, 0) && b.doneSeq == off && !b.doneOn && !b.finish(SupplyStatus::Ok, 0));
    b.onReset(1, true);
    (void)b.submit(true);
    (void)b.nextAction();
    CHECK(b.onReset(1, false) && !b.inFlight && b.status == SupplyStatus::NotReady);
    b.onReset(1, true);
    const uint32_t stale = b.submit(true);
    CHECK(b.onReset(2, true) && b.doneSeq == stale && b.status == SupplyStatus::NotReady && !b.nextAction().start);
}
}  // namespace

int main()
{
    wire(); decoding(); hallRule(); attach(); halfAddress(); bounce(); removal(); protection(); full(); noReceiver(); lostSupply(); faults(); looks(); sleep(); bridge();
    std::printf("pen_charger: %u checks, %u failures\n", gChecks, gFailed);
    return gFailed != 0;
}
