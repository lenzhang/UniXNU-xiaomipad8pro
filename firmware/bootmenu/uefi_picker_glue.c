/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_glue.h"
#include "pogo_sm8750_backend.h"
#include "pogo_uefi_kb.h"
#include "piano_gh_wdt.h"
#include "touch/pointer.h"
#include "touch/confirm.h"

#include <Protocol/AbsolutePointer.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include "guard/PianoTick.h"

static uint64_t idle_ns = 15000000000ULL; /* menu/config.py DEFAULT_FALLBACK_TIMEOUT */
static uint32_t idle_resume_ms;
static enum picker_notice shown_notice;
static enum picker_language shown_language;

void uefi_picker_set_idle(unsigned seconds, uint32_t resume_ms)
{
    idle_ns = (uint64_t)seconds * 1000000000ULL;
    idle_resume_ms = resume_ms;
}

void uefi_picker_set_notice(enum picker_notice notice)
{
    shown_notice = notice;
}

static char versions[PICKER_VERSIONS][24];

static bool hex_digit(CHAR16 c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

void uefi_picker_set_version(enum picker_version which, const CHAR16 *path)
{
    versions[which][0] = 0;
    while (path && *path) {
        const CHAR16 *name = path;
        while (*path && *path != '/' && *path != '\\')
            ++path;
        const CHAR16 *end = path, *build = path;
        while (*path == '/' || *path == '\\')
            ++path;
        bool payload = end - name > 2 && name[0] == 'v' && name[1] == '-';
        if (payload)
            name += 2;
        while (build > name && end - build < 8 && hex_digit(build[-1]))
            --build;
        bool marked = end - build == 8 && build > name && build[-1] == '-';
        if (marked)
            end = build - 1;
        if (!*path || !(payload || marked))     /* a file, or a folder of another kind */
            continue;
        if (name[0] < '0' || name[0] > '9' || (size_t)(end - name) >= sizeof versions[which])
            continue;
        char *to = versions[which];
        while (name < end)
            *to++ = (char)*name++;
        *to = 0;
        return;
    }
}

static void open_menu(struct picker_state *state, enum picker_item preferred, unsigned available_mask,
                      unsigned option_actions, uint32_t countdown_ms)
{
    picker_init(state, preferred, available_mask, option_actions, countdown_ms);
    state->notice = shown_notice;
    state->language = shown_language;
    for (unsigned i = 0; i < PICKER_VERSIONS; ++i)
        state->versions[i] = versions[i][0] ? versions[i] : NULL;
}

enum {
    POLL_US = 10000,
    REPAINT_NS = 33000000,
    CONFIRM_QUIET_NS = 600000000, /* UsbKbDxe starts repeating after 500 ms. */
    TAP_MIN_NS = 35000000, /* The panel is read by hand in 39 ms: a short tap is down in one read and up in the next. */
    TAP_MAX_NS = 750000000,
    TAP_QUIET_NS = 100000000,
    NS_PER_MS = 1000000
};

static int surface_from_gop(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, struct picker_surface *surface)
{
    if (!gop || !gop->Mode || !gop->Mode->Info)
        return 0;

    const EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode = gop->Mode;
    const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = mode->Info;
    if (info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor ||
        !mode->FrameBufferBase || mode->FrameBufferBase > UINTPTR_MAX ||
        !mode->FrameBufferSize || mode->FrameBufferSize - 1 > UINTPTR_MAX - mode->FrameBufferBase ||
        !info->HorizontalResolution || info->HorizontalResolution > PICKER_MAX_DIMENSION ||
        !info->VerticalResolution || info->VerticalResolution > PICKER_MAX_DIMENSION ||
        info->PixelsPerScanLine < info->HorizontalResolution ||
        (uint64_t)info->PixelsPerScanLine * 4 > SIZE_MAX)
        return 0;

    surface->pixels = (uint8_t *)(uintptr_t)mode->FrameBufferBase;
    surface->bytes = mode->FrameBufferSize;
    surface->stride_bytes = (size_t)info->PixelsPerScanLine * 4;
    surface->width = (int)info->HorizontalResolution;
    surface->height = (int)info->VerticalResolution;
    return 1;
}

/* A console that fails reads as one without a key: the cover, the panel and the countdown go on. */
static void read_picker_event(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, struct pogo_uefi_kb *pogo,
                              bool *pogo_first, bool *from_pogo, enum picker_event *event)
{
    struct pogo_uefi_key cover_key;
    if (pogo && *pogo_first && pogo_uefi_kb_read_key(pogo, &cover_key) == EFI_SUCCESS) {
        *from_pogo = true;
        *event = cover_key.event;
        *pogo_first = false;
        return;
    }
    if (input && input->ReadKeyStroke) {
        EFI_INPUT_KEY key;
        if (input->ReadKeyStroke(input, &key) == EFI_SUCCESS) {
            *event = picker_event_from_uefi_key(key.ScanCode, key.UnicodeChar);
            if (*event != PICKER_IGNORE) {
                *pogo_first = true;
                return;
            }
        }
    }
    if (pogo && !*pogo_first && pogo_uefi_kb_read_key(pogo, &cover_key) == EFI_SUCCESS) {
        *from_pogo = true;
        *event = cover_key.event;
    }
}

/* A provider of the system, borrowed when the panel of our own does not open. No
 * device reset, event ownership or controller state to unwind. Revalidate before
 * using an interface across a stall or a wait-notify callback. Never switch
 * sources mid-gesture. */
static EFI_ABSOLUTE_POINTER_PROTOCOL *absolute_pointer(void)
{
    static EFI_GUID guid = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    void *interface = NULL;
    if (!gBS->LocateProtocol || gBS->LocateProtocol(&guid, NULL, &interface) != EFI_SUCCESS)
        return NULL;
    return interface;
}

struct contact {
    EFI_ABSOLUTE_POINTER_PROTOCOL *source;
    EFI_ABSOLUTE_POINTER_MODE axes;
    uint64_t pressed, quiet_until;
    bool down, drained, owned;
    int target;
};

/* Inclusive endpoints. Find floor((value-low)*last/span) without ever
 * multiplying a potentially full-width EFI coordinate by a pixel count. */
static int pixel_index(uint64_t value, uint64_t low, uint64_t high, int size)
{
    if (value < low || value > high)
        return -1;
    uint64_t span = high - low;
    unsigned last = (unsigned)size - 1;
    unsigned left = 0, right = last;
    while (left < right) {
        unsigned mid = (left + right + 1) / 2;
        uint64_t threshold = mid * (span / last) + (mid * (span % last) + last - 1) / last;
        if (value - low >= threshold)
            left = mid;
        else
            right = mid - 1;
    }
    return (int)left;
}

static void contact_start(struct contact *c, const struct picker_surface *surface, bool resume)
{
    /* Our own panel first. ConSplitterDxe publishes this protocol for its virtual
     * console at every start, with or without a device behind it: asked first, it
     * hides the panel and never reports a finger. */
    EFI_ABSOLUTE_POINTER_PROTOCOL *p = piano_pointer_open(surface->height > surface->width, resume);
    c->owned = p != NULL;
    if (!p)
        p = absolute_pointer();
    if (!p || !p->Mode || !p->GetState || !p->WaitForInput || !gBS->CheckEvent ||
        p->Mode->AbsoluteMaxX <= p->Mode->AbsoluteMinX || p->Mode->AbsoluteMaxY <= p->Mode->AbsoluteMinY)
        return;
    c->source = p;
    c->axes = *p->Mode;
}

/* CheckEvent also drives providers which poll only in their wait notifier.
 * Consume at most one report each pass, at application TPL. */
static bool contact_poll(struct contact *c, EFI_ABSOLUTE_POINTER_STATE *sample)
{
    EFI_ABSOLUTE_POINTER_PROTOCOL *p = c->source;
    if (!p)
        return false;
    if (c->owned && !piano_pointer_service())
        goto detached;
    if ((!c->owned && absolute_pointer() != p) || !p->WaitForInput)
        goto detached;
    EFI_STATUS status = gBS->CheckEvent(p->WaitForInput);
    if (status == EFI_NOT_READY) {
        /* Discard queued input from before the first paint. A finger
         * already reported down remains ineligible until it lifts. */
        c->drained = true;
        return false;
    }
    if (status != EFI_SUCCESS || (!c->owned && absolute_pointer() != p) || !p->GetState || !p->Mode ||
        p->Mode->AbsoluteMinX != c->axes.AbsoluteMinX || p->Mode->AbsoluteMaxX != c->axes.AbsoluteMaxX ||
        p->Mode->AbsoluteMinY != c->axes.AbsoluteMinY || p->Mode->AbsoluteMaxY != c->axes.AbsoluteMaxY)
        goto detached;
    status = p->GetState(p, sample);
    if (status == EFI_SUCCESS || status == EFI_NOT_READY)
        return status == EFI_SUCCESS;
detached:
    if (c->owned)
        piano_pointer_close();
    c->source = NULL;
    return false;
}

static int contact_update(struct contact *c, const EFI_ABSOLUTE_POINTER_STATE *sample,
                          const struct picker_surface *surface, const struct picker_state *state,
                          uint64_t now, bool key)
{
    if (key)
        c->target = -1;
    if (!sample)
        return -1;

    int x = pixel_index(sample->CurrentX, c->axes.AbsoluteMinX, c->axes.AbsoluteMaxX, surface->width);
    int y = pixel_index(sample->CurrentY, c->axes.AbsoluteMinY, c->axes.AbsoluteMaxY, surface->height);
    int hit = state ? picker_hit_test(surface, state, x, y) :
                      (y < 0 ? -1 : piano_confirm_zone(x, surface->width));
    if (sample->ActiveButtons) {
        if (!c->down) {
            c->down = true;
            c->pressed = now;
            c->target = c->drained && !key && now >= c->quiet_until ? hit : -1;
        }
        /* AbsolutePointer has no contact count. A provider must suppress
         * ambiguous gestures or report a conflict through lift. */
        if (sample->ActiveButtons != EFI_ABSP_TouchActive || hit != c->target)
            c->target = -1;
        return -1;
    }
    if (!c->down)
        return -1;
    c->down = false;
    c->quiet_until = now + TAP_QUIET_NS;
    uint64_t held = now - c->pressed;
    if (held < TAP_MIN_NS || held > TAP_MAX_NS || hit != c->target)
        return -1;
    return hit;
}

/* A separate question must drain its own input. Reuse the card gesture
 * rules, including drag cancellation and keyboard precedence. */
static struct {
    struct contact contact;
    struct picker_surface surface;
    uint64_t start, limit;
} confirmation;

void piano_confirm_begin(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINTN fallback_sec)
{
    if (!surface_from_gop(gop, &confirmation.surface))
        return;
    confirmation.contact = (struct contact){0};
    confirmation.start = GetPerformanceCounter();
    confirmation.limit = (uint64_t)(fallback_sec ? fallback_sec : 1) * 1000 * NS_PER_MS;
    contact_start(&confirmation.contact, &confirmation.surface, true);
}

bool piano_confirm_active(void)
{
    return confirmation.contact.source != NULL;
}

bool piano_confirm_wait(EFI_INPUT_KEY *key, bool choices,
                        BOOLEAN (*poll)(EFI_INPUT_KEY *, BOOLEAN *), BOOLEAN (*failed)(void))
{
    uint64_t idle = GetTimeInNanoSecond(GetPerformanceCounter() - confirmation.start);
    while (!failed()) {
        EFI_ABSOLUTE_POINTER_STATE sample;
        bool received = contact_poll(&confirmation.contact, &sample);
        bool keyed = poll(key, NULL);
        uint64_t now = GetTimeInNanoSecond(GetPerformanceCounter() - confirmation.start);
        int zone = contact_update(&confirmation.contact, received ? &sample : NULL,
                                  &confirmation.surface, NULL, now, keyed);
        if (keyed)
            return true;
        if (now - idle >= confirmation.limit)
            return false;
        if (zone >= 0) {
            *key = (EFI_INPUT_KEY){0};
            if (zone == 1)
                key->UnicodeChar = '\r';
            else if (choices)
                key->ScanCode = zone == 0 ? SCAN_UP : SCAN_DOWN;
            else
                key->ScanCode = SCAN_ESC;
            return true;
        }
        if (PianoMenuWait(piano_pointer_delay(POLL_US)) != EFI_SUCCESS)
            return false;
    }
    return false;
}

void piano_confirm_end(void)
{
    if (confirmation.contact.owned)
        piano_pointer_close();
    confirmation.contact = (struct contact){0};
}

/* One step of a cover's controller that gets ready while the menu is up; its
 * keyboard once it is. One that fails, or that fastboot has stopped, is let go:
 * *cover is NULL then, and the menu goes on with the other inputs. */
static struct pogo_uefi_kb *cover_keyboard(struct pogo_sm8750_backend **cover)
{
    enum pogo_sm8750_state state = pogo_sm8750_step(*cover);
    if (state == POGO_SM8750_PREPARING)
        return NULL;
    struct pogo_uefi_kb *keyboard = pogo_sm8750_keyboard(*cover);
    if (!keyboard) {
        (void)pogo_sm8750_stop(*cover); /* a failed stop is sticky: the exit below reports it */
        *cover = NULL;
    }
    return keyboard;
}

static EFI_STATUS run_picker(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                             enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                             uint32_t countdown_ms, enum picker_action *action,
                             struct pogo_uefi_kb *pogo, struct pogo_sm8750_backend *cover)
{
    struct picker_surface surface;
    struct picker_state state;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input = gST->ConIn;

    *action = PICKER_NO_ACTION;
    if (!surface_from_gop(gop, &surface))
        return EFI_UNSUPPORTED;
    open_menu(&state, preferred, available_mask, option_actions, countdown_ms);
    if (!picker_render(&surface, &state, NULL))
        return EFI_UNSUPPORTED;

    /* Piano uses ArmArchTimerLib with an increasing 64-bit counter. Start the
     * countdown after the initial frame, then charge rendering and polling time. */
    uint64_t start = GetPerformanceCounter();
    uint64_t deadline = (uint64_t)state.duration_ms * NS_PER_MS;
    uint64_t last_tick = 0, last_confirm = 0, activity = 0;
    int confirm_guard = 0;
    bool pogo_first = false;
    struct contact contact = {0};
    contact_start(&contact, &surface, false);
    EFI_STATUS status;
    for (;;) {
        enum picker_event event = PICKER_IGNORE;
        bool from_pogo = false;
        EFI_ABSOLUTE_POINTER_STATE sample;
        bool received = contact_poll(&contact, &sample);
        EFI_TPL tpl = gBS->RaiseTPL(TPL_CALLBACK);
        if (!pogo && cover)
            pogo = cover_keyboard(&cover);
        if (pogo && pogo->state != POGO_UEFI_RUNNING)
            pogo = NULL, cover = NULL; /* stopped under the menu (fastboot has its bus): the caller retires it */
        if (pogo)
            pogo_uefi_kb_poll(pogo, GetTimeInNanoSecond(GetPerformanceCounter() - start) / NS_PER_MS);
        read_picker_event(input, pogo, &pogo_first, &from_pogo, &event);
        gBS->RestoreTPL(tpl);

        uint64_t now = GetTimeInNanoSecond(GetPerformanceCounter() - start);
        struct picker_state before = state;

        /* Mapped keys retain priority even at expiry. An unfinished tap
         * never changes focus or extends the deadline. Expiry beats lift. */
        int hit = contact_update(&contact, received ? &sample : NULL, &surface, &state,
                                 now, event != PICKER_IGNORE);
        if (event == PICKER_CONFIRM && !from_pogo) {
            if (confirm_guard && now - last_confirm < CONFIRM_QUIET_NS)
                event = PICKER_IGNORE;
            last_confirm = now;
        } else if (event != PICKER_IGNORE && event != PICKER_CONFIRM) {
            confirm_guard = 0;
        }

        if (event != PICKER_IGNORE) {
            *action = picker_handle(&state, event, 0);
            shown_language = state.language;
            if (!before.in_options && state.in_options && !from_pogo)
                confirm_guard = 1;
        } else if (state.remaining_ms && now >= deadline) {
            *action = picker_handle(&state, PICKER_TICK, state.remaining_ms);
        } else if (hit >= 0) {
            state.remaining_ms = 0;
            if (state.in_options)
                state.option = (unsigned)hit;
            else
                state.selected = (enum picker_item)hit;
            *action = picker_handle(&state, PICKER_CONFIRM, 0);
        } else if (state.remaining_ms && now - last_tick >= REPAINT_NS) {
            uint32_t ms = (uint32_t)((now - last_tick) / NS_PER_MS);
            last_tick += (uint64_t)ms * NS_PER_MS;
            *action = picker_handle(&state, PICKER_TICK, ms);
        }

        status = EFI_SUCCESS;
        if (*action != PICKER_NO_ACTION)
            break;

        if (event != PICKER_IGNORE || hit >= 0)
            activity = now;
        bool reopened = false;
        if (!state.remaining_ms && now - activity >= (idle_resume_ms ? idle_ns : 2 * idle_ns)) {
            if (idle_resume_ms)
                open_menu(&state, preferred, available_mask, option_actions, idle_resume_ms);
            if (!state.remaining_ms) {
                status = EFI_TIMEOUT;
                break;
            }
            last_tick = now;
            deadline = now + (uint64_t)state.duration_ms * NS_PER_MS;
            contact.target = -1;
            confirm_guard = 0;
            reopened = true;
        }

        struct picker_rect dirty = picker_dirty(&surface, reopened ? NULL : &before, &state);
        if (dirty.width)
            picker_render(&surface, &state, &dirty);

        /* The picker loop is alive: ping the FD's pre-XNU watchdog here, never
         * from a periodic timer event (that would keep a spinning DXE alive). */
        UINTN wait = piano_pointer_delay(POLL_US);
        if (cover && !pogo)
            wait = pogo_sm8750_delay(cover, (unsigned)wait);
        status = PianoMenuWait(wait);
        if (status != EFI_SUCCESS)
            break;
    }
    if (contact.owned)
        piano_pointer_close();
    return status;
}

EFI_STATUS uefi_picker_run_with_pogo(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                     enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                     uint32_t countdown_ms, enum picker_action *action,
                                     struct pogo_uefi_kb *pogo)
{
    if (pogo && pogo->state != POGO_UEFI_RUNNING) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    EFI_STATUS status = run_picker(gop, preferred, available_mask, option_actions, countdown_ms, action, pogo, NULL);
    if (pogo && !pogo_uefi_kb_quiesce(pogo)) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    return status;
}

EFI_STATUS uefi_picker_run(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                           enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                           uint32_t countdown_ms, enum picker_action *action)
{
    return uefi_picker_run_with_pogo(gop, preferred, available_mask, option_actions, countdown_ms, action, NULL);
}

EFI_STATUS uefi_picker_run_with_sm8750(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                      enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                      uint32_t countdown_ms, enum picker_action *action,
                                      struct pogo_sm8750_backend *pogo)
{
    if (pogo && (pogo->sealed || pogo->state == POGO_SM8750_STOP_FAILED)) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    struct pogo_uefi_kb *keyboard = pogo ? pogo_sm8750_keyboard(pogo) : NULL;
    struct pogo_sm8750_backend *cover = pogo && pogo->state == POGO_SM8750_PREPARING ? pogo : NULL;
    EFI_STATUS status = run_picker(gop, preferred, available_mask, option_actions, countdown_ms, action, keyboard, cover);
    EFI_TPL tpl = gBS->RaiseTPL(TPL_CALLBACK);
    bool stopped = !pogo || pogo_sm8750_stop(pogo);
    gBS->RestoreTPL(tpl);
    if (!stopped) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    return status;
}
