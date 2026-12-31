// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos firmware/boot-manager/tests/test_touch.c.
// Replay the real picker with a synthetic panel behind the chip-select boundary.
#include "touch/panel.h"
#include "picker_controller.h"
extern "C" {
#include "uefi_picker_glue.h"
#include "touch/confirm.h"
#include "touch/controller.h"
#include "piano_gh_wdt.h"
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
}
#include <cassert>
#include <cstdio>
#include <cstring>

enum Scenario {
    tap, portrait, csot, invert, drag, silent, corrupt, multiple, simultaneous,
    edge, slow, absent, expired, earlyKey, noEvent, badImage, crcFail, watchdog,
    stalled, keyError, noKeyboard, insideEdge, outsideEdge, confirmLeft,
    confirmMiddle, confirmRight, confirmCancel, confirmTimeout, count,
    // The controller's own clock: a report every 8.33 ms under a finger, also
    // while one is read. See timed().
    byHand = count, engine, engineLost, engineStuck, timedEnd
};
static const char *names[] = {
    "tap", "portrait", "csot", "invert", "drag-return", "silence", "checksum",
    "multiple", "key-on-lift", "outside", "slow-trim", "absent", "expired",
    "key-in-upload", "event-failure", "bad-image", "crc-failure", "watchdog",
    "stall-error", "key-error", "no-keyboard", "inside-edge", "outside-edge",
    "previous", "confirm", "next", "cancel", "idle-cancel",
    "timed-by-hand", "timed-engine", "timed-engine-error", "timed-engine-dead"
};

static Scenario scenario;
static uint32_t pins[kPins][4], saved[kPins][4];
static uint64_t us;
static unsigned pings, stalls, opens, closes, frames, signals, announced, windows;
static bool signalled, scanning, nextKey;
static EFI_EVENT_NOTIFY notify;
static ChipModel chip;
static PanelBus bus;
static auto boeImage = syntheticImage(true, 9), csotImage = syntheticImage(false, 7);

static bool engineOpen;
static unsigned engineOpens, engineCloses, engineReads;
static void advance(uint64_t);

// Bytes leave the event buffer one by one: a report that the controller
// renews meanwhile is read as the head of one and the tail of the next.
static void timed(const uint8_t *tx, uint8_t *rx, uint32_t n, double usPerByte)
{
    chip.begin();
    double owed = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (rx) rx[i] = chip.out(i);
        chip.take(tx[i]);
        for (owed += usPerByte; owed >= 1; owed -= 1) advance(1);
    }
    chip.end();
    if (rx && chip.base == kEventCascadeE) ++frames;
    if (rx && chip.base == kEventCascadeE + kEvHostCmd && chip.hostCmds.size() % 3 == 0) scanning = true;
}

static int engineTransfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    assert(engineOpen && (rx || n <= 513));
    for (unsigned i = kMiso; i <= kCs; ++i) assert((pins[i][0] & 0x3ff) == 0x84); // as macOS has them
    ++engineReads;
    if (scenario == engineStuck || (scenario == engineLost && engineReads == 9)) return -5;
    // 9.6 MHz, and what the kernel's reads take on top (4.5 of about 5 ms).
    advance(rx ? 300 : 20);
    timed(tx, rx, n, 8 / 9.6);
    return 0;
}

