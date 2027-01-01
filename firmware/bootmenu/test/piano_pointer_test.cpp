// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline only. Feed synthetic NT36532E packets through PianoTouch's real
// decoder and tracker. No controller access, firmware or unit calibration.
#include "../../../package/PianoTouch/TouchTrack.h"
extern "C" {
#include "uefi_picker_glue.h"
#include "piano_gh_wdt.h"
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
}

#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace pianotouch;

struct Frame {
    unsigned ms;
    int col = -1, row = -1; // no peak means clear glass
    bool second = false, corrupt = false;
};

static Feed decode(Matrix &matrix, const Frame &frame)
{
    constexpr unsigned cols = 60, rows = 40;
    uint8_t p[kPacketHeaderBytes + 2 * cols * rows] = {};
    p[0] = 0xa5;
    const uint16_t sequence = matrix.lastFrameNo + 1;
    put16(p + 2, sequence);
    put16(p + 28, sequence);
    p[48] = cols;
    p[49] = rows;
    p[56] = 3;
    auto peak = [&](unsigned col, unsigned row) {
        assert(col < cols && row < rows);
        put16(p + kPacketHeaderBytes + 2 * (row * cols + col), 600);
    };
    if (frame.col >= 0)
        peak(frame.col, frame.row);
    if (frame.second)
        peak(40, 10);

    constexpr uint32_t words = (sizeof p - kChecksumPrefixBytes) / 4;
    put32(p + 8, words);
    put32(p + 16, ~words);
    uint16_t checksum = 0;
    for (unsigned i = kChecksumPrefixBytes; i < sizeof p; i += 2)
        checksum -= le16(p + i);
    put16(p + 4, checksum);
    put16(p + 12, ~checksum);
    if (frame.corrupt)
        p[kPacketHeaderBytes] ^= 1;
    return matrixFeed(matrix, p, sizeof p);
}

// Rotate panel coordinates clockwise into the mock GOP before publication.
// Both axes have inclusive endpoints, regardless of the surface aspect ratio.
static EFI_ABSOLUTE_POINTER_STATE pressed(int x, int y, unsigned degrees)
{
    auto scale = [](unsigned v, unsigned size) {
        return (UINT64(v) * UINT16_MAX + (size - 1) / 2) / (size - 1);
    };
    UINT64 u = scale(x, kPanelW), v = scale(y, kPanelH);
    for (unsigned i = 0; i < degrees; i += 90) {
        UINT64 next = UINT16_MAX - v;
        v = u;
        u = next;
    }
    return {u, v, 0, EFI_ABSP_TouchActive};
}

struct Panel {
    Matrix matrix;
    Tracker tracker;
    unsigned rotation;
    EFI_ABSOLUTE_POINTER_STATE state;
    EFI_STATUS pending;
    EFI_ABSOLUTE_POINTER_MODE mode;
    EFI_ABSOLUTE_POINTER_PROTOCOL protocol;

    static EFI_STATUS read(EFI_ABSOLUTE_POINTER_PROTOCOL *self, EFI_ABSOLUTE_POINTER_STATE *out)
    {
        auto &panel = *static_cast<Panel *>(self->WaitForInput);
        EFI_STATUS status = panel.pending;
        if (status == EFI_SUCCESS)
            *out = panel.state;
        panel.pending = EFI_NOT_READY;
        return status;
    }

    void start(int panel, unsigned degrees, int invert_y = -1)
    {
        const auto axes = chooseOrientation(panel, nullptr, UINT32_MAX, invert_y);
        MatrixConfig config;
        config.flipX = axes.flipX;
        config.flipY = axes.flipY;
        matrixReset(matrix, config);
        trackerReset(tracker, {});
        // Model an already running source. Learning time is not a boot measurement.
        for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i)
            assert(decode(matrix, {i}) == Feed::learning);
        assert(matrix.haveReference);
        rotation = degrees;
        state = {};
        pending = EFI_NOT_READY;
        mode = {0, 0, 0, UINT16_MAX, UINT16_MAX, 0, 0};
        protocol = {nullptr, read, this, &mode};
    }

    void announce(const Frame &frame)
    {
        assert(pending == EFI_NOT_READY);
        if (decode(matrix, frame) != Feed::decoded) {
            pending = EFI_DEVICE_ERROR;
            return;
        }
        trackerUpdate(tracker, matrix.points, matrix.pointCount, frame.ms);
        // An ambiguous sample must not turn into a lift on the previous card.
        if (matrix.pointCount > 1 || trackerLive(tracker) > 1 ||
            trackerActive(tracker, false) != trackerActive(tracker, true)) {
            pending = EFI_DEVICE_ERROR;
            return;
        }
        auto next = state;
        next.ActiveButtons = 0; // lift retains the last tracked position
        for (const auto &t : tracker.t)
            if (t.state == TrackState::active)
                next = pressed(t.x, t.y, rotation);
        if (next.ActiveButtons != state.ActiveButtons ||
            next.CurrentX != state.CurrentX || next.CurrentY != state.CurrentY) {
            state = next;
            pending = EFI_SUCCESS;
        }
    }
};

