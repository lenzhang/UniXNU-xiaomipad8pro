/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

/* Runtime BR_SP ablation switch bits (selectable via /var/tmp/piano-direct-trace
 * line `ablate=<letters>`, e.g. `ablate=A`, `ablate=AF`, `ablate=none`):
 *   A: early preamble disabled for all graphics variants
 *   B: ir3 preamble optimisation & UBO promotion off (live ldc reads)
 *   C: register shadow/dedup off (every state register emitted per draw)
 *   D: all SP_*_CONST_CONFIG volatile + CP_WAIT_FOR_IDLE before CONST_CONFIG & LOAD_STATE6
 *   E: CP_WAIT_FOR_IDLE emitted after every draw in a pass
 *   F: mergedregs off for graphics variants
 *   G: sysmem forced instead of GMEM for non-mandatory-GMEM passes
 */
enum {
    PIANO_BRSP_ABLATE_NONE = 0u,
    PIANO_BRSP_ABLATE_A    = 1u << 0,
    PIANO_BRSP_ABLATE_B    = 1u << 1,
    PIANO_BRSP_ABLATE_C    = 1u << 2,
    PIANO_BRSP_ABLATE_D    = 1u << 3,
    PIANO_BRSP_ABLATE_E    = 1u << 4,
    PIANO_BRSP_ABLATE_F    = 1u << 5,
    PIANO_BRSP_ABLATE_G    = 1u << 6,

    /* Switches that change compiled shader binaries / ir3 variant metadata and
     * therefore require a separate pipeline cache key compiled on demand. */
    PIANO_BRSP_ABLATE_COMPILE_MASK =
        PIANO_BRSP_ABLATE_A | PIANO_BRSP_ABLATE_B | PIANO_BRSP_ABLATE_F,
};