static int transfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    if (scenario >= count) {
        assert(!engineOpen);
        for (unsigned i = kMosi; i <= kCs; ++i) assert((pins[i][0] & 0x23c) == 0x200);
        // Reading MISO behind a clock edge: 0.9 us a bit. Writes are queued.
        timed(tx, rx, n, rx ? 8 * 0.9 : 1.0);
        return 0;
    }
    assert((pins[kIrq][2] & 0x71f) == 0x316 && (pins[kCs][0] & 0x203) == 0x203);
    assert(pins[kCs][1] == 2 && !pins[kClk][1] && !pins[kMosi][1]);
    assert(!memcmp(pins[kLcdId], saved[kLcdId], sizeof pins[kLcdId]));
    assert(rx || n <= 513);
    chip.begin();
    for (unsigned i = 0; i < n; ++i) {
        if (rx) rx[i] = chip.out(i);
        chip.take(tx[i]);
    }
    if (!rx && n == 513) {
        ++windows;
        us += 1000; // synthetic transfer cost, charged to the picker deadline
        if (scenario == crcFail) chip.in[1] ^= 1;
    }
    chip.end();
    if (rx && chip.base == kEventCascadeE) {
        assert(n == 2 + 256 + chip.payload && !pins[kIrq][3] && announced == frames + 1);
        ++frames;
    }
    if (rx && chip.base == kEventCascadeE + kEvHostCmd && chip.hostCmds.size() % 3 == 0)
        scanning = true;
    if (!rx && chip.base == kSwrst && n == 2) scanning = false;
    return 0;
}

PanelBus &pianoPanel() { return bus; }

// The controller under a finger: a burst of twelve scans when it starts, then
// one every 8.33 ms from the touch until twelve scans after the lift.
static uint64_t scanStart, nextScan, press = 500000, lift = 620000; // from the first scan
static void advance(uint64_t delay)
{
    constexpr uint64_t period = 8333;
    while (delay--) {
        ++us;
        if (!scanning) { scanStart = 0; continue; }
        if (!scanStart) scanStart = us, nextScan = us + 3000;
        const uint64_t at = us - scanStart;
        const bool finger = at >= press && at < lift;
        if (us < nextScan) continue;
        nextScan += period;
        if (at >= 12 * period && !(at >= press && at < lift + 12 * period)) continue;
        chip.produce(3, [&](int row, int col) { return finger && col == 5 && row == 18 ? 600 : 0; });
        ++announced;
        pins[kIrq][3] = 1;
    }
}

static void announce()
{
    if (!scanning || pins[kIrq][3]) return;
    int step = int(announced);
    if (scenario == watchdog && step < 4) { // TouchPace.h kWatchdogRun
        chip.produce(3, [](int, int){ return 0; }, false, 0xfe);
    } else {
        if (scenario == watchdog) step -= 4;
        // Eight clean startup frames. Only a latched packet can move the tip.
        if (step > 16 || (scenario == silent && step > 8)) return;
        int x = 5, y = 18;
        if (scenario == portrait || scenario == invert || scenario == csot) {
            x = 29;
            y = scenario == invert ? 35 : 4;
        }
        if (scenario == drag && step >= 9 && step <= 11) x = 11;
        if (scenario == edge) x = y = 0;
        // First card begins at design X=56. Column centres straddle it.
        if (scenario == insideEdge) x = 2;
        if (scenario == outsideEdge) x = 1;
        if (opens == 2) {
            if (scenario == confirmTimeout) return;
            if (scenario == confirmMiddle) x = 29;
            if (scenario == confirmRight) x = 52;
        }
        chip.produce(3, [&](int row, int col) {
            if (scenario == multiple && step == 10 && col == 40 && row == 10) return 600;
            return step >= 8 && step < 14 && col == x && row == y ? 600 : 0;
        }, scenario == corrupt && step == 10);
    }
    ++announced;
    pins[kIrq][3] = 1;
}

static EFI_STATUS create(UINT32 kind, EFI_TPL tpl, EFI_EVENT_NOTIFY fn, const void *ctx,
                         const EFI_GUID *group, EFI_EVENT *event)
{
    ++opens;
    assert(kind == EVT_NOTIFY_WAIT && tpl == TPL_CALLBACK && !ctx && !group);
    if (scenario == noEvent) return EFI_OUT_OF_RESOURCES;
    notify = fn;
    *event = &chip;
    return EFI_SUCCESS;
}
static EFI_STATUS close_event(EFI_EVENT event)
{
    assert(event == &chip && !memcmp(saved, pins, sizeof pins));
    ++closes;
    return EFI_SUCCESS;
}
static EFI_STATUS signal(EFI_EVENT event)
{
    assert(event == &chip);
    ++signals;
    signalled = true;
    return EFI_SUCCESS;
}

