// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PianoSession.h"

enum { PianoAcknowledge = -1, PianoMarkXnu = -2 };
#define PIANO_BOOT_STORE "PianoBootGuardStore"

static inline int piano_guard_operation(const struct boot_guard_io *io, int op)
{
    if (op == PianoMarkXnu) return piano_boot_stage(io, STAGE0_BOOT_STAGE_XNU);
    if (op == PianoAcknowledge) return boot_guard_clear(io);
    if (op < 0 || op > STAGE0_ID_FASTBOOT) return -1;
    return piano_special_request(io, (unsigned)op);
}
