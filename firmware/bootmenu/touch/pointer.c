// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos firmware/boot-manager/ErhaiTouch.c.
// See NOTICE-full-picker-1227.md. Do the transfers at application TPL.
// The wait notifier only publishes the outstanding change.
#include "pointer.h"
#include "controller.h"
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

struct panel_summary piano_panel_summary;
static EFI_ABSOLUTE_POINTER_MODE mode;
static EFI_ABSOLUTE_POINTER_STATE state;
static bool changed, more, held;
static UINT64 start, due;

static UINT64 elapsed(void)
{
    return GetTimeInNanoSecond(GetPerformanceCounter() - start);
}

static void EFIAPI notify(EFI_EVENT event, void *context)
{
    (void)context;
    if (changed)
        gBS->SignalEvent(event);
}

static EFI_STATUS EFIAPI get_state(EFI_ABSOLUTE_POINTER_PROTOCOL *self, EFI_ABSOLUTE_POINTER_STATE *out)
{
    (void)self;
    if (!changed)
        return EFI_NOT_READY;
    *out = state;
    changed = false;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI reset(EFI_ABSOLUTE_POINTER_PROTOCOL *self, BOOLEAN extended)
{
    (void)self;
    (void)extended;
    held = state.ActiveButtons != 0;
    changed = false;
    return EFI_SUCCESS;
}

static EFI_ABSOLUTE_POINTER_PROTOCOL pointer = {reset, get_state, NULL, &mode};

EFI_ABSOLUTE_POINTER_PROTOCOL *piano_pointer_open(bool portrait, bool resume)
{
    uint32_t x, y;
    piano_panel_summary = (struct panel_summary){.phase = "event"};
    start = GetPerformanceCounter();
    if (!gBS->CreateEventEx || !gBS->SignalEvent || !gBS->CloseEvent || !gBS->CheckEvent)
        return NULL;
    if (gBS->CreateEventEx(EVT_NOTIFY_WAIT, TPL_CALLBACK, notify, NULL, NULL,
                           &pointer.WaitForInput) != EFI_SUCCESS)
        return NULL;
    piano_panel_summary.phase = "image";
    if (!panel_open(portrait, resume, &x, &y)) {
        piano_pointer_close();
        return NULL;
    }
    mode.AbsoluteMaxX = x;
    mode.AbsoluteMaxY = y;
    state = (EFI_ABSOLUTE_POINTER_STATE){0};
    due = 0;
    more = true;
    pointer.Reset(&pointer, 0);
    return &pointer;
}

bool piano_pointer_service(void)
{
    if (!pointer.WaitForInput)
        return false;
    UINT64 now = elapsed();
    if (changed || now < due)
        return true;
    struct panel_sample sample;
    unsigned wait;
    enum panel_result result = panel_step(now / 1000000, &sample, &wait);
    if (result == PANEL_FAILED) {
        piano_pointer_close();
        return false;
    }
    if (more && result != PANEL_MORE && !piano_panel_summary.setup_ms)
        piano_panel_summary.setup_ms = (uint32_t)(now / 1000000);
    more = result == PANEL_MORE;
    due = wait ? elapsed() + (UINT64)wait * 1000000 : 0;
    if (result == PANEL_CHANGED) {
        state.CurrentX = sample.x;
        state.CurrentY = sample.y;
        state.ActiveButtons = sample.contact == PANEL_UP ? 0 : EFI_ABSP_TouchActive;
        if (sample.contact == PANEL_CONFLICT)
            state.ActiveButtons |= EFI_ABSP_AltActive;
        if (!state.ActiveButtons)
            held = false;
        changed = !held;
    }
    return true;
}

UINTN piano_pointer_delay(UINTN poll_us)
{
    if (!more)
        return poll_us;
    UINT64 now = elapsed();
    if (now >= due)
        return 0;
    UINT64 us = (due - now + 999) / 1000;
    return us < poll_us ? (UINTN)us : poll_us;
}

void piano_pointer_close(void)
{
    if (pointer.WaitForInput) {
        if (!piano_panel_summary.setup_ms)
            piano_panel_summary.setup_ms = (uint32_t)(elapsed() / 1000000);
        panel_close();
        gBS->CloseEvent(pointer.WaitForInput);
        pointer.WaitForInput = NULL;
    }
    more = changed = false;
}