// ConSplitterDxe as it is in our start code: its virtual console always has an
// AbsolutePointer, with these axes, and nothing behind it ever answers.
static EFI_STATUS splitterState(EFI_ABSOLUTE_POINTER_PROTOCOL *, EFI_ABSOLUTE_POINTER_STATE *)
{
    return EFI_NOT_READY;
}
static EFI_ABSOLUTE_POINTER_MODE splitterMode = {0, 0, 0, 0x10000, 0x10000, 0, 0};
static EFI_ABSOLUTE_POINTER_PROTOCOL splitter = {nullptr, splitterState, &splitterMode, &splitterMode};
static EFI_STATUS locate(EFI_GUID *guid, void *, void **out)
{
    static const EFI_GUID expected = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    assert(!memcmp(guid, &expected, sizeof expected));
    *out = &splitter;
    return EFI_SUCCESS;
}

static EFI_STATUS check(EFI_EVENT event)
{
    if (event == splitter.WaitForInput) return EFI_NOT_READY;
    assert(event == &chip);
    signalled = false;
    notify(event, nullptr);
    return signalled ? EFI_SUCCESS : EFI_NOT_READY;
}
static EFI_STATUS stall(UINTN delay)
{
    assert(delay && delay <= 10000 && ++stalls <= pings);
    if (scenario == stalled) return EFI_DEVICE_ERROR;
    if (scenario >= count) {
        advance(delay);
        return EFI_SUCCESS;
    }
    us += delay;
    announce();
    return EFI_SUCCESS;
}
UINT64 GetPerformanceCounter() { return us; }
UINT64 GetTimeInNanoSecond(UINT64 ticks) { return ticks * 1000; }
int64_t PianoGhWdtHostSmc(uint64_t fn, uint64_t a, uint64_t b)
{
    assert(fn == GH_WDT_PING && !a && !b && ++pings < 2000);
    return 0;
}

static EFI_STATUS key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *, EFI_INPUT_KEY *out)
{
    if (scenario == keyError && windows == 1) return EFI_DEVICE_ERROR;
    if (scenario == earlyKey && windows == 1) {
        *out = {0, '\r'};
        return EFI_SUCCESS;
    }
    if (scenario == simultaneous && frames == 17) {
        *out = nextKey ? EFI_INPUT_KEY{0, '\r'} : EFI_INPUT_KEY{SCAN_RIGHT, 0};
        nextKey = true;
        return EFI_SUCCESS;
    }
    return EFI_NOT_READY;
}
static EFI_SIMPLE_TEXT_INPUT_PROTOCOL input = {key};
static EFI_SYSTEM_TABLE system_table;
static EFI_BOOT_SERVICES services;
EFI_SYSTEM_TABLE *gST = &system_table;
EFI_BOOT_SERVICES *gBS = &services;

