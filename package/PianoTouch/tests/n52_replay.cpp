// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host replay of PianoTouch::run through the real serve loop, production
// GENI driver, image parser, NT36532E protocol, THP and HID router. Only
// hardware, IOKit, the scheduler and the final report sink are simulated.
#include "n52_display_fixture.h"
#include "PianoDisplayFollow.h"
#include "Nt36532.h"
#include "Se2Bus.h"
#include "TouchPace.h"
#include "TouchPower.h"
#include "TouchNative.h"
#include "TouchTrackpad.h"
#include "TouchInject.h"
#include "PenEvents.h"
#include "../common/PianoIrq.h"
#include <cerrno>
#include <cstdlib>
#include <functional>
#include <memory>
#include <algorithm>
extern "C" {
#include "GeniSpi.h"
}
#if N52_CURRENT
#include "TouchWake.h"
#include "TouchDisplaySync.h"
#include "TouchSpiTiming.h"
struct touch_spi {};
static inline void touch_spi_set(touch_spi *, touch_spi_pin, int) { abort(); }
static inline uint32_t touch_spi_get(touch_spi *, touch_spi_pin) { abort(); }
static inline void touch_spi_barrier(touch_spi *) {}
static inline void touch_spi_pace(touch_spi *) {}
static inline void touch_spi_pace_queued(touch_spi *) {}
static inline void touch_spi_pace_loaded(touch_spi *, uint32_t) {}
static inline void touch_delay_us(unsigned) {}
#endif
using namespace pianotouch;
#include "chip.inc"
#include "args.inc"

static ChipModel chip;
struct EndPass {};
static std::function<void(unsigned, bool)> onWait;
static uint64_t clockMs;
static uint64_t nowMs() { return clockMs; }
static uint64_t nowUs() { return clockMs * 1000; }
static int piano_touch_stage;
static void stage(int n, const char *) { piano_touch_stage = n; }
static void IOSleep(unsigned ms) {
    // The NT36532E auto-copy poll sleeps 1 ms in the bootloader.
    // Only the old worker polls for frames at 1 ms while running.
    if (piano_touch_stage == 7 && chip.st == ChipModel::St::running && ms == 1) onWait(ms, false);
    clockMs += ms;
}
[[maybe_unused]] static void IODelay(unsigned) {}
static void note(const char *, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *, ...) {}
static void append(char *, size_t, size_t &, const char *, ...) {}
static const char *hex(const uint8_t *, unsigned, char *, size_t) { return ""; }
static bool kUnitCalibrationPresent = false;
static Calibration kUnitCalibration{};
static int kUnitInvertYOverride = -1;
[[maybe_unused]] static unsigned gDelayCalls;
static bool opened, latched, high, race, early, broken;
static unsigned opens, waits, samples, arms, writes, fullDuplex, rxOnly, idleResets;
static uint32_t generationCount;
[[maybe_unused]] static constexpr unsigned kCtl = 0, kIo = 4, kIntrCfg = 8, kIntrStatus = 12;
static constexpr unsigned kOe = 512, kEgpioPresent = 2048, kEgpioEnable = 4096;
struct Region { uintptr_t va = 1; OSObject *map = nullptr; };
struct Pin { Region page; unsigned ctl = 0, io = 0, intrCfg = 0; } gPin[kPins];
static uintptr_t pinVa(unsigned p) { return (p + 1) * 16; }
static void setCtl(unsigned, uint32_t) {}
static bool level(unsigned p) { if (p == kIrq) ++samples; return p == kIrq && high; }
[[maybe_unused]] static void drive(unsigned, bool) {}
[[maybe_unused]] static uint32_t rd32(uintptr_t a) { return a == pinVa(kIrq) + kIntrStatus && latched; }
static void wr32(uintptr_t a, uint32_t v) { if (a == pinVa(kIrq) + kIntrStatus && !v) latched = false; }
[[maybe_unused]] static void dsb() {}
namespace pianoirq { namespace {
unsigned wakeLogMs() { return 60000; }
struct Waiter {
    uint32_t n = 0;
    uint32_t now() const { return n; }
    void kick() { ++n; }
    bool wait(uint32_t seen, unsigned ms = 60000, bool = true) {
        if (seen == n) onWait(ms, false);
        return seen != n;
    }
};
namespace tlmm {
struct Shared { unsigned state = 1, gpio1[1]{}, claimed = 0; } table;
struct Pin {
    Shared *s = &table;
    unsigned slot = 0, armed = 1, masked = 0;
    uintptr_t page = 0;
    bool ok = false;
    bool live() const { return ok && s->state == 1; }
    unsigned gen() const { return generationCount; }
    void latchOnly(uintptr_t va, Trigger, bool) { page = va; }
    bool open(const char *, unsigned gpio, uintptr_t va, Trigger t, char *, size_t, bool keep) {
        assert(gpio == 162 && t == Trigger::rising && keep);
        page = va;
        s->claimed = 1;
        s->gpio1[slot] = gpio + 1;
        ++opens;
        return opened = ok = true;
    }
    bool latched() const { return ::latched; }
    void clear() { ::latched = false; }
    void mask() {}
    void arm() {
        ++arms;
        if (race) { ::latched = true; race = false; }
    }
    void wakeWaiter() {}
    bool wait(uint32_t seen, unsigned ms, const Waiter &w, unsigned control) {
        if (gen() == seen && control == w.now()) onWait(ms, true);
        return seen != gen() || control != w.now();
    }
};
}
}}
namespace pianodark {
[[maybe_unused]] constexpr unsigned kSlotTouch = 0, kTouchMutedMs = 1000;
[[maybe_unused]] unsigned backoffMs(unsigned ms, bool, unsigned) { return ms; }
}
namespace pianopower {
struct DarkPoller {
    void start(unsigned, void (*)(void *), void *) {}
    bool active() const { return false; }
    void stop() {}
};
}
static const auto image = syntheticImage(true, 52);
static const uint8_t *piano_touch_firmware_boe = image.data(), *piano_touch_firmware_csot = image.data();
static const size_t piano_touch_firmware_boe_size = image.size(), piano_touch_firmware_csot_size = image.size();