static Panel panel;

static void protocol_test()
{
    auto corner = pressed(0, 0, 90);
    assert(corner.CurrentX == UINT16_MAX && corner.CurrentY == 0);
    corner = pressed(kPanelW - 1, kPanelH - 1, 90);
    assert(corner.CurrentX == 0 && corner.CurrentY == UINT16_MAX);
    panel.start(kPanelBoe, 90);
    auto &p = panel.protocol;
    EFI_ABSOLUTE_POINTER_STATE s;
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
    panel.announce({20, 29, 4});
    assert(p.GetState(&p, &s) == EFI_SUCCESS && s.ActiveButtons == EFI_ABSP_TouchActive);
    assert(s.CurrentX < 8000 && s.CurrentY > 31000 && s.CurrentY < 33000);
    panel.announce({30, 29, 4});
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
    panel.announce({40, 29, 5});
    auto down = s;
    assert(p.GetState(&p, &s) == EFI_SUCCESS && s.ActiveButtons && s.CurrentX > down.CurrentX);
    auto moved = s;
    panel.announce({50});
    assert(p.GetState(&p, &s) == EFI_NOT_READY); // one missed scan is not a lift
    panel.announce({60});
    panel.announce({70});
    assert(p.GetState(&p, &s) == EFI_SUCCESS && !s.ActiveButtons);
    assert(s.CurrentX == moved.CurrentX && s.CurrentY == moved.CurrentY);
    assert(p.GetState(&p, &s) == EFI_NOT_READY);
}

// Each CheckEvent advances at most one announced packet. A missing provider
// leaves exactly the same matrix script unread. No synthetic EFI tap queue.
static struct {
    const Frame *next, *end;
    unsigned ms, pings, checks, lookups, reports, errors, keys;
    bool present, simultaneous_key;
} run;

static EFI_STATUS locate(EFI_GUID *guid, void *registration, void **out)
{
    static const EFI_GUID expected = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    assert(!registration && !memcmp(guid, &expected, sizeof expected));
    ++run.lookups;
    if (!run.present)
        return EFI_NOT_FOUND;
    *out = &panel.protocol;
    return EFI_SUCCESS;
}

static EFI_STATUS check_event(EFI_EVENT event)
{
    assert(event == &panel && run.ms == 10 * run.checks);
    ++run.checks;
    if (run.next != run.end && run.next->ms <= run.ms)
        panel.announce(*run.next++);
    if (panel.pending == EFI_NOT_READY)
        return EFI_NOT_READY;
    if (panel.pending == EFI_SUCCESS)
        ++run.reports;
    else
        ++run.errors;
    return EFI_SUCCESS;
}

static EFI_STATUS key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *, EFI_INPUT_KEY *out)
{
    if (!run.simultaneous_key)
        return EFI_NOT_READY;
    if (run.ms == 100)
        *out = {SCAN_RIGHT, 0};
    else if (run.ms == 130)
        *out = {0, '\r'};
    else
        return EFI_NOT_READY;
    ++run.keys;
    return EFI_SUCCESS;
}

UINT64 GetPerformanceCounter() { return UINT64(run.ms) * 1000000; }
UINT64 GetTimeInNanoSecond(UINT64 ticks) { return ticks; }

int64_t PianoGhWdtHostSmc(uint64_t fn, uint64_t a, uint64_t b)
{
    assert(fn == GH_WDT_PING && !a && !b);
    ++run.pings;
    return 0;
}

static EFI_STATUS stall(UINTN us)
{
    assert(us == 10000 && run.ms < 500 && run.pings == run.ms / 10 + 1);
    run.ms += 10;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL input = {key};
static EFI_SYSTEM_TABLE system_table = {&input};
static EFI_BOOT_SERVICES services;
EFI_SYSTEM_TABLE *gST = &system_table;
EFI_BOOT_SERVICES *gBS = &services;

static unsigned cases;
enum class Input { touch, absent, key_on_lift };

static void pick(std::initializer_list<Frame> frames, picker_action expected, unsigned at_ms,
                 unsigned reports, unsigned deadline = 200, Input input_mode = Input::touch,
                 unsigned option_actions = 0)
{
    run = {};
    run.next = frames.begin();
    run.end = frames.end();
    run.present = input_mode != Input::absent;
    run.simultaneous_key = input_mode == Input::key_on_lift;
    // Scale the mock GOP down, preserving the native or quarter-turn aspect.
    bool portrait = panel.rotation == 90 || panel.rotation == 270;
    unsigned w = (portrait ? kPanelH : kPanelW) / 4;
    unsigned h = (portrait ? kPanelW : kPanelH) / 4;
    static uint32_t pixels[kPanelW / 4 * (kPanelH / 4)];
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {w, h, PixelBlueGreenRedReserved8BitPerColor, w};
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, uintptr_t(pixels), sizeof pixels};
    EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {&mode};
    picker_action action;
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, option_actions, deadline, &action) == EFI_SUCCESS);
    assert(action == expected && run.ms == at_ms && run.pings == at_ms / 10);
    assert(run.reports == reports && run.keys == (run.simultaneous_key ? 2u : 0u));
    assert(panel.pending == EFI_NOT_READY);
    if (run.present)
        assert(run.next == run.end && run.checks && run.lookups > 1);
    else
        assert(run.next == frames.begin() && !run.checks && run.lookups == 1);
    run.next = run.end = nullptr;
    ++cases;
}