static bool replay(Scenario which)
{
    scenario = which;
    chip = {};
    us = pings = opens = closes = frames = signals = stalls = announced = windows = 0;
    scanning = nextKey = false;
    if (which == absent) chip.id[3] = 0;
    if (which == slow) chip.answerTable = 2;
    for (unsigned i = 0; i < kPins; ++i) {
        bus.page[i] = pins[i];
        pins[i][0] = 0x8f7 + i;
        pins[i][1] = 2;
        pins[i][2] = 0xdeadbeef;
        pins[i][3] = 0;
    }
    pins[kLcdId][1] = which != csot;
    memcpy(saved, pins, sizeof pins);
    bus.barrier = []{};
    bus.delayUs = [](unsigned d){
        assert(d == 20 && (engineOpen || !(pins[kLcdId][0] & 0x23c)));
        if (scenario >= count) advance(d); else us += d;
    };
    bus.nowUs = []{ return us; };
    bus.transfer = transfer;
    engineOpen = false;
    engineOpens = engineCloses = engineReads = 0;
    bus.engineOpen = []() -> unsigned {
        ++engineOpens;
        // Chip select stays high, and by hand, while the engine is tried.
        assert((pins[kCs][0] & 0x203) == 0x203 && pins[kCs][1] == 2 && !engineOpen);
        engineOpen = scenario > byHand;
        return engineOpen ? 0 : 3;
    };
    bus.engineTransfer = engineTransfer;
    bus.engineClose = []{
        ++engineCloses;
        assert(engineOpen && (pins[kCs][0] & 0x23f) == 0x203 && pins[kCs][1] == 2);
        engineOpen = false;
    };
    bus.boe = {boeImage.data(), which == badImage ? 0u : unsigned(boeImage.size())};
    bus.csot = {csotImage.data(), unsigned(csotImage.size())};
    bus.invertY = which == invert ? 0 : -1;
    gST->ConIn = which == noKeyboard ? nullptr : &input;
    services.RaiseTPL = mock_raise_tpl;
    services.RestoreTPL = mock_restore_tpl;
    services.Stall = stall;
    services.CreateEventEx = create;
    services.CloseEvent = close_event;
    services.CheckEvent = check;
    services.SignalEvent = signal;
    services.LocateProtocol = locate;
    const bool tall = which == portrait || which == invert || which == csot;
    unsigned w = (tall ? kPanelH : kPanelW) / 4;
    unsigned h = (tall ? kPanelW : kPanelH) / 4;
    static uint32_t pixels[kPanelW / 4 * (kPanelH / 4)];
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {w, h, PixelBlueGreenRedReserved8BitPerColor, w};
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, uintptr_t(pixels), sizeof pixels};
    EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {&mode};
    picker_action action;
    unsigned limit = which == expired ? 30 : 1400;
    const auto status = uefi_picker_run_with_sm8750(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL,
                                                    0, limit, &action, nullptr);
    if (which >= confirmLeft && which < count) {
        if (status != EFI_SUCCESS || action != PICKER_BOOT_MACOS || frames != 17) {
            printf("FAIL %s did not reach confirmation by touch\n", names[which]);
            return false;
        }
        frames = announced = signals = 0;
        piano_confirm_begin(&gop, 1);
        assert(piano_confirm_active());
        EFI_INPUT_KEY answer{};
        const bool got = piano_confirm_wait(&answer, which != confirmCancel,
            [](EFI_INPUT_KEY *, BOOLEAN *) -> BOOLEAN { return 0; },
            []() -> BOOLEAN { return 0; });
        piano_confirm_end();
        assert(!piano_confirm_active() && opens == 2 && closes == 2 && chip.bootChecks == 1);
        assert(got == (which != confirmTimeout));
        if (which == confirmLeft) assert(answer.ScanCode == SCAN_UP);
        if (which == confirmRight) assert(answer.ScanCode == SCAN_DOWN);
        if (which == confirmMiddle) assert(answer.UnicodeChar == '\r');
        if (which == confirmCancel) assert(answer.ScanCode == SCAN_ESC);
        printf("PASS %s no second upload, %u frames, %u changes\n", names[which], frames, signals);
        return true;
    }
    if (which >= count) {
        const auto &sum = piano_panel_summary;
        printf("%s: %u reports, %u reads, %u decoded, %u bad checksums, %u contacts, longest read %u us, bus %u, bad %u bytes %02x%02x...\n",
               names[which], announced, sum.reads, sum.decoded, sum.bad_checksum, sum.contacts, sum.read_us, sum.engine,
               sum.bad_bytes, sum.bad_packet[0], sum.bad_packet[1]);
        bool ok = status == EFI_SUCCESS && !memcmp(saved, pins, sizeof pins) && closes == 1 && !engineOpen;
        if (which == byHand)
            // Tablet 1, 12-31 11:42: 23 reads, 0 decoded, 21 bad, 0 contacts.
            // Only the last report of a burst stays long enough to be read.
            ok &= action == PICKER_BOOT_ANDROID && !sum.decoded && !sum.contacts && sum.reads > 5 &&
                  sum.bad_checksum + 2 >= sum.reads && sum.engine == PANEL_BUS_REFUSED + 3 && sum.read_us > 35000 &&
                  sum.bad_bytes == 256 + chip.payload && sum.bad_packet[0] == 0xa5;
        else if (which == engineStuck)
            ok &= action == PICKER_BOOT_ANDROID && engineOpens == 3 && engineCloses == 3 && sum.engine == PANEL_BUS_LOST;
        else
            ok &= action == PICKER_BOOT_MACOS && sum.contacts == 1 && sum.decoded >= 5 && sum.engine == PANEL_BUS_ENGINE &&
                  sum.read_us < 6000 && engineOpens == engineCloses && engineOpens == (which == engineLost ? 2 : 1);
        printf("%s %s\n", ok ? "PASS" : "FAIL", names[which]);
        return ok;
    }
    const bool error = which == stalled || which == keyError;
    const bool selects = which <= invert || which == corrupt || which == slow || which == watchdog || which == noKeyboard || which == insideEdge;
    const auto expected = error ? PICKER_NO_ACTION : selects ? PICKER_BOOT_MACOS :
                          which == simultaneous ? PICKER_BOOT_UBUNTU : PICKER_BOOT_ANDROID;
    bool ok = opens == 1 && closes == (which != noEvent) && !memcmp(saved, pins, sizeof pins) &&
              status == (error ? EFI_DEVICE_ERROR : EFI_SUCCESS) && action == expected && pings;
    ok &= piano_panel_summary.reads == frames;
    if (which == corrupt) ok &= piano_panel_summary.bad_checksum == 1;
    if (which <= drag) ok &= piano_panel_summary.contacts == 1;
    if (selects) ok &= piano_panel_summary.decoded > 0 && piano_panel_summary.setup_ms > 0;
    if (which == simultaneous) ok &= nextKey && frames == 17 && signals >= 2;
    if (which == absent) ok &= chip.bootloaderResets == 15 && !windows && !signals;
    else if (which == earlyKey || which == keyError) ok &= windows == 1 && !chip.bootChecks;
    else if (which == expired) ok &= us >= 30000 && us < 40000 && windows && !chip.bootChecks;
    else if (which == noEvent || which == badImage) ok &= !chip.transfers;
    else if (which == crcFail) ok &= chip.bootFails == 3 && !signals;
    else if (!error) {
        const unsigned boots = which == watchdog ? 2 : 1;
        ok &= chip.bootChecks == boots && !chip.bootFails && chip.hostCmds.size() == 3 * boots &&
              chip.get(0) == (which == csot ? csotImage : boeImage)[0x100] && frames >= 9 && signals >= 1;
        if (ok) {
            assert(chip.hostCmds[0].first == kCmdStylus && !chip.hostCmds[0].second);
            assert(chip.hostCmds[1].first == kCmdIdleBaseline && chip.hostCmds[1].second == 1);
            assert(chip.hostCmds[2].first == kCmdOpMode && chip.hostCmds[2].second == kIdleOpMode);
        }
    }
    if (!error && !selects && which != simultaneous && which != earlyKey)
        ok &= us >= limit * 1000 && us < limit * 1000 + 10000;
    printf("%s %s us=%llu pings=%u uploads=%u boots=%u frames=%u events=%u action=%d\n",
           ok ? "PASS" : "FAIL", names[which], (unsigned long long)us, pings, windows,
           chip.bootChecks, frames, signals, int(action));
    return ok;
}
int main()
{
    int failures = 0;
    for (unsigned i = 0; i < timedEnd; ++i) failures += !replay(Scenario(i));
    // Any phase of the menu's loop, and a tap as short as the menu takes one.
    for (unsigned i = 0; i < 40; ++i) {
        press = 500000 + i * 1700;
        lift = press + (i % 2 ? 60000 : 300000);
        failures += !replay(engine);
    }
    // A finger already in the controller's first burst.
    press = 60000, lift = 180000;
    failures += !replay(engine);
    return failures != 0;
}
