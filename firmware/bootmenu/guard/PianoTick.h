/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_MENU_TICK_H
#define PIANO_MENU_TICK_H
/* Feed only at a synchronous progress point. A timer callback would also
 * keep a hung menu alive. The caller supplies the existing polling period. */
static inline EFI_STATUS PianoMenuWait(UINTN microseconds)
{
    PianoGhWdtPing();
    /* 0: the panel work took the whole period (touch/pointer.c). */
    return microseconds ? gBS->Stall(microseconds) : EFI_SUCCESS;
}
#endif
