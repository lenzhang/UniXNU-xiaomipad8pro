// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos firmware/boot-manager/PickerLogic.h
// and unixnu-boot-manager.patch. See NOTICE-full-picker-1227.md.
#pragma once
#include <Uefi.h>
#include <Protocol/GraphicsOutput.h>
#include <stdbool.h>

void piano_confirm_begin(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINTN fallback_sec);
bool piano_confirm_active(void);
bool piano_confirm_wait(EFI_INPUT_KEY *key, bool choices,
                        BOOLEAN (*poll)(EFI_INPUT_KEY *, BOOLEAN *), BOOLEAN (*failed)(void));
void piano_confirm_end(void);

/* Left and right cycle choices, or cancel a yes/no prompt. */
static inline int piano_confirm_zone(int x, int width)
{
    if (width < 3 || x < 0 || x >= width)
        return -1;
    return x < width / 3 ? 0 : x < (width * 2) / 3 ? 1 : 2;
}
