// SPDX-License-Identifier: GPL-2.0-or-later
// Whether the desktop is drawn and scanned as UBWC tiles (SurfacePixels.h). Metal in WindowServer lays the pixels out and the display
// reads them, so both must have the same answer for as long as that WindowServer lives: machdep.native_gop_flip_compressed (seeded from
// native-gop-display-flip-compressed, default 1 since pad1 Batch D 2026-12-27, =0 rows) is only what the next one gets. PianoA830
// asks here for each connection it opens (NGP_METHOD_DESKTOP_TILES) and tells the process in its device information.
#pragma once
#include <stdint.h>

namespace goptiles {

struct Desktop {
    uint32_t wanted = 0;
    uint64_t state = 0;   // the WindowServer (its pid) in the high word, what it draws in the low one

    void want(bool on) { __atomic_store_n(&wanted, on ? 1u : 0u, __ATOMIC_RELEASE); }
    bool wants() const { return __atomic_load_n(&wanted, __ATOMIC_ACQUIRE); }
    bool active() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & 1; }

    // A process opens the GPU; windowServer is its pid if it is WindowServer, else 0. Its answer.
    bool connected(uint32_t windowServer)
    {
        uint64_t now = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
        while (windowServer && uint32_t(now >> 32) != windowServer) {
            const uint64_t next = uint64_t(windowServer) << 32 | wants();
            if (__atomic_compare_exchange_n(&state, &now, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                now = next;
        }
        return now & 1;
    }
};
extern Desktop desktop;   // NativeGOPPresenter.cpp. Never inline: the kext build keeps one copy for each object then

}  // namespace goptiles
