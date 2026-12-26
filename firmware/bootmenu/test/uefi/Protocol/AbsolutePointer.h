/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_ABSOLUTE_POINTER_H
#define PICKER_MOCK_ABSOLUTE_POINTER_H

#include <Uefi.h>

#define EFI_ABSOLUTE_POINTER_PROTOCOL_GUID \
    {0x8d59d32b, 0xc655, 0x4ae9, {0x9b, 0x15, 0xf2, 0x59, 0x04, 0x99, 0x2a, 0x43}}
#define EFI_ABSP_TouchActive 1u
#define EFI_ABSP_AltActive 2u

typedef struct {
    UINT64 AbsoluteMinX, AbsoluteMinY, AbsoluteMinZ;
    UINT64 AbsoluteMaxX, AbsoluteMaxY, AbsoluteMaxZ;
    UINT32 Attributes;
} EFI_ABSOLUTE_POINTER_MODE;

typedef struct {
    UINT64 CurrentX, CurrentY, CurrentZ;
    UINT32 ActiveButtons;
} EFI_ABSOLUTE_POINTER_STATE;

typedef struct mock_pointer EFI_ABSOLUTE_POINTER_PROTOCOL;
struct mock_pointer {
    EFI_STATUS (*Reset)(EFI_ABSOLUTE_POINTER_PROTOCOL *, UINT8);
    EFI_STATUS (*GetState)(EFI_ABSOLUTE_POINTER_PROTOCOL *, EFI_ABSOLUTE_POINTER_STATE *);
    EFI_EVENT WaitForInput;
    EFI_ABSOLUTE_POINTER_MODE *Mode;
};
#endif
