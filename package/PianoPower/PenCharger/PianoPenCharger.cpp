// SPDX-License-Identifier: BSD-2-Clause-Patent
// Piano's pen charger: the Southchip SC96231 transmitter under the edge where the pen is held.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/board/erhai/pen-charger/ErhaiPenCharger.cpp (each imported revision in UPSTREAM).
// Kept: one thread that owns the state machine (PenChargerSession.h), the software I2C bus, the control lines and the
// interrupts; the sleep notification acknowledged once the coil and its rail are down; the "PenCharger" dictionary, at most
// once a second but at once when a pen comes or goes, with a property-change message then; the ordered teardown.
// Changed for Piano: SC96231 and its two lines instead of the CPS8601 and its four; the Hall sensors, each with its own
// interrupt slot moving one wake-up word (PianoIrq.h); the lid's changes from the root domain, whose pin is PianoKeyboard's;
// the rail through PenLink.h's on/off request. It is a personality of the PianoPower kext, as both ends of that link are.
// No register of the chip's limits, firmware or calibration is written (Sc96231Regs.h lists every register used).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <PianoIrq.h>
#include "PenBoard.h"
#include "PenChargerSession.h"
#include "PenLink.h"
#include "PenPins.h"

namespace pianopen {
namespace {

constexpr uint32_t kSleepAckUs = 5000000u;    // the donor's sleep budget; the rail's way down is three requests of at most 1 s
constexpr uint32_t kTelemetryMs = 1000u;

struct Props {
    OSDictionary *dict = OSDictionary::withCapacity(24);
    ~Props() { OSSafeReleaseNULL(dict); }
    void num(const char *key, uint64_t value, unsigned bits = 32)
    {
        OSNumber *n = OSNumber::withNumber(value, bits);
        if (dict && n) dict->setObject(key, n);
        OSSafeReleaseNULL(n);
    }
    void text(const char *key, const char *value)
    {
        OSString *s = OSString::withCString(value);
        if (dict && s) dict->setObject(key, s);
        OSSafeReleaseNULL(s);
    }
    void flag(const char *key, bool value)
    {
        if (dict) dict->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);
    }
    void publish(IOService *service, const char *key)
    {
        if (dict) service->setProperty(key, dict);
    }
};

struct Telemetry {
    Status status{};
    bool irqLive = false;
    uint32_t i2cErrors = 0;
    int32_t i2cLast = 0;

    bool operator==(const Telemetry &o) const
    {
        return status == o.status && irqLive == o.irqLive && i2cErrors == o.i2cErrors && i2cLast == o.i2cLast;
    }
    bool operator!=(const Telemetry &o) const { return !(*this == o); }
};

// The pins with an interrupt: the chip's, the six Hall sensors, the keyboard folded back.
constexpr unsigned kChipPin = 0, kHallPin = 1, kKeyboardBackPin = kHallPin + kHalls, kPins = kKeyboardBackPin + 1;
constexpr unsigned pinGpio(unsigned i)
{
    return i == kChipPin ? kIrqGpio : i == kKeyboardBackPin ? kKeyboardBackGpio : kHallGpios[i - kHallPin];
}

}  // namespace
}  // namespace pianopen

using namespace pianopen;

class PianoPenCharger : public IOService {
    OSDeclareDefaultStructors(PianoPenCharger)
    // Worker-thread state.
    I2cBus bus;
    Gpio enableGpio, lowPowerGpio, lidGpio, pins[kPins];
    pianoirq::tlmm::Pin irqs[kPins] = {};
    pianoirq::Waiter own{};
    volatile uint32_t *word = nullptr;
    Session *session = nullptr;
    bool hardwareOk = false;
    Telemetry published{};
    uint64_t publishedAt = 0;
    bool hasPublished = false;
    bool publishPending = false;

    // Shared handoff state under lock.
    IOLock *lock = nullptr;
    bool quit = false, finished = false, threadStarted = false;
    bool wantSleep = false, wantResume = false, lidMoved = false;
    void *sleepRef = nullptr;
    IONotifier *sleepNotifier = nullptr, *lidNotifier = nullptr;

