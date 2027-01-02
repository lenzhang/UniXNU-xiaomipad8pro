/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_UEFI_PICKER_GLUE_H
#define PIANO_UEFI_PICKER_GLUE_H

#include <Uefi.h>
#include <Protocol/GraphicsOutput.h>

#include "apple_picker.h"

/* Without a key or a touch for `seconds` and nothing counting down, the menu goes back to how it opened and counts down
 * resume_ms to its preferred entry. 0: nothing starts by itself, and the run ends with EFI_TIMEOUT after twice as long. */
void uefi_picker_set_idle(unsigned seconds, uint32_t resume_ms);
/* The line the next runs show until something else is set. */
void uefi_picker_set_notice(enum picker_notice notice);
/* The version WHICH shows from now on: the one in PATH, an entry's file on the ESP, .../v-1.3.12/kernel.macho or
 * .../1.3.12-0123abcd/Image (the installer's folder ends in the first 8 digits of its build). None in it, or NULL: no version. */
void uefi_picker_set_version(enum picker_version which, const CHAR16 *path);

struct pogo_uefi_kb;
struct pogo_sm8750_backend;

/* Run on the active linear BGRX mode at TPL_APPLICATION. The OS and
 * option masks come from the detected boot targets and parsed menu.
 * Callers dispatch the returned action through their existing boot path. Without one: EFI_TIMEOUT when nobody chose and
 * nothing starts by itself, EFI_UNSUPPORTED without a picture. Without any input the countdowns still run. The language the user picked stays for the
 * runs after this one.
 *
 * An optional EFI absolute pointer must report calibrated GOP-oriented axes,
 * movement and the release position, with bounded CheckEvent/GetState calls.
 * It must cancel ambiguous contacts (e.g. signal a read error on multitouch).
 * The picker borrows the interface and wait event only for this invocation. */
EFI_STATUS uefi_picker_run(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                           enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                           uint32_t countdown_ms, enum picker_action *action);

/* Optional menu-owned Pogo backend, already started with exclusive ownership.
 * Polls it alongside ConIn, then quiesces it on every return. EFI_DEVICE_ERROR
 * with a failed Pogo stop blocks loader entry and leaves action unset. */
EFI_STATUS uefi_picker_run_with_pogo(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                     enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                     uint32_t countdown_ms, enum picker_action *action,
                                     struct pogo_uefi_kb *pogo);

/* Optional SM8750 session, ready or just begun (pogo_uefi_session_begin). A begun
 * one is prepared by the menu's loop, one step a pass, and feeds keys from the
 * pass it is ready in. The countdown does not wait for it, and a menu that ends
 * first ends the preparation. Retires prepared or partially prepared hardware
 * on every exit. */
EFI_STATUS uefi_picker_run_with_sm8750(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                      enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                      uint32_t countdown_ms, enum picker_action *action,
                                      struct pogo_sm8750_backend *pogo);

#endif
