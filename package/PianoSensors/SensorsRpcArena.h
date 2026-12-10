// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "SensorsPolicy.h"
#include <PianoRam.h>

template <class Managed>
inline const char *ps_rpc_arena_problem(uint64_t pa, uint64_t bytes, Managed managed)
{
    const char *why = nullptr;
    if (ps_arena_check(pa, bytes, &why)) return why;
    if (pa < PIANO_DSP_MEMORY_SENSORS || pa + bytes > PIANO_DSP_MEMORY_SENSORS + PIANO_DSP_MEMORY_SENSORS_BYTES)
        return PIANO_DSP_MEMORY_CDSP_CARVEOUT ? "outside the sensors CDSP slice" : "outside the sensors camera slice";
    pianoram::firmwareReserved(pa, bytes, managed, nullptr, &why);
    return why;
}