// Model the GENI DMA doorbells and a Novatek slave. A fragmented command
// leaves the slave selected with the same byte offset for the next command.
static uint8_t txDma[65536], rxDma[65536];
static unsigned reg[0x1000 / 4];
static bool selected, prearm, dropSummary;
static std::function<void()> blankDuringDma;
static uint32_t wrapper(void *, uint32_t) { return 0x40010000; }
static uint32_t seRd(void *, uint32_t r) {
    if (r == GENI_FW_REVISION_RO) return GENI_PROTO_SPI << GENI_FW_PROTO_SHIFT;
    if (r == SE_HW_PARAM_0) return (32u << 24) | (16u << 16);
    return reg[r / 4];
}
static Region gSe;
static void seWr(void *, uint32_t r, uint32_t v) {
    reg[r / 4] = v;
    if (r == SE_DMA_TX_IRQ_CLR) reg[SE_DMA_TX_IRQ_STAT / 4] &= ~v;
    if (r == SE_DMA_RX_IRQ_CLR) reg[SE_DMA_RX_IRQ_STAT / 4] &= ~v;
    if (r != SE_DMA_TX_LEN && r != SE_DMA_RX_LEN) return;
    const unsigned cmd = reg[SE_GENI_M_CMD0 / 4], op = cmd >> GENI_M_OPCODE_SHIFT;
    if (op == GENI_M_CMD_TX_RX && r == SE_DMA_RX_LEN) return;
    if (op == GENI_M_CMD_TX_RX) ++fullDuplex;
    if (op == GENI_M_CMD_RX_ONLY) ++rxOnly;
    if (!selected) chip.begin();
    for (unsigned i = 0; i < v; ++i) {
        if (op != GENI_M_CMD_TX_ONLY) rxDma[i] = chip.out(chip.in.size());
        chip.take(op == GENI_M_CMD_RX_ONLY ? 0 : txDma[i]);
    }
    selected = cmd & GENI_M_PARAM_FRAGMENTATION;
    if (!selected) {
        if (!chip.reading && chip.base == kSwrst && chip.in[1] == 0xaa) ++idleResets;
        if (!chip.reading && chip.base == kBootRdy && !opened) early = false;
        if (broken && !chip.reading && chip.base == kIlmGolden) chip.in[1] ^= 1;
        chip.end();
        if (dropSummary && chip.bootChecks == 2) pianoirq::tlmm::table.state = 0;
        if (prearm && chip.reading && chip.base == chip.eventBuf() + kEvHostCmd && chip.hostCmds.size() == 3) {
            prearm = false;
            chip.produce(3, [](unsigned, unsigned) { return 0; });
            latched = true;
        }
        if (blankDuringDma && chip.reading && chip.base == chip.eventBuf()) blankDuringDma();
        ++writes;
    }
    if (op != GENI_M_CMD_RX_ONLY) {
        reg[SE_DMA_TX_LEN_IN / 4] = v;
        reg[SE_DMA_TX_IRQ_STAT / 4] = GENI_DMA_DONE;
    }
    if (op != GENI_M_CMD_TX_ONLY) {
        reg[SE_DMA_RX_LEN_IN / 4] = v;
        reg[SE_DMA_RX_IRQ_STAT / 4] = GENI_DMA_DONE;
    }
}

