#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the native wait branches against a deterministic clock and fake XNU events."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
PACKAGE = ROOT / "package"


def between(path, start, end, after=""):
    source = (PACKAGE / path).read_text()
    start_at = source.index(start, source.index(after) if after else 0)
    return source[start_at:source.index(end, start_at)]


def fixture():
    shared = between("common/PianoIrq.h", "inline uint32_t generation(", "// One GIC SPI through ArmCpu.")
    wifi = "PianoWifi/PianoWifi.cpp"
    park = between(wifi, "gRestartWake.wait(seen);", "continue;", "bool PianoWifi::restartWait")
    wait = between(wifi, "WifiRestartWait wait;", "// A power-down that cannot be confirmed")
    restart = between(wifi, "if (next == WifiRestartWait::Idle || systemParkRequested",
                     "\n  }\n  if (__atomic", "bool PianoWifi::restartWait")
    printer = between(wifi, "void deferPrinter(", "void deferStart(")
    pressure = between(wifi, "void pressureWindow(", "void finishRadioStop(")
    apple80211 = (PACKAGE / "PianoWifi/PianoWifi80211.h").read_text()
    assert "if (powerSetAccepted) armAssociation();" in apple80211
    assert "fReportCall" not in apple80211
    association = between("PianoWifi/PianoWifi80211.h", "void PianoWifi80211::armAssociation()",
                          "void PianoWifi80211::associationDarkChanged(")
    cdsp = between("PianoCdsp/PianoCdsp.cpp", "uint32_t waitEvents(", "void ipccWrite(")
    dpu_watch = between("PianoDpu/DpuFlip.cpp", "if ((watching || outputRuns) && cfg.watchS)", "\n  }")
    slices = between("PianoDpu/DpuSlices.cpp", "uint64_t due =", "\n    while (gS.owner ==", "void serve()")
    dwc = "PianoDwc3/PianoDwc3.cpp"
    reclaim = between(dwc, "gWake.wait(seen);", "\n  }", "void handoffPark()")
    hid = between(dwc, "if (!gRx2.used() && !gHidReleaseWanted)", "const uint32_t n = gRx2.get")
    net = between("PianoDwc3/PianoUsbNet.cpp", "if (!gFromHost.used() && !gLinkChanged", "const bool changed =")
    torch = between("PianoTorch/PianoTorch.cpp", "if (!gStopping && !gReq.pending)", "const bool stopping = gStopping;")
    ram = between("NativeRamBlock/NativeRamBlock.cpp", "void idle() {", "void unlock()", "void NativeRamBlock::volatileRefillThread")
    adc = between("PianoThermal/PianoThermalAdc.cpp", "if (!ok || gBoard.adc.stopped", "const uint64_t t0 = nowNs();",
                  "void adcThread(")
    thermal = "PianoThermal/PianoThermal.cpp"
    clock_default = between(thermal, 'gArgs.clock = bootArg("piano-thermal-clock"', "gArgs.srot =")
    clock_report = between(thermal, "if (clock && gArgs.clock", "\n    uint32_t mhz")
    clock_request = between(thermal, "if (governing_ && __atomic_exchange_n(&gMeasureReq", "\n    ++pass.passes;")
    bt_branch = between("PianoBluetooth/PianoBluetooth.cpp", "const IdleWait idle = idleWait(",
                        "\n  }\n}", "void PianoBluetooth::run()")
    gpu_logger = between("PianoA830/board/PianoA830.cpp", "void loggerWait(", "void logger(void")
    gpu_wait = between("PianoA830/adreno830/Adreno830Start.cpp", "void envWaitIfUnchanged(", "\n#endif",
                       "void envWait(").replace("&g830.power_event", "event_t(&g830.power_event)")
    return HEADER + "\nnamespace pianoirq {\n" + shared + "\n}\n" + f"""
pianoirq::Waiter gRestartWake, gWatch, gWake, gPrinterWake;
uint64_t nowMs() {{ return fakeClock.now; }}
void wifiPark(uint32_t seen) {{ {park} }}
struct UserControl {{
    bool off = true;
    bool radioStop() const {{ return off; }}
}} gUserControl;
void wifiRestart(uint32_t seen, bool untilWake, bool systemParkRequested, uint64_t until) {{
    WifiRestartWait::Kind next = untilWake ? WifiRestartWait::Idle : WifiRestartWait::Retry;
    const uint64_t ended = nowMs();
    const uint32_t waitMs = until > ended ? uint32_t(until - ended) : 0;
    {wait}
    {restart}
}}
bool gSoftParked = true, gRadioStopped = false;
uint32_t gPressureRelease = 0;
bool pressureReleaseWanted(const UserControl &u, bool softParked, bool stopped) {{
    return u.off && softParked && !stopped;
}}
{pressure}
constexpr unsigned kDeferAgeMs = 1000, kWatchGraceMs = 2000, kWatchRepeatMs = 30000, kWatchLines = 20;
uint32_t gDeferPhase, gPrinterRun, gPrinterExited, gDeferPrinted, gDeferCount, gLevelNow;
uint64_t gLevelDeadline, printedAt, watchdogAt;
int piano_wifi_stage;
unsigned deferPrintHeld(const char *) {{ gDeferPrinted = gDeferCount; printedAt = nowMs(); return 1; }}
void IOLog(const char *, ...) {{ watchdogAt = nowMs(); }}
{printer}

namespace pianodark {{
    constexpr unsigned kWifiAssociationMs = 1000;
    unsigned backoffMs(unsigned lit, bool dark, unsigned off) {{ return dark ? off : lit; }}
}}
struct PianoWifi80211 {{
    unsigned kAssociationTickMs = 250;
    struct State {{ bool power = false; }} state, *fState = &state;
    struct Dark {{ bool active() const {{ return false; }} }} fAssociationDark;
    uint64_t fAssociationCall = Never;
    void *fLock = nullptr;
    bool stopping() const {{ return false; }}
    bool linkUp() const {{ return false; }}
    void armAssociation();
}};
void IOLockLock(void *) {{}}
void IOLockUnlock(void *) {{}}
void thread_call_enter_delayed(uint64_t &timer, uint64_t due) {{ timer = due; }}
void thread_call_cancel(uint64_t &timer) {{ timer = Never; }}
{association}

uint32_t gPending;
bool gPollEdge, gIrqArmed, gBridgeRetrying;
auto gIrqMiss = pianoirq::missGuard(3);
uint64_t gIrqWatchdogs, gPollWakes;
void updateDoorbells() {{}}
{cdsp}

void watch(uint32_t seen, bool watching) {{
    struct {{ uint32_t watchS = 10; }} cfg;
    const bool outputRuns = false;
    {dpu_watch}
}}
enum class SliceOwner {{ idle, modeCaller }};
struct Controller {{
    using Decision = pianodpu::idle::Controller::Decision;
    struct {{ bool steady() const {{ return false; }} }} pen;
    bool armed() const {{ return false; }}
    bool broken() const {{ return false; }}
    Decision decide(uint64_t) const {{ return {{120, 0, pianodpu::idle::Reason::none}}; }}
    Decision decide(uint64_t, bool) const {{ return {{120, 0, pianodpu::idle::Reason::none}}; }}
}};
struct {{
    SliceOwner owner = SliceOwner::idle;
    bool wake = false;
    Controller idle;
    Controller policy;
}} gS;
struct {{ int refresh = 0; bool nightShift = false; }} gA;
struct {{ uint64_t due = 0; }} gNightShiftReplay;
constexpr int kRefreshAuto = 1;
constexpr bool gRefreshBroken = false, gAsleep = false, gPanelUnsafe = false, gDisplayOff = false;
constexpr bool gEnginesStopped = false;
constexpr bool gPccBroken = false, gIdleRecover = false;
struct {{ unsigned hz = 0; }} gTimingHeld;
bool flipPresentationQuarantined() {{ return false; }}
const char *gIdleRefusal = "idle disabled";
void *gLock = nullptr;
unsigned gHz = 120;
uint64_t gRefreshRetryMs, gIdleRetryMs;
namespace idle = pianodpu::idle;
namespace refresh {{ struct Policy {{ using Decision = Controller::Decision; }}; }}
void sliceWait() {{ {slices} }}
void reclaimWait(uint32_t seen) {{
    {reclaim}
}}

struct Queue {{ unsigned used() const {{ return 0; }} }} gRx2, gFromHost;
bool gHidReleaseWanted = false, gLinkChanged = false, gLinkUp = true;
bool gNet = false;
struct {{ bool needsService() const {{ return false; }} }} gTxGate;
struct {{ unsigned commands = 0; }} gHid;
void hidWait(bool keys) {{
    const bool consumer = false, buttons = false;
    const unsigned reportedCommands = 0;
    {hid}
}}
void netWait(bool named) {{
    bool first = false;
    void *gNetLock = nullptr;
    {net}
}}
struct {{ bool pending = false; }} gReq;
bool gStopping = false;
struct Torch {{
    bool on = false;
    bool operational() const {{ return true; }}
    bool lit() const {{ return on; }}
    bool needsOff() const {{ return false; }}
    uint64_t deadlineMs() const {{ return nowMs() + 500; }}
}} gTorch;
void torchWait() {{ {torch} }}

struct RamDisk {{
    struct {{ bool wantsRefill() const {{ return false; }} }} pool;
    void *gate = nullptr;
    void volatileReserveShown() {{}}
    void volatileStatus() {{}}
}};
struct RamRefill {{
    RamDisk *self;
    bool stopping() {{ return false; }}
    {ram}
}};
enum class Err {{ none, terminal }};
struct {{
    struct {{ Err stopped = Err::none; }} adc;
    unsigned enabledCount() const {{ return 1; }}
}} gBoard;
bool adcSampled;
void adcRound(bool ok) {{
    {adc}
    adcSampled = true;
}}
struct {{ unsigned clock = 1; }} gArgs;
struct {{ bool dark() const {{ return false; }} }} gDisplay;
unsigned bootArg(const char *, unsigned fallback) {{ return fallback; }}
unsigned gMeasureReq, sweeps;
void measureSweep() {{ ++sweeps; }}
void thermalArgs() {{ {clock_default} }}
void thermalClockReport(bool clock) {{
    {clock_report}
        measureSweep();
    }}
}}
void thermalClockRequest() {{
    const bool governing_ = true;
    {clock_request}
}}

static uint32_t gLoggerWaiting, gLoggerChanges;
bool ringPending() {{ return false; }}
{gpu_logger}
struct A830Dcvs {{ static constexpr uint64_t NoDeadline = Never; }};
struct {{ uint32_t power_event, power_wakes; }} g830;
uint64_t nowUs() {{ return fakeClock.now * 1000; }}
{gpu_wait}

using namespace pianobt;
struct Bt {{
    pianoirq::Waiter wake;
    struct {{ bool live() const {{ return true; }} }} fRxLine;
    uint32_t fRxIrqs = 1, fRxProofAt = 0;
    uint64_t fPublishedTraffic = 0, fNextStats = 0;
    struct {{ bool madvBusy() const {{ return false; }} }} gStock;   // one advertising instance at most
    const bool coex = false;
    bool live = false;
    uint64_t traffic() const {{ return 0; }}
    bool armRxWake() {{ return true; }}
    void disarmRxWake() {{}}
    void pollPublish(uint64_t, bool, IdleWait) {{}}
    void waitForWork(uint32_t seen, uint32_t ms) {{
        if (ms) wake.wait(seen, ms);
        else wake.wait(seen);
    }}
    void wait(uint32_t seen, bool attached, bool busy) {{
        const bool ready = true;
        const uint64_t nowMs = fakeClock.now;
        const unsigned ms = 10, wasMs = ms;
        {bt_branch}
    }}
}};
""" + CHECKS