// The Options pills are 24 lines of the 1068 above and below y = 545, not the
// middle: a mirrored Y still finds the tall cards of the first page and misses
// these. Electrode row 19 is y = 547 where Y is reversed, 521 where it is not.
static void options_tests()
{
    picker_state state;
    const picker_surface surface = {nullptr, 0, 0, 1600, 1068};
    static uint8_t none[4];
    picker_surface grid = surface;
    grid.pixels = none;
    grid.stride_bytes = 1600 * 4;
    grid.bytes = grid.stride_bytes * 1068;
    // The electrode column in the middle of the card or pill INDEX.
    auto column = [&](int index) {
        int first = -1, last = -1;
        for (int col = 0; col < 60; ++col)
            if (picker_hit_test(&grid, &state, (2 * col + 1) * 1600 / 120, 547) == index) {
                first = first < 0 ? col : first;
                last = col;
            }
        assert(first >= 0);
        return (first + last) / 2;
    };
    picker_init(&state, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    const int options = column(PICKER_OPTIONS);
    state.selected = PICKER_OPTIONS;
    assert(picker_handle(&state, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && state.in_options);

    const picker_action actions[] = {PICKER_INSTALL, PICKER_FASTBOOT, PICKER_SHUTDOWN, PICKER_RESTART};
    for (int glass : {kPanelBoe, kPanelCsot})
        for (unsigned i = 0; i < 4; ++i) {
            const int pill = column(int(i));
            panel.start(glass, 0);
            pick({{20, options, 19}, {100}, {300, pill, 19}, {400}}, actions[i], 400, 4, 200,
                 Input::touch, PICKER_ALL_OPTIONS);
        }
}

static void menu_tests()
{
    services.RaiseTPL = mock_raise_tpl;
    services.RestoreTPL = mock_restore_tpl;
    services.LocateProtocol = locate;
    services.CheckEvent = check_event;
    services.Stall = stall;

    const std::initializer_list<Frame> tap = {{20, 5, 21}, {100}};
    panel.start(kPanelBoe, 0);
    pick(tap, PICKER_BOOT_ANDROID, 200, 0, 200, Input::absent);
    panel.start(kPanelBoe, 0);
    pick(tap, PICKER_BOOT_MACOS, 100, 2);
    // Independent electrode locations for the first card in each orientation.
    panel.start(kPanelBoe, 90);
    pick({{20, 29, 4}, {100}}, PICKER_BOOT_MACOS, 100, 2);
    panel.start(kPanelBoe, 180);
    pick({{20, 54, 18}, {100}}, PICKER_BOOT_MACOS, 100, 2);
    panel.start(kPanelBoe, 270);
    pick({{20, 30, 35}, {100}}, PICKER_BOOT_MACOS, 100, 2);
    panel.start(kPanelCsot, 90);
    pick({{20, 29, 4}, {100}}, PICKER_BOOT_MACOS, 100, 2);
    panel.start(kPanelBoe, 90, 0);
    pick({{20, 29, 35}, {100}}, PICKER_BOOT_MACOS, 100, 2);
    panel.start(kPanelBoe, 90, 1);
    pick({{20, 29, 4}, {100}}, PICKER_BOOT_MACOS, 100, 2);

    panel.start(kPanelBoe, 0);
    pick({{20, 5, 21}, {40, 8, 21}, {60, 11, 21}, {80, 8, 21}, {100, 5, 21}, {150}},
         PICKER_BOOT_ANDROID, 200, 6); // drag out and return before lift
    panel.start(kPanelBoe, 0);
    pick({{20, 5, 21}}, PICKER_BOOT_ANDROID, 200, 1); // silence is not a lift
    panel.start(kPanelBoe, 0);
    pick(tap, PICKER_BOOT_ANDROID, 100, 2, 100); // deadline beats lift
    panel.start(kPanelBoe, 0);
    pick(tap, PICKER_BOOT_UBUNTU, 130, 2, 100, Input::key_on_lift); // key beats both
    panel.start(kPanelBoe, 0);
    pick({{20, 5, 21}, {100, 5, 21, true}}, PICKER_BOOT_ANDROID, 200, 1);
    assert(run.errors == 1 && panel.matrix.pointCount == 2);
    panel.start(kPanelBoe, 0);
    pick({{20, 5, 21}, {100, -1, -1, false, true}}, PICKER_BOOT_ANDROID, 200, 1);
    assert(run.errors == 1 && panel.matrix.badChecksum == 1);
}

int main()
{
    protocol_test();
    puts("PASS: synthetic Piano matrix to normalized EFI down, motion and lift");
    menu_tests();
    options_tests();
    printf("PASS: %u matrix-to-picker cases with mock EFI and watchdog\n", cases);
}