    static void entry(void *self, wait_result_t) { static_cast<PianoPenCharger *>(self)->run(); }
    static void wakeEntry(void *self) { static_cast<PianoPenCharger *>(self)->kick(); }
    static IOReturn sleepEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    static IOReturn lidEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    void kick() { pianoirq::kick(__atomic_load_n(&word, __ATOMIC_ACQUIRE)); }
    void run();
    void setUp();
    void tearDown();
    void telemetry(uint64_t now);
    void ackSleepIfReady();
    Hardware hardware();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
};
OSDefineMetaClassAndStructors(PianoPenCharger, IOService)

Hardware PianoPenCharger::hardware()
{
    return {this,
        [](void *ctx, uint16_t reg, uint8_t *data, unsigned n) {
            return readRegs(static_cast<PianoPenCharger *>(ctx)->bus, kI2cAddress, reg, data, n);
        },
        [](void *ctx, uint16_t reg, const uint8_t *data, unsigned n) {
            return writeRegs(static_cast<PianoPenCharger *>(ctx)->bus, kI2cAddress, reg, data, n);
        },
        [](void *ctx, bool high) { static_cast<PianoPenCharger *>(ctx)->enableGpio.set(high); },
        [](void *ctx) {
            auto *self = static_cast<PianoPenCharger *>(ctx);
            bool hall[kHalls];
            for (unsigned i = 0; i < kHalls; ++i) hall[i] = !self->pins[kHallPin + i].high();
            return hallDocked(hall, !self->lidGpio.high(), !self->pins[kKeyboardBackPin].high());
        },
        [](void *ctx) {
            auto *self = static_cast<PianoPenCharger *>(ctx);
            self->irqs[kChipPin].clear();
            self->irqs[kChipPin].arm();
        },
        [](void *ctx) { static_cast<PianoPenCharger *>(ctx)->irqs[kChipPin].mask(); },
        [](void *, bool on) { return piano_power_pen_supply_request(on); }};
}

IOReturn PianoPenCharger::sleepEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t)
{
    auto *self = static_cast<PianoPenCharger *>(target);
    auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
    const bool sleep = type == kIOMessageSystemWillSleep;
    // Never vetoes kIOMessageCanSystemSleep: idle sleep proceeds.
    if (!sleep && type != kIOMessageSystemWillNotSleep && type != kIOMessageSystemWillPowerOn && type != kIOMessageSystemHasPoweredOn)
        return kIOReturnSuccess;
    IOLockLock(self->lock);
    self->wantSleep = sleep;
    self->wantResume = !sleep;
    void *stale = self->sleepRef;
    self->sleepRef = nullptr;
    if (sleep && note && note->powerRef) {
        self->sleepRef = note->powerRef;
        note->returnValue = kSleepAckUs;
    }
    IOLockUnlock(self->lock);
    if (stale) acknowledgeSleepWakeNotification(stale);
    self->kick();
    return kIOReturnSuccess;
}

// The keyboard folded over the front changes what Hall S4 means; its pin's interrupt is PianoKeyboard's.
IOReturn PianoPenCharger::lidEntry(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    if (type != kIOPMMessageClamshellStateChange) return kIOReturnUnsupported;
    auto *self = static_cast<PianoPenCharger *>(target);
    IOLockLock(self->lock);
    self->lidMoved = true;
    IOLockUnlock(self->lock);
    self->kick();
    return kIOReturnSuccess;
}

