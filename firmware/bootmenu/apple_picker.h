/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_APPLE_PICKER_H
#define PIANO_APPLE_PICKER_H

#include <stddef.h>
#include <stdint.h>

enum picker_item {
    PICKER_MACOS = 0, PICKER_ANDROID, PICKER_UBUNTU, PICKER_WINDOWS, PICKER_OPTIONS,
    PICKER_INSTALLER    /* a preference only: the Options page with Install or Repair selected */
};

enum picker_event {
    PICKER_TICK, PICKER_PREVIOUS, PICKER_NEXT, PICKER_CONFIRM, PICKER_BACK, PICKER_LANGUAGE, PICKER_IGNORE
};

enum picker_button {
    PICKER_BUTTON_VOLUME_UP, PICKER_BUTTON_VOLUME_DOWN, PICKER_BUTTON_POWER
};

enum picker_action {
    PICKER_NO_ACTION = 0, PICKER_BOOT_MACOS, PICKER_BOOT_ANDROID,
    PICKER_BOOT_UBUNTU, PICKER_BOOT_WINDOWS, PICKER_INSTALL, PICKER_FASTBOOT, PICKER_SHUTDOWN, PICKER_RESTART
};

/* Why the menu is there when it did not just open: one line below the entries. */
enum picker_notice {
    PICKER_NOTICE_NONE = 0, PICKER_NOTICE_MACOS_INSTALL, PICKER_NOTICE_MACOS_PAUSED, PICKER_NOTICE_MACOS_PREVIOUS,
    PICKER_NOTICE_UBUNTU_PAUSED, PICKER_NOTICE_NOT_STARTED, PICKER_NOTICE_NOT_INSTALLED, PICKER_NOTICE_REQUEST,
    PICKER_NOTICE_FASTBOOT, PICKER_NOTICE_SETTINGS, PICKER_NOTICE_COUNT
};

/* What is installed, as its folder on the ESP says: of macOS as the menu would start it, of the installer, and of the macOS that failed
 * where the previous one starts instead. */
enum picker_version { PICKER_VERSION_MACOS = 0, PICKER_VERSION_INSTALLER, PICKER_VERSION_FAILED, PICKER_VERSIONS };

enum picker_language { PICKER_CHINESE = 0, PICKER_ENGLISH, PICKER_LANGUAGES };

enum {
    PICKER_AVAIL_MACOS = 1u << PICKER_MACOS,
    PICKER_AVAIL_ANDROID = 1u << PICKER_ANDROID,
    PICKER_AVAIL_UBUNTU = 1u << PICKER_UBUNTU,
    PICKER_AVAIL_WINDOWS = 1u << PICKER_WINDOWS,
    PICKER_AVAIL_ALL = PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID | PICKER_AVAIL_UBUNTU |
                       PICKER_AVAIL_WINDOWS,
    PICKER_MAX_COUNTDOWN_MS = 9000,
    PICKER_MAX_DIMENSION = 32768,
    PICKER_ALL_OPTIONS = (1u << (PICKER_RESTART + 1)) - (1u << PICKER_INSTALL)
};

struct picker_state {
    enum picker_item selected;
    uint32_t duration_ms, remaining_ms;
    unsigned available_mask, option, option_actions;
    int in_options;
    enum picker_notice notice;      /* picker_init() clears these three; the caller sets them before the first paint */
    enum picker_language language;
    const char *versions[PICKER_VERSIONS];  /* "1.3.12" or "1.3.12-rc1"; one with any other character is not shown; NULL: not known */
};

struct picker_rect { int x, y, width, height; };

struct picker_surface {
    uint8_t *pixels;                /* Byte order B, G, R, FF (GOP reserved byte). */
    size_t bytes, stride_bytes;
    int width, height;              /* 1 through 32768, with square pixels. */
};

/* Select the preferred OS when available, otherwise the first OS or Options.
 * The countdown only runs when an OS is selected, or Install or Repair through
 * PICKER_INSTALLER, and countdown_ms is positive.
 * option_actions contains bits indexed by picker_action. */
enum picker_item picker_default_item(enum picker_item preferred, unsigned available_mask);
void picker_init(struct picker_state *state, enum picker_item preferred,
                 unsigned available_mask, unsigned option_actions, uint32_t countdown_ms);

/* Pass the ScanCode and UnicodeChar fields of EFI_INPUT_KEY from Simple Text
 * Input or Simple Text Input Ex. Unmapped keys return PICKER_IGNORE. */
enum picker_event picker_event_from_uefi_key(uint16_t scan_code, uint16_t unicode_char);

/* Translate a debounced platform button, including the tablet's power key. */
enum picker_event picker_event_from_button(enum picker_button button);

/* Caller supplies elapsed monotonic time for ticks and debounced events for keys.
 * Mapped input cancels the timer. Expiration produces one action, leaving dispatch to the caller. */
enum picker_action picker_handle(struct picker_state *state, enum picker_event event,
                                 uint32_t elapsed_ms);

/* Enabled card under a GOP pixel centre, or -1. The index belongs to the
 * current scene (selected on the main screen, option in Options). */
int picker_hit_test(const struct picker_surface *surface, const struct picker_state *state, int x, int y);

/* Full surface on initial paint (before == NULL) or on entering/leaving Options. */
struct picker_rect picker_dirty(const struct picker_surface *surface,
                                const struct picker_state *before,
                                const struct picker_state *after);

/* Paints just the intersection of clip and surface, including the black background.
 * A null clip requests the whole surface. Returns 0 for an invalid surface/state. */
int picker_render(const struct picker_surface *surface, const struct picker_state *state,
                  const struct picker_rect *clip);

#endif