using wait_result_t = int;
#if N52_CURRENT
static Region gGcc, gQup, gSmmu;
static constexpr int kIODirectionNone = 0;
struct IOBufferMemoryDescriptor : OSObject {
    static IOBufferMemoryDescriptor *withCapacity(unsigned cap, int) {
        assert(cap == kScreenReportBytes || cap == kMtMaxReport);
        return new IOBufferMemoryDescriptor;
    }
    void setLength(unsigned len) { assert(len == kScreenReportBytes || len <= kMtMaxReport); }
};
#else
using IOBufferMemoryDescriptor = OSObject;
#endif
#define OSTypeAlloc(type) new type
constexpr const char *kIOHIDBuiltInKey = "Built-In";
[[maybe_unused]] constexpr unsigned kIOServiceSynchronous = 0;
static OSBoolean *kOSBooleanTrue, *kOSBooleanFalse;
struct PianoTouchScreen : IOService {
    PianoTouchScreen() : IOService("PianoTouchScreen") {}
    bool init(void *) { return true; }
    bool attach(IOService *p) { setProvider(p); return true; }
    void detach(IOService *) {}
    bool start(IOService *) { return true; }
    void terminate(unsigned) {}
    void registerService() {}
    unsigned long long getRegistryEntryID() { return 1; }
};
struct PianoTouchMT : IOService {
    PianoTouchMT() : IOService("PianoTouchMT") {}
    bool init(void *) { return true; }
    bool attach(IOService *p) { setProvider(p); return true; }
    void detach(IOService *) {}
    bool start(IOService *) { return true; }
    void terminate(unsigned) {}
    void registerService() {}
    unsigned long long getRegistryEntryID() { return 2; }
};
struct Parent : IOService {
    Parent() : IOService("PianoTouch") {}
    using IOService::setProperty;
    void setProperty(const char *, uint64_t, unsigned) {}
    void messageClients(UInt32 type, const char *key) { (void)message(type, key); }
    void stop(IOService *) {}
    void PMstop() {}
};
// The pen's event service is only touched through its two calls the frame thread makes (none here: no pen service is published).
struct PianoPenService {
    uint32_t doubleClickMs() const { return 500; }
    void post(const stylus::PenEvent &) {}
};
static constexpr stylus::PenCalibration kUnitPenCalibration{};
constexpr const char *kPenScanProperty = "PianoPenScan", *kPenInUseProperty = "PianoPenInUse";
namespace pianoperf {
[[maybe_unused]] constexpr unsigned kTouch = 0;
struct InputNotifier { void notify(unsigned) {} };
}
namespace pianogpuboost {
struct InputBoostSender { void note() {} };
}
static pianoperf::InputNotifier gPerfInput;
static pianogpuboost::InputBoostSender gGpuBoost;
static unsigned contactBoosts;
extern "C" void piano_gpu_contact_begin(void) { ++contactBoosts; }
extern "C" void piano_dpu_display_input(void) {}
struct PianoTouch : Parent {
#include "fields.inc"
    uint32_t touchMode() const { return __atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE); }
    int setTouchMode(uint32_t mode, const char *why);