void PianoPenCharger::setUp()
{
    Props probe;
    const bool busOk = bus.map(kTlmm, kI2cPins);
    if (busOk) bus.take(i2cTiming(sm8750i2c::kStandardModeNs));
    bool pinsOk = enableGpio.open(kTlmm, kEnableGpio) && lowPowerGpio.open(kTlmm, kLowPowerGpio) && lidGpio.open(kTlmm, kKeyboardFrontGpio);
    for (unsigned i = 0; i < kPins; ++i) pinsOk = pins[i].open(kTlmm, pinGpio(i)) && pinsOk;
    if (!busOk || !pinsOk) probe.text("pins", "a TLMM page does not map");
    if (pinsOk) {
        enableGpio.snapshot();
        enableGpio.takeOutput(false);
        lowPowerGpio.snapshot();
        lowPowerGpio.takeOutput(true);
        bool irqOk = true;
        for (unsigned i = 0; i < kPins && irqOk; ++i) {
            pins[i].snapshot();
            pins[i].takeInput();
            char why[160] = {};
            irqOk = irqs[i].open("PianoPenCharger", pinGpio(i), reinterpret_cast<uintptr_t>(pins[i].regs),
                                 i == kChipPin ? pianoirq::tlmm::Trigger::falling : pianoirq::tlmm::Trigger::both, why, sizeof why);
            if (!irqOk) {
                probe.text("irq", why);
                break;
            }
            irqs[i].follow(irqs[kChipPin]);
        }
        if (irqOk) {
            __atomic_store_n(&word, &irqs[kChipPin].s->gen[irqs[kChipPin].slot], __ATOMIC_RELEASE);
            // Armed before the session's first look: an edge from here on is seen again.
            for (unsigned i = kHallPin; i < kPins; ++i) irqs[i].arm();
        }
        if (busOk && irqOk) session = new Session(hardware());
        hardwareOk = session != nullptr;
    }
    probe.flag("ready", hardwareOk);
    probe.publish(this, "PenChargerProbe");
    IOLog("PianoPenCharger: %s (i2c %s, lines %u)\n", hardwareOk ? "ready" : "unavailable", busOk ? "ok" : "failed", bus.idle);
}

void PianoPenCharger::telemetry(uint64_t now)
{
    Telemetry t{};
    t.status = session->status();
    t.irqLive = irqs[kChipPin].live();
    t.i2cErrors = bus.errors;
    t.i2cLast = bus.last;
    // Lifted, laid down or identified: told at once. The rest waits its turn.
    const bool penMoved = !hasPublished || t.status.docked != published.status.docked || t.status.attached != published.status.attached;
    publishPending = !hasPublished || t != published;
    if (!publishPending || (!penMoved && now < publishedAt + kTelemetryMs)) return;
    const Status &s = t.status;
    Props p;
    p.text("Phase", phaseName(s.phase));
    p.flag("Docked", s.docked);
    p.flag("Attached", s.attached);
    p.flag("Charging", s.charging);
    p.flag("Full", s.full);
    p.text("StopReason", stopReasonName(s.stopReason));
    p.num("StopIrq", s.stopIrq);
    p.num("FirmwareVersion", s.fwVersion);
    if (s.penSoc >= 0) p.num("PenSOC", uint64_t(s.penSoc));
    if (s.bleMac) {
        char mac[18];
        formatBleMac(s.bleMac, mac);
        p.text("BleMacAddress", mac);
    }
    p.num("LastIrq", s.lastIrq);
    p.num("IrqCount", s.irqCount, 64);
    p.flag("IrqLive", t.irqLive);
    p.num("SupplyErrors", s.supplyErrors);
    p.num("LastError", uint64_t(int64_t(s.lastError)), 64);
    if (s.answerMs >= 0) p.num("ChipAnswerMs", uint64_t(s.answerMs));
    p.num("I2CErrors", t.i2cErrors);
    p.num("I2CLast", uint64_t(int64_t(t.i2cLast)), 64);
    p.publish(this, "PenCharger");
    published = t;
    publishedAt = now;
    hasPublished = true;
    publishPending = false;
    if (penMoved) messageClients(kIOMessageServicePropertyChange, const_cast<char *>("PenCharger"));
}

