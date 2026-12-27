// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoBootFlagSdam.h (or selector/bootflag.h) precedes this header.
#pragma once
#include "BootInventory.h"
#include "PianoStore.h"

static inline unsigned piano_flag_target(int request)
{
    switch (request) {
        case PIANO_REQ_ONCE_MACOS: case PIANO_REQ_DEFAULT_MACOS: return STAGE0_ID_MACOS;
        case PIANO_REQ_ONCE_ANDROID: case PIANO_REQ_DEFAULT_ANDROID: return STAGE0_ID_ANDROID;
        case PIANO_REQ_ONCE_UBUNTU: case PIANO_REQ_DEFAULT_UBUNTU: return STAGE0_ID_LINUX;
        default: return 0;
    }
}

// Both public sysctls use one serialized write. A failed SDAM write cancels
// the extended target. A default change preserves every pending one-shot.
struct PianoMailbox {
    unsigned installed = 0, pending = 0;
    bool temporary = false;

    template<typename Store, typename Write>
    int apply(int request, unsigned special, Store store, Write write)
    {
        if (temporary) return EROFS;
        unsigned target = special ? special : piano_flag_target(request);
        if (target && !erhai_boot_request_allowed(installed, target)) return ENOENT;
        bool once = request == PIANO_REQ_ONCE_ANDROID || request == PIANO_REQ_ONCE_MACOS ||
                    request == PIANO_REQ_ONCE_UBUNTU || request == PIANO_REQ_ONCE_CLEAR ||
                    request == PIANO_REQ_RESET;
        if (once) {
            int error = store((int)special);
            if (error && (special || (error != ENODEV && target))) return error;
        }
        int error = write(request);
        if (error) {
            if (special) (void)store(0);
            return error;
        }
        if (once) {
            pending = target;
            if (target) (void)store(PianoAcknowledge);
        }
        return 0;
    }

    template<typename Store, typename Write>
    int next(int id, Store store, Write write)
    {
        if (temporary) return EROFS;
        switch (id) {
            case PianoAcknowledge: return store(PianoAcknowledge);
            case STAGE0_ID_NONE: return apply(PIANO_REQ_ONCE_CLEAR, 0, store, write);
            case STAGE0_ID_LINUX: return apply(PIANO_REQ_ONCE_UBUNTU, 0, store, write);
            case STAGE0_ID_ANDROID: return apply(PIANO_REQ_ONCE_ANDROID, 0, store, write);
            case STAGE0_ID_MACOS: return apply(PIANO_REQ_ONCE_MACOS, 0, store, write);
            case STAGE0_ID_MENU: case STAGE0_ID_FASTBOOT:
                return apply(PIANO_REQ_ONCE_MACOS, (unsigned)id, store, write);
            default: return EINVAL;
        }
    }
};