#if N52_CURRENT
    void stop(IOService *);
#endif
};
static void *IOMallocZeroData(size_t n) { return calloc(1, n); }
static void IOFreeData(void *p, size_t) { free(p); }
#define PIANO_TOUCH_LATENCY_HOLD 1
static int piano_cpuidle_latency_hold(unsigned) { return 0; }
static void piano_cpuidle_latency_release(int) {}
#if N52_CURRENT
static PianoTouch *gTouch;
static int gOidTouchInject, gOidTouchNative, gOidTouchMode;
static void sysctl_unregister_oid(int *) {}
#endif
#include "caller.inc"

bool PianoTouch::se2Clocked() { return true; }
bool PianoTouch::engineIdle() { return true; }
unsigned PianoTouch::pollLimit(uint32_t) const { return 100; }
void PianoTouch::pinsToGpio() { abort(); }
bool PianoTouch::gpioUp() { abort(); }
bool PianoTouch::busUp() { return geniUp(); }
bool PianoTouch::geniUp() {
    fBus = BusKind::geni;
    fSpi.se = {nullptr, seRd, seWr, nullptr};
    fSpi.wrapper = {nullptr, wrapper, nullptr, nullptr};
    fSpi.use_dma = 1;
    fSpi.dma = {nullptr, nullptr, nullptr, nullptr, txDma, rxDma, 1, 2, sizeof txDma};
    fChip.bus.maxWrite = 63 * 1024;
    fChip.bus.maxRead = kMaxFrame - 2;
    return !geni_spi_init(&fSpi) && !geni_spi_set_clock(&fSpi, 9600000, 19200000, 0);
}
bool PianoTouch::sendNative(const uint8_t *, const NativeSource &) { __atomic_add_fetch(&fNativeSent, 1u, __ATOMIC_RELAXED); return true; }
bool PianoTouch::sendTrackpad(const TrackpadFrame &, uint64_t, NativeOrigin) { __atomic_add_fetch(&fMtSent, 1u, __ATOMIC_RELAXED); return true; }
void PianoTouch::playInject(const MatrixConfig &) { abort(); }

static unsigned failures, passed;
static void check(const char *what, bool result) {
    printf("%s %s\n", result ? "PASS" : "FAIL", what);
    if (result) ++passed; else ++failures;
}

static void produce(bool finger = false, uint8_t signature = 1) {
    chip.produce(3, [=](unsigned r, unsigned c) {
        return finger && r >= 19 && r <= 21 && c >= 29 && c <= 31 ? (r == 20 && c == 30 ? 900 : 400) : 0;
    }, false, signature);
    latched = true;
    ++generationCount;
}

constexpr char uuidA[] = "00000000-0000-0000-0000-000000000001";
constexpr char uuidB[] = "00000000-0000-0000-0000-000000000002";
static bool bound(IOService *s, const char *uuid) {
    auto *value = s ? OSDynamicCast(OSString, s->getProperty("displayUUID")) : nullptr;
    return value && value->isEqualTo(uuid);
}