void PianoPenCharger::ackSleepIfReady()
{
    if (!session->sleepAckReady()) return;
    IOLockLock(lock);
    void *ref = sleepRef;
    sleepRef = nullptr;
    IOLockUnlock(lock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

void PianoPenCharger::run()
{
    setUp();
    if (hardwareOk) {
        piano_power_pen_attach(wakeEntry, this);
        sleepNotifier = registerSleepWakeInterest(sleepEntry, this);
        if (IOPMrootDomain *root = getPMRootDomain()) lidNotifier = root->registerInterest(gIOGeneralInterest, lidEntry, this, nullptr);
    }
    while (hardwareOk) {
        const uint32_t seen = pianoirq::generation(word);
        IOLockLock(lock);
        const bool leaving = quit, doSleep = wantSleep, doResume = wantResume;
        bool event = lidMoved;
        wantSleep = wantResume = lidMoved = false;
        IOLockUnlock(lock);
        if (leaving) break;

        SupplyState supply = {};
        piano_power_pen_supply_state(&supply);
        if (doSleep) session->beginSuspend(supply);
        else if (doResume) session->resume();

        // The handler masked each pin it saw. The chip's stays masked while the session is not listening.
        for (unsigned i = 0; i < kPins; ++i) {
            if (i == kChipPin && session->status().phase != Phase::Running) continue;
            if (!irqs[i].latched()) continue;
            irqs[i].clear();
            irqs[i].arm();
            event = true;
        }
        const uint32_t nextMs = session->step(pianoirq::nowMs(), supply, event);
        ackSleepIfReady();
        const uint64_t now = pianoirq::nowMs();
        telemetry(now);
        if (nextMs == 0) continue;
        // Nothing timed in the dock, stopped or asleep: the thread waits for an interrupt or the link.
        uint32_t wait = nextMs;
        if (publishPending) {
            const uint64_t due = publishedAt + kTelemetryMs;
            const uint32_t left = due > now ? uint32_t(due - now) : 1;
            if (left < wait) wait = left;
        }
        pianoirq::waitFor(word, seen, wait, wait != Session::kIdle);
    }
    tearDown();
    IOLockLock(lock);
    void *ref = sleepRef;
    sleepRef = nullptr;
    finished = true;
    IOLockWakeup(lock, &finished, false);
    IOLockUnlock(lock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

void PianoPenCharger::tearDown()
{
    if (sleepNotifier) sleepNotifier->remove();
    if (lidNotifier) lidNotifier->remove();
    sleepNotifier = lidNotifier = nullptr;
    if (session) {
        SupplyState supply = {};
        piano_power_pen_supply_state(&supply);
        // The coil goes off here and its rail is asked for down; PianoPower finishes that without this driver.
        session->beginSuspend(supply);
        piano_power_pen_detach();
    }
    for (unsigned i = 0; i < kPins; ++i) {
        if (irqs[i].ok) irqs[i].mask();
        pins[i].restore();
        pins[i].close();
    }
    enableGpio.restore();
    lowPowerGpio.restore();
    enableGpio.close();
    lowPowerGpio.close();
    lidGpio.close();
    bus.close();
}

bool PianoPenCharger::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    lock = IOLockAlloc();
    if (!lock) return false;
    word = &own.gen;
    thread_t thread = nullptr;
    if (kernel_thread_start(entry, this, &thread) != KERN_SUCCESS) return false;
    threadStarted = true;
    thread_set_thread_name(thread, "piano-pen-charger");
    thread_deallocate(thread);
    registerService();
    return true;
}

void PianoPenCharger::stop(IOService *provider)
{
    if (threadStarted) {
        IOLockLock(lock);
        quit = true;
        IOLockUnlock(lock);
        kick();
        IOLockLock(lock);
        while (!finished) IOLockSleep(lock, &finished, THREAD_UNINT);
        IOLockUnlock(lock);
        threadStarted = false;
    }
    IOService::stop(provider);
}

void PianoPenCharger::free()
{
    if (session) delete session;
    session = nullptr;
    if (lock) IOLockFree(lock);
    lock = nullptr;
    IOService::free();
}