HEADER = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include "common/PianoIrq.h"
#include "PianoCdsp/PianoCdspIrq.h"
#include "PianoDpu/DpuIdle.h"
#include "PianoBluetooth/BtIdleWait.h"
#include "PianoWifi/WifiRestart.h"

using namespace pianowifi;
using event_t = uintptr_t;
using wait_result_t = int;
constexpr uint64_t Never = UINT64_MAX;
constexpr unsigned kMillisecondScale = 1, NSEC_PER_MSEC = 1;
constexpr unsigned NSEC_PER_USEC = 2;
constexpr unsigned TIMEOUT_URGENCY_SYS_NORMAL = 0, TIMEOUT_URGENCY_LEEWAY = 1;
constexpr int THREAD_UNINT = 0, THREAD_TIMED_OUT = 1, THREAD_AWAKENED = 2, THREAD_WAITING = 3;
constexpr int THREAD_CONTINUE_NULL = 0, FALSE = 0;
struct EndOfWindow {};
struct Clock {
    uint64_t now = 1, limit = now + 60000, alarm = Never, eventAt = Never;
    unsigned timeouts = 0, events = 0;
    std::function<void()> event, afterRegistration;
} fakeClock;

void assert_wait_timeout_with_leeway(event_t, int, unsigned, unsigned ms, unsigned, unsigned) {
    fakeClock.alarm = fakeClock.now + ms;
    if (fakeClock.afterRegistration) fakeClock.afterRegistration();
}
wait_result_t assert_wait_timeout(event_t e, int, unsigned interval, unsigned scale) {
    assert_wait_timeout_with_leeway(e, 0, 0, scale == NSEC_PER_USEC ? interval / 1000 : interval, 0, 0);
    return THREAD_WAITING;
}
wait_result_t assert_wait(event_t, int) {
    fakeClock.alarm = Never;
    if (fakeClock.afterRegistration) fakeClock.afterRegistration();
    return THREAD_WAITING;
}
wait_result_t assert_wait_deadline(event_t, int, uint64_t due) {
    fakeClock.alarm = due;
    if (fakeClock.afterRegistration) fakeClock.afterRegistration();
    return THREAD_WAITING;
}
void thread_wakeup_prim(event_t, int, int) {}
void thread_wakeup(event_t) {}
int current_thread() { return 0; }
void clear_wait(int, int) {}
int thread_block(int) {
    if (fakeClock.eventAt <= fakeClock.limit && fakeClock.eventAt <= fakeClock.alarm) {
        fakeClock.now = fakeClock.eventAt;
        fakeClock.eventAt = Never;
        ++fakeClock.events;
        fakeClock.event();
        return THREAD_AWAKENED;
    }
    if (fakeClock.alarm > fakeClock.limit) throw EndOfWindow{};
    fakeClock.now = fakeClock.alarm;
    ++fakeClock.timeouts;
    return THREAD_TIMED_OUT;
}
void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *out) { *out = fakeClock.now + ms; }
void IOLockSleep(void *, void *, int) {
    assert_wait(0, 0);
    thread_block(0);
}
void IOLockSleepDeadline(void *, void *, uint64_t due, int) {
    fakeClock.alarm = due;
    thread_block(0);
}
"""


CHECKS = r"""
unsigned tests;
void minute(const char *name, unsigned oldMs, std::function<void()> wait, uint64_t phase = 0,
            const char *unit = "timer wakes") {
    fakeClock = Clock{};
    while (fakeClock.now + oldMs - phase <= fakeClock.limit) {
        assert_wait_timeout(0, 0, unsigned(oldMs - phase), 0);
        thread_block(0);
        phase = 0;
    }
    const unsigned oldWakes = fakeClock.timeouts;
    fakeClock = Clock{};
    try { wait(); } catch (const EndOfWindow &) {}
    assert(fakeClock.timeouts == 0);
    std::printf("%s: %u -> 0 %s / simulated minute\n", name, oldWakes, unit);
    ++tests;
}

