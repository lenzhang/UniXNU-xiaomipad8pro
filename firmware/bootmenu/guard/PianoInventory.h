/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_INVENTORY_H
#define PIANO_INVENTORY_H
#include "PianoSession.h"

/* A shared EFI configuration table transports a u32, never a pointer
 * into an OS address space. ADT writes the native LE value. FDT uses BE. */
#define PIANO_INVENTORY_GUID {0x8e33af76,0x2274,0x481d,{0x94,0xad,0xe5,0xf9,0x26,0xcf,0xc2,0xbb}}
#define PIANO_INSTALLED_PROPERTY "piano,installed-os"
#define PIANO_TEMP_PROPERTY "piano,temporary"
/* A table of its own: the start menu's touch and keyboard result, one line of
 * ASCII text, which DarwinBoot copies to /chosen/piano-menu. */
#define PIANO_MENU_GUID {0xf45df12d,0x0c08,0x4326,{0xa8,0xee,0x92,0xa9,0x5b,0x06,0xdf,0x73}}

struct piano_inventory {
    stage0_u32 installed, temporary;
};

static inline void piano_inventory_adt(const struct piano_inventory *inv,
    stage0_u8 *installed, unsigned installed_len, stage0_u8 *temporary, unsigned temporary_len)
{
    if (!inv) return;
    if (installed && installed_len == 4) boot_guard_put32(installed, inv->installed);
    if (temporary && temporary_len == 4) boot_guard_put32(temporary, inv->temporary);
}
#endif