enum Scenario { idle, first, darkBoot, drop, storm, midRead, levelHigh, wake, coalesced, lostImage, retry, watchdog, interrupted, late, replace, coverClamshell, startupError };
static void replay(Scenario scenario) {
    contactBoosts = 0;
    host_iokit::reset();
    chip = {};
    early = true;
    clockMs = 1;
    selected = opened = latched = broken = false;
    high = scenario == levelHigh;
    race = scenario == idle;
    prearm = scenario == first;
    dropSummary = scenario == drop;
    pianoirq::tlmm::table.state = 1;
    blankDuringDma = {};
    opens = waits = samples = arms = generationCount = writes = fullDuplex = rxOnly = idleResets = 0;
    gArgs = {};
    gArgs.level = 2;
    gArgs.display = gArgs.baseline = gArgs.pollMs = gArgs.nativeAxes = gArgs.bus = 1;
    gArgs.mode = 2;
    gArgs.threshold = 200;
    gArgs.fastPeak = 400;
    gArgs.confirm = 2;
    gArgs.flip = 4;
    gArgs.cpuHoldUs = 2000;
    IOService panel("NativeGopDisplay"), replacement("NativeGopDisplay"), child("IOHIDEventService"), keyboard("PianoKeyboard");
    panel.setProperty("IOMFBUUID", uuidA);
    panel.setProperty(pianodisplay::kPowerKey, scenario != darkBoot);
    if (scenario != late) host_iokit::publishService(&panel);
    if (scenario == coverClamshell) host_iokit::publishService(&keyboard);
    PianoTouch t;
#if N52_CURRENT
    assert(t.watchDisplay());
#else
    gArgs.idleMs = 50;
    gArgs.irq = gArgs.irqStorm = 1;
    t.fScreenLock = IOLockAlloc();
    t.watchEventServices();
    if (panelDisplayUuid(t.fNativeUuid, sizeof t.fNativeUuid)) assert(t.publishNative(true));
    else t.fNativeDeferredMs = clockMs;
#endif
    t.fMatrix = static_cast<Matrix *>(calloc(1, sizeof(Matrix)));
    t.fChip.txBytes = 63 * 1024 + 8;
    t.fChip.rxBytes = kMaxFrame + 8;
    t.fChip.tx = static_cast<uint8_t *>(malloc(t.fChip.txBytes));
    t.fChip.rx = static_cast<uint8_t *>(malloc(t.fChip.rxBytes));
    t.fFrame = static_cast<uint8_t *>(malloc(kMaxFrame));
    if (scenario == startupError) broken = true;
    auto power = [&](bool lit) {
        panel.setProperty(pianodisplay::kPowerKey, lit);
        panel.messagePropertyChange(pianodisplay::kPowerKey);
    };
    auto hall = [&](unsigned open) {
        keyboard.setProp("piano-keyboard-hall", new OSNumber(open));
        keyboard.messagePropertyChange("piano-keyboard-hall");
    };
    unsigned before = 0, phase = 0;
    bool darkIdle = false, stopped = false;
    unsigned recovered = 0;
    bool blocked = false, cleared = false;
    auto finish = [] { throw EndPass{}; };
    onWait = [&](unsigned ms, bool armed) {
        assert(++waits < 5000);
        switch (scenario) {
        case idle:
            if (waits == 1) {
                check("TLMM published before boot-ready", early && opens == 1);
                check("drain/arm race consumed before blocking", t.fReads == 1 && armed);
                check("separate TX and RX doorbells", !fullDuplex && rxOnly);
            }
            if (ms == 60000 || waits == 4) {
                check("idle-low interrupt wait with no further reads", armed && ms == 60000 && t.fReads == 1 && !samples);
                finish();
            }
            clockMs += ms;
            break;
        case darkBoot:
            if (!phase++) {
                darkIdle = opened && !armed && !writes && !chip.bootChecks && ms == 60000;
                power(true);
            } else {
                check("initially dark panel defers all SPI until lit", darkIdle && armed && chip.bootChecks == 1);
                finish();
            }
            break;
        case first:
            check("boot packet drained before first arm", !prearm && armed && early &&
                  opens == 1 && arms == 1 && !latched && t.fGood == 1 && t.fReads == 1);
            finish();
            break;
        case storm:
            if (!phase) produce();
            else if (phase <= 32) latched = true;
            else if (phase == 33) {
                before = writes;
                darkIdle = !armed && ms == 32;
            } else {
                check("stale burst backs off then waits for an edge", darkIdle && armed && !samples &&
                      writes == before && t.fGood && t.fStale == 32 && !t.fNativeSent && !t.fStylus.packets);
                finish();
            }
            ++phase;
            clockMs += ms > 32 ? 12 : ms;
            break;
        case midRead:
            if (!phase++) {
                blankDuringDma = [&] { power(false); };
                produce();
            } else {
                check("blank during DMA discards the completed frame", !armed && t.fReads == 1 &&
                      !t.fGood && !t.fStylus.packets && !t.fNativeSent && ms == 60000);
                finish();
            }
            break;
        case levelHigh:
            if (waits == 2) {
                check("unlatched high level never authorizes SPI", !samples && !t.fReads);
                finish();
            }
            clockMs += 500;
            break;
        case late:
            if (!phase++) {
                clockMs += 61000;
            } else if (phase == 2) {
                check("never publish unbound after 60s", !t.fScreen);
                host_iokit::publishService(&panel);
            } else {
                check("late UUID notification publishes immediately", bound(t.fScreen, uuidA));
                finish();
            }
            break;
        case replace:
            if (!phase++) {
                child.setProvider(t.fScreen);
                host_iokit::publishService(&child);
                assert(bound(&child, uuidA));
                replacement.setProperty("IOMFBUUID", uuidB);
                replacement.setProperty(pianodisplay::kMessagesKey, true);
                host_iokit::publishService(&replacement);
            } else {
                check("marked panel rebinds screen and event child", bound(t.fScreen, uuidB) && bound(&child, uuidB));
                finish();
            }
            break;
        case coverClamshell: {
            // External monitor connected: panel stays lit (kOn) while magnetic keyboard cover closes (hall=0),
            // cancelling live touch and sleeping controller; opening cover (hall=1) reloads SRAM and resumes touch.
            const unsigned down = kProbeFrames + kRefFrames + 3;
            if (phase < down) {
                produce(phase >= down - 3);
                ++phase;
                clockMs += 12;
            } else if (phase == down) {
                assert(t.fNative.downs == 1 && !nativeIdle(t.fNative));
                assert(contactBoosts == 1);
                hall(0);
                before = writes;
                latched = true;   // phantom contact from closed cover against glass must not be read
                ++phase;
                clockMs += 12;
            } else if (phase == down + 1) {
                darkIdle = !armed && writes == before && ms == 60000 && t.fMachine.phase == WakePhase::Asleep &&
                           t.fNative.cancels == 1 && nativeIdle(t.fNative) && nativeBalanced(t.fNative);
                hall(1);
                ++phase;
                clockMs += 50;
            } else if (phase == down + 2) {
                // Controller reloaded after cover opened; clear glass rearms, then fresh finger lands cleanly.
                assert(armed && chip.bootChecks == 2 && t.fMachine.wakes == 1 && t.fMachine.reloads == 1);
                produce();
                ++phase;
                clockMs += 12;
            } else if (phase < down + 6) {
                produce(true);
                ++phase;
                clockMs += 12;
            } else {
                check("closed cover sleeps lit panel touch, cancels contact and wakes cleanly",
                      darkIdle && armed && chip.bootChecks == 2 && t.fMachine.wakes == 1 && t.fMachine.reloads == 1 &&
                      contactBoosts == 2 && t.fNative.downs == 2 && t.fNative.cancels == 1 && nativeBalanced(t.fNative));
                finish();
            }
            break;
        }
        case drop: case wake: case coalesced: case lostImage: case retry:
            if (!phase++) {
                power(false);
                if (scenario == coalesced) power(true);
                before = writes;
                latched = true;  // stale edge, leave the passive FWINFO and reset state intact
                clockMs += 300;
            } else if (scenario == coalesced) {
                check("off/on pair during one pass still restores", chip.bootChecks == 2 && !t.fReads);
                finish();
            } else if (phase == 2) {
                darkIdle = !armed && writes == before && ms == 60000;
                if (scenario == lostImage) {
                    chip.mem.clear();
                    chip.st = ChipModel::St::rom;
                }
                broken = scenario == retry;
                power(true);
            } else if (scenario == retry && phase == 3) {
                if (ms != 1500 || !chip.bootFails || armed) {
                    check("CRC failure masked until retry", false);
                    finish();
                }
                broken = false;
                clockMs += ms;
            } else {
                const bool clean = !t.fReads && !t.fNativeSent && !t.fStylus.packets && !latched;
                if (scenario == drop)
                    check("summary tripped during upload stays masked", chip.bootChecks == 2 && clean && !armed && ms == 20);
                else if (scenario == retry)
                    check("CRC failure masked until retry", chip.bootFails && armed && chip.st == ChipModel::St::running && clean);
                else if (scenario == wake) {
                    check("no dark polling or transfers", darkIdle);
                    check("stale reset metadata cannot skip SRAM", chip.bootChecks == 2 && chip.hostCmds.size() == 6 && clean && armed);
                } else check("lost firmware restored before rearm", armed && chip.bootChecks == 2 && clean);
                finish();
            }
            break;
        case watchdog: case interrupted: {
            // Learn a real reference, start a touch, repeat its counter and
            // present FD/FE transport blocks over an otherwise valid packet.
            const unsigned down = kProbeFrames + kRefFrames + 3;
            if (recovered) {
                if (recovered == 1) {
                    blocked = t.fRearm.waiting && t.fNative.downs == 1;
                    produce();
                } else if (recovered == 2) {
                    cleared = !t.fRearm.waiting && t.fNative.downs == 1;
                    produce(true);
                } else {
                    check("held finger blocked until clear then one fresh down",
                          chip.bootChecks == 2 && blocked && cleared && t.fNative.downs == 2 &&
                          t.fNative.cancels == 1 && nativeBalanced(t.fNative) && !t.fStylus.packets);
                    finish();
                }
                ++recovered;
            } else if (phase < down) produce(phase >= down - 3);
            else if (phase == down) {
                assert(t.fNative.downs == 1);
                before = t.fNativeSent;
                latched = true;
            } else if (phase == down + 1) {
                assert(t.fNativeSent == before);
                produce(false, 0xfd);
            } else if (phase <= down + 4) {
                produce(false, scenario == interrupted && phase == down + 3 ? 1 : 0xfe);
            } else if (scenario == interrupted && phase <= down + 7) {
                assert(chip.bootChecks == 1);
                produce(false, 0xfe);
            } else if (ms != 2 || armed || chip.bootChecks > 1) {
                const bool ok = armed && chip.bootChecks == 2 && idleResets == 1 && t.fNative.cancels == 1 &&
                    nativeBalanced(t.fNative) && t.fNative.downs == 1 &&
                    !t.fStylus.packets && t.fNativeSent == before + 2 && t.fRearm.waiting;
                check(scenario == watchdog ? "four watchdog reports cancel once and restore" :
                      "valid THP interrupts a watchdog run", ok);
                if (scenario == interrupted) finish();
                recovered = 1;
                produce(true);
            }
            ++phase;
            clockMs += 12;
            break;
        }
        case startupError: abort();
        }
    };
    try { t.run(); } catch (EndPass &) { stopped = true; }
    assert(stopped == (scenario != startupError));
#if N52_CURRENT
    t.releaseTouch();
#else
    if (t.fPublished) t.fPublished->remove();
    OSSafeReleaseNULL(t.fScreen);
    IOLockFree(t.fScreenLock);
    t.freeFrameBuffers();
#endif
    if (scenario == startupError)
        check("failed boot leaves dispatcher and releases slot", opens == 1 && !pianoirq::tlmm::table.claimed &&
              !panel.interestCount() && !host_iokit::liveNotifiers && !host_iokit::liveLocks);
#if N52_CURRENT
    assert(!host_iokit::liveNotifiers && !host_iokit::liveLocks);
#endif
}
int main() {
    setbuf(stdout, nullptr);
    for (auto s : {idle, first, darkBoot, drop, storm, midRead, levelHigh, wake, coalesced, lostImage, retry, watchdog, interrupted, late, replace, coverClamshell, startupError}) replay(s);
    printf("N52 real caller: %u passed, %u failed\n", passed, failures);
    return failures ? 1 : 0;
}
