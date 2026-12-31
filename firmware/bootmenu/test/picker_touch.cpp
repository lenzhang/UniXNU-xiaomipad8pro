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
#include <cstdlib>
#include <cstring>

enum Scenario {
    tap, portrait, csot, invert, drag, silent, corrupt, multiple, simultaneous,
    edge, slow, absent, expired, earlyKey, noEvent, badImage, crcFail, watchdog,
    stalled, keyError, noKeyboard, insideEdge, outsideEdge, confirmLeft,
    confirmMiddle, confirmRight, confirmCancel, confirmTimeout, count,
    // The controller's own clock: a report every 8.33 ms under a finger, also
    // while one is read. See timed().
    byHand = count, restless, timedEnd
};
static const char *names[] = {
    "tap", "portrait", "csot", "invert", "drag-return", "silence", "checksum",
    "multiple", "key-on-lift", "outside", "slow-trim", "absent", "expired",
    "key-in-upload", "event-failure", "bad-image", "crc-failure", "watchdog",
    "stall-error", "key-error", "no-keyboard", "inside-edge", "outside-edge",
    "previous", "confirm", "next", "cancel", "idle-cancel",
    "timed-by-hand", "timed-restless"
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

static int transfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    if (scenario >= count) {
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
static uint64_t again = ~0ull; // a second tap of 120 ms
static unsigned column = 5; // under the finger: 5 macOS, 29 Ubuntu, 41 Windows
static void advance(uint64_t delay)
{
    constexpr uint64_t period = 8333;
    while (delay--) {
        ++us;
        if (!scanning) { scanStart = 0; continue; }
        if (!scanStart) scanStart = us, nextScan = us + 3000;
        const uint64_t at = us - scanStart;
        // Restless: reports without a pause and without a finger, on a raw
        // level where a value cut in half is off by 256.
        const bool second = at >= again && at < again + 120000;
        const bool finger = scenario != restless && ((at >= press && at < lift) || second);
        const int level = scenario == restless ? 24 : 0;
        if (us < nextScan) continue;
        nextScan += period;
        if (scenario != restless && at >= 12 * period && !(at >= press && at < lift + 12 * period) &&
            !(at >= again && at < again + 120000 + 12 * period)) continue;
        // A fingertip covers its node and part of the next ones.
        chip.produce(3, [&](int row, int col) {
            const int away = abs(row - 18) + abs(col - int(column));
            return level + (!finger || away > 1 ? 0 : away ? 200 : 600);
        });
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
        assert(d == 20 && (!(pins[kLcdId][0] & 0x23c)));
        if (scenario >= count) advance(d); else us += d;
    };
    bus.nowUs = []{ return us; };
    bus.transfer = transfer;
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
        const auto wanted = which == restless ? PICKER_BOOT_ANDROID : column == 5 ? PICKER_BOOT_MACOS :
                            column == 29 ? PICKER_BOOT_UBUNTU : PICKER_BOOT_WINDOWS;
        // Tablet 1, 12-31 11:42: 23 reads, 0 decoded, 21 bad, 0 contacts.
        const bool ok = status == EFI_SUCCESS && !memcmp(saved, pins, sizeof pins) && closes == 1 &&
                        action == wanted && sum.contacts == (which != restless) && sum.decoded >= 3 &&
                        sum.torn >= 3 && sum.torn <= sum.bad_checksum && sum.read_us > 35000 && sum.read_us < 50000 &&
                        sum.bad_bytes == 256 + chip.payload && sum.bad_packet[0] == 0xa5;
        printf("%s %s: finger %llu ms at %llu, column %u: action %d, %u reports, %u reads, %u decoded, %u bad checksums, "
               "%u used, %u contacts, longest read %u us\n", ok ? "PASS" : "FAIL", names[which],
               (unsigned long long)(lift - press) / 1000, (unsigned long long)press / 1000, column, int(action), announced,
               sum.reads, sum.decoded, sum.bad_checksum, sum.torn, sum.contacts, sum.read_us);
        return ok;
    }
    const bool error = which == stalled || which == keyError;
    const bool selects = which <= invert || which == corrupt || which == slow || which == watchdog || which == noKeyboard || which == insideEdge;
    const auto expected = error ? PICKER_NO_ACTION : selects ? PICKER_BOOT_MACOS :
                          which == simultaneous ? PICKER_BOOT_UBUNTU : PICKER_BOOT_ANDROID;
    bool ok = opens == 1 && closes == (which != noEvent) && !memcmp(saved, pins, sizeof pins) &&
              status == (error ? EFI_DEVICE_ERROR : EFI_SUCCESS) && action == expected && pings;
    ok &= piano_panel_summary.reads == frames;
    if (which == corrupt) ok &= piano_panel_summary.bad_checksum == 1 && piano_panel_summary.torn == 1;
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
    // Any phase of the menu's loop against the controller's, on each card.
    for (unsigned ms : {60, 80, 120, 200, 400})
        for (unsigned i = 0; i < 36; ++i) {
            press = 400000 + i * 1700;
            lift = press + ms * 1000;
            column = i % 3 == 0 ? 5 : i % 3 == 1 ? 29 : 41;
            failures += !replay(byHand);
        }
    // A finger already in the first burst, and so in the reference. After it
    // lifts, the next tap counts.
    press = 20000, lift = 180000, again = 700000, column = 29;
    failures += !replay(byHand);
    printf("%d failures\n", failures);
    return failures != 0;
}
