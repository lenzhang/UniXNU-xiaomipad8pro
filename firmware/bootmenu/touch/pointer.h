/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <Uefi.h>
#include <Protocol/AbsolutePointer.h>
#include <stdbool.h>

/* MdePkg defines the support flag and TouchActive only; UEFI also names the AltActive state bit. */
#ifndef EFI_ABSP_AltActive
#define EFI_ABSP_AltActive  0x00000002
#endif

/* Private to the menu, like the donor. No system protocol installation
 * and no callbacks survive a return to the launcher. */
EFI_ABSOLUTE_POINTER_PROTOCOL *piano_pointer_open(bool portrait, bool resume);
bool piano_pointer_service(void);
UINTN piano_pointer_delay(UINTN poll_us);
void piano_pointer_close(void);
