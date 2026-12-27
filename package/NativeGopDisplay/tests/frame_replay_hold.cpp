// SPDX-License-Identifier: GPL-2.0-or-later
// The real display holds behind the replay's C calls, in a library of its own: this shim's kernel types are not the display fixture's.
#define GOP_GPU_PRESENTER_HOST 1
#include "../NativeGOPPresenter.cpp"
#define EXPORT extern "C" __attribute__((visibility("default")))
static Task client;
static uint64_t hold(uint64_t ticket)
{
    const NGPHold in{ticket};
    NGPHold out{};
    if (native_gop_handoff_call(NGP_METHOD_HOLD, &client, &in, sizeof in, &out, sizeof out) != kIOReturnSuccess)
        std::abort();
    return out.ticket;
}
EXPORT void replayHoldStart(void (*sink)(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t))
{
    if (native_kext_start(nullptr, nullptr) != KERN_SUCCESS)
        std::abort();
    goptrace::sink = sink;
}
EXPORT uint64_t replayHoldTake() { return hold(0); }
EXPORT void replayHoldEnd(uint64_t ticket) { hold(ticket); }
EXPORT uint32_t replayHoldNewest() { return gophold::newest(); }
