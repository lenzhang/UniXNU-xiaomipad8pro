// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOLib.h>

// The ADSP and CDSP share one AOSS QMP mailbox and one transaction owner.
// Hold it through the link handshake, the send, and its completion or unwind.
extern "C" uint32_t piano_aoss_mailbox_owner;

class PianoAossMailboxGuard {
public:
    PianoAossMailboxGuard() = default;
    PianoAossMailboxGuard(const PianoAossMailboxGuard &) = delete;
    PianoAossMailboxGuard &operator=(const PianoAossMailboxGuard &) = delete;

    bool take(unsigned tries = 500)   // 10 ms apart
    {
        for (unsigned i = 0; i < tries; ++i) {
            uint32_t free = 0;
            if (__atomic_compare_exchange_n(&piano_aoss_mailbox_owner, &free, 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                held = true;
                return true;
            }
            IOSleep(10);
        }
        return false;
    }

    ~PianoAossMailboxGuard()
    {
        if (held) __atomic_store_n(&piano_aoss_mailbox_owner, 0u, __ATOMIC_RELEASE);
    }

private:
    bool held = false;
};