void event(const char *name, std::function<void()> wait, std::function<void()> wake) {
    fakeClock = Clock{};
    fakeClock.eventAt = 12345;
    fakeClock.event = wake;
    wait();
    assert(fakeClock.timeouts == 0 && fakeClock.events == 1 && fakeClock.now == 12345);
    std::printf("%s: event processed at t=12345 ms\n", name);
    ++tests;
}

int main() {
    auto gpuLogger = [] { loggerWait(0, gLoggerChanges); };
    minute("A830 logger with no pending rows", 1000, gpuLogger);
    event("A830 logger push", gpuLogger, [] { ++gLoggerChanges; });
    fakeClock = Clock{};
    loggerWait(200, gLoggerChanges);
    assert(fakeClock.now == 200 && fakeClock.timeouts == 1);
    ++tests;
    auto gpuPark = [] { envWaitIfUnchanged(nullptr, A830Dcvs::NoDeadline, g830.power_wakes); };
    event("A830 slumber submit", gpuPark, [] { ++g830.power_wakes; });
    fakeClock = Clock{};
    fakeClock.afterRegistration = [] { ++g830.power_wakes; };
    gpuPark();
    assert(fakeClock.now == 1 && fakeClock.timeouts == 0);
    ++tests;

    volatile uint32_t touchPin = 0;
    pianoirq::Waiter touchControl{};
    auto touchWait = [&] {
        assert(pianoirq::waitFor(&touchPin, touchPin, 1000, true, true, &touchControl.gen, touchControl.now()));
    };
    fakeClock = Clock{};
    fakeClock.afterRegistration = [&] { touchControl.kick(); };
    touchWait();
    assert(fakeClock.now == 1 && fakeClock.timeouts == 0 && touchPin == 0);
    ++tests;
    fakeClock = Clock{};
    fakeClock.eventAt = 30;
    fakeClock.event = [&] { pianoirq::kick(&touchPin); };
    touchWait();
    assert(fakeClock.now == 30 && touchPin == 1 && fakeClock.timeouts == 0);
    ++tests;

    auto wifi = [] { wifiPark(gRestartWake.now()); };
    minute("Wi-Fi radio off", 20, wifi);
    event("Wi-Fi ON", wifi, [] { gUserControl.off = false; gRestartWake.kick(); });
    gUserControl.off = true;
    event("Wi-Fi pressure", wifi, [] { pressureWindow(nullptr, 0, 0); });
    assert(gPressureRelease);
    auto restart = [] { wifiRestart(gRestartWake.now(), true, false, 0); };
    minute("Wi-Fi dormant restart ladder", 50, restart);
    event("Wi-Fi shutdown or new join", restart, [] { gRestartWake.kick(); });
    fakeClock = Clock{};
    gUserControl.off = false;
    wifiRestart(gRestartWake.now(), false, false, fakeClock.now + 5000);
    assert(fakeClock.timeouts == 1 && fakeClock.now == 5001);
    ++tests;
    fakeClock = Clock{};
    uint32_t seen = gRestartWake.now();
    gRestartWake.kick();
    wifiPark(seen);
    fakeClock.afterRegistration = [] { gRestartWake.kick(); };
    wifi();
    assert(fakeClock.timeouts == 0 && fakeClock.now == 1);
    ++tests;

    gPrinterRun = 1;
    minute("Wi-Fi deferred printer", 50, [] { deferPrinter(nullptr, 0); });
    fakeClock = Clock{};
    fakeClock.eventAt = 12345;
    fakeClock.event = [] { ++gDeferCount; gPrinterWake.kick(); };
    try { deferPrinter(nullptr, 0); } catch (const EndOfWindow &) {}
    assert(fakeClock.events == 1 && fakeClock.timeouts == 1 && printedAt == 13345);
    ++tests;
    fakeClock = Clock{};
    gLevelDeadline = 59000;
    try { deferPrinter(nullptr, 0); } catch (const EndOfWindow &) {}
    assert(fakeClock.timeouts == 0 && watchdogAt == 0);
    fakeClock = Clock{};
    gLevelDeadline = 50000;
    try { deferPrinter(nullptr, 0); } catch (const EndOfWindow &) {}
    assert(fakeClock.timeouts == 1 && watchdogAt == 52001);
    ++tests;

    PianoWifi80211 controller;
    minute("Apple80211 off association poll", 250, [&] {
        controller.armAssociation();
        assert(controller.fAssociationCall > fakeClock.limit);
    });
    controller.state.power = true;
    controller.armAssociation();
    assert(controller.fAssociationCall == fakeClock.now + 250);
    controller.state.power = false;
    controller.armAssociation();
    assert(controller.fAssociationCall == Never);
    ++tests;
    minute("Apple80211 diagnostic summary", 60000, [] {});

    auto dsp = [] { waitEvents(0); };
    minute("CDSP parked", 1000, dsp);
    event("CDSP restart", dsp, [] { gPending = 1; thread_wakeup(0); });
    gPollEdge = gIrqArmed = true;
    fakeClock = Clock{};
    waitEvents(1000);
    assert(fakeClock.now == 251 && gIrqWatchdogs == 1);
    ++tests;

    auto flip = [] { watch(gWatch.now(), false); };
    minute("DPU flip watch unarmed", 3600000, flip, 3570000);
    event("DPU first surface", flip, [] { gWatch.kick(); });
    fakeClock = Clock{};
    watch(gWatch.now(), true);
    assert(fakeClock.now == 10001 && fakeClock.timeouts == 1);
    ++tests;
    minute("DPU slices with no deadline", 600000, sliceWait, 570000);
    event("DPU mode/power request", sliceWait, [] { gS.wake = true; });
    gS.wake = false;
    fakeClock = Clock{};
    gA.nightShift = true;
    gNightShiftReplay.due = 450;
    sliceWait();
    assert(fakeClock.timeouts == 1 && fakeClock.now == 450);
    ++tests;
    gTimingHeld.hz = 60;   // an unverified rate change is held: no colour replay is due
    minute("DPU slices with a held timing", 600000, sliceWait, 570000);
    gTimingHeld.hz = 0;

    auto reclaim = [] { reclaimWait(gWake.now()); };
    minute("DWC3 handed off", 60000, reclaim);
    event("DWC3 reclaim", reclaim, [] { gWake.kick(); });
    auto hid = [] { hidWait(false); };
    minute("DWC3 HID quiet", 60000, hid);
    event("DWC3 HID input or close", hid, [] { gHidReleaseWanted = true; });
    gHidReleaseWanted = false;
    fakeClock = Clock{};
    hidWait(true);
    assert(fakeClock.timeouts == 1 && fakeClock.now == 101);
    ++tests;
    auto net = [] { netWait(true); };
    minute("DWC3 Ethernet named and quiet", 1000, net);
    event("DWC3 Ethernet changed carrier", net, [] { gLinkChanged = true; });
    gLinkChanged = false;
    fakeClock = Clock{};
    netWait(false);
    assert(fakeClock.timeouts == 1 && fakeClock.now == 1001);
    ++tests;
    minute("Torch off", 60000, torchWait);
    event("Torch request", torchWait, [] { gReq.pending = true; });
    gReq.pending = false;
    gTorch.on = true;
    fakeClock = Clock{};
    torchWait();
    assert(fakeClock.timeouts == 1 && fakeClock.now == 501);
    ++tests;

    RamDisk disk;
    RamRefill refill{&disk};
    minute("RAM disk refill reserve satisfied", 10000, [&] { refill.idle(); });
    event("RAM disk writer needs refill", [&] { refill.idle(); }, [] { thread_wakeup(0); });
    gBoard.adc.stopped = Err::terminal;
    minute("Terminal ADC worker", 3600000, [] { adcRound(true); }, 3570000);
    assert(!adcSampled);
    gBoard.adc.stopped = Err::none;
    adcRound(true);
    assert(adcSampled);
    ++tests;

    thermalArgs();
    minute("Thermal diagnostic sweeps off by default", 30000, [] {
        for (unsigned i = 0; i < 2; ++i) thermalClockReport(true);
        assert(sweeps == 0);
    }, 0, "per-core sweeps");
    event("Thermal explicit measure request", [] {
        IOLockSleep(nullptr, &gMeasureReq, THREAD_UNINT);
        thermalClockRequest();
    }, [] { gMeasureReq = 1; thread_wakeup(0); });
    assert(sweeps == 1 && gMeasureReq == 0);

    Bt bt;
    minute("Bluetooth attached and IRQ proved", 10, [&] { bt.wait(bt.wake.now(), true, false); });
    event("Bluetooth UART RX", [&] { bt.wait(bt.wake.now(), true, false); }, [&] { bt.wake.kick(); });
    bt.live = true;   // a link without traffic: the next byte ends the wait, and a look after 50 ms
    fakeClock = Clock{};
    bt.wait(bt.wake.now(), true, false);
    assert(fakeClock.timeouts == 1 && fakeClock.now == 51);
    fakeClock = Clock{};
    fakeClock.eventAt = 20;
    fakeClock.event = [&] { bt.wake.kick(); };
    bt.wait(bt.wake.now(), true, false);
    assert(fakeClock.timeouts == 0 && fakeClock.events == 1 && fakeClock.now == 20);
    ++tests;
    bt.live = false;
    minute("Bluetooth detached", 10, [&] { bt.wait(bt.wake.now(), false, false); });
    event("Bluetooth tty open", [&] { bt.wait(bt.wake.now(), false, false); }, [&] { bt.wake.kick(); });
    fakeClock = Clock{};
    bt.fRxIrqs = 0;
    bt.wait(bt.wake.now(), true, false);
    assert(fakeClock.timeouts == 1 && fakeClock.now == 11);
    ++tests;
    std::printf("PASS: %u native wait scenarios\n", tests);
}
"""


def main():
    build = ROOT / "out" / "step82-wait-tests"
    build.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        source = Path(tmp) / "idle-waits.cpp"
        exe = Path(tmp) / "idle-waits"
        source.write_text(fixture())
        subprocess.run([os.getenv("CXX", "c++"), "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-I", str(PACKAGE), "-I", str(PACKAGE / "include"),
                        "-I", str(PACKAGE / "PianoPower"), "-I", str(PACKAGE / "common"),
                        str(source), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
