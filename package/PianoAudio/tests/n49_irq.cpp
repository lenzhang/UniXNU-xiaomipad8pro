// SPDX-License-Identifier: GPL-2.0-or-later
// Run the registered adsp_apps callbacks with a synthetic doorbell and clock.
#include "AudioDspLink.h"
#include "AudioOwnerWake.h"
#include "PianoAudioReach.h"
#include <cassert>
#include <cstdio>
using event_t = void *;
static unsigned kicks;
static uint64_t ticks;
[[maybe_unused]] static uint64_t mach_absolute_time() { return ticks; }
static uint64_t nowUs(void *) { return ticks; }
static void thread_wakeup(event_t) { ++kicks; }
struct PianoAdspChannel;
#include "irq.inc"

int main()
{
    audio_inbox_init(&gInbox);
    onState(nullptr, 1);
    audio_owner_take(&gOwnerEvents);
    GprPacket done{};
    done.src_domain = GPR_DOMAIN_ADSP;
    done.dst_domain = GPR_DOMAIN_APPS;
    done.opcode = AR_OP_WRITE_DONE;
    uint8_t b[GPR_HEADER_BYTES];
    assert(gpr_encode(b, sizeof b, &done, nullptr, 0) == sizeof b);
    for (unsigned i = 0; i <= AUDIO_INBOX_SLOTS; ++i) {
        assert(audio_owner_arm(&gOwnerEvents, true));
        ticks = i + 1;
        onReceive(nullptr, b, sizeof b);
        if (kicks != i + 1 || !gRxAtUs) {
            std::puts("WRITE_DONE left the owner asleep");
            return 1;
        }
        assert(audio_owner_take(&gOwnerEvents) == AudioWakeRx);
    }
    assert(gInbox.dropped == 1 && audio_inbox_pending(&gInbox) == AUDIO_INBOX_SLOTS);
#if __has_include("AudioPeriod.h")
    assert(gChannelState == 1);
    uint64_t t;
    for (unsigned i = 0; i < AUDIO_INBOX_SLOTS; ++i) {
        assert(audio_inbox_get_at(&gInbox, b, sizeof b, &t) == sizeof b && t == i + 1);
    }
    onState(nullptr, 0);
    onState(nullptr, 0);
    onState(nullptr, 1);
    assert(gChannelState == 3 && audio_owner_take(&gOwnerEvents) == AudioWakeState);
#endif
    std::printf("IRQ: PASS (%u wakeups, one counted drop)\n", kicks);
}
