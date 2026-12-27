// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. All rights reserved.
// UsbPoll.h: the nub poll fallback's cadence: 1 ms while there is work, 25 ms with an empty port after 50 idle polls, 4 ms with a
// connected idle port after 250, and a snap back to 1 ms on an IRQ or a connected port.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. usb_poll_host.cpp -o /tmp/usb_poll_host && /tmp/usb_poll_host
#include <cassert>
#include <cstdio>
#include "UsbPoll.h"

using namespace pianousbhost::usbpoll;

static unsigned checks;
#define CHECK(c) do { ++checks; assert(c); } while (0)

int main()
{
    // The 250 us receive-burst window is kept as upstream has it (eligible, deliveredPendingIo).
    Window w;
    CHECK(w.rest(true, true) == 1u && w.remaining == 4u);
    CHECK(w.rest(true, false) == 1u && w.remaining == 3u);
    for (int i = 0; i < 3; ++i) CHECK(w.rest(true, false) == 1u);
    CHECK(w.remaining == 0u && w.rest(false, false) == 1u && w.remaining == 0u);

    // An active controller (an IRQ every poll) keeps 1 ms and resets the idle run.
    Window active;
    for (int i = 0; i < 300; ++i) CHECK(active.rest(false, false, true, true) == 1u && active.idlePolls == 0u);

    // Empty port: 49 idle polls at 1 ms, the 50th backs off to 25 ms and stays there.
    Window empty;
    for (unsigned i = 0; i + 1 < kEmptyBackoffPolls; ++i) CHECK(empty.rest(false, false, false, false) == 1u);
    CHECK(empty.idlePolls == kEmptyBackoffPolls - 1);
    CHECK(empty.rest(false, false, false, false) == kEmptySleepMs && empty.idlePolls == kEmptyBackoffPolls);
    for (int i = 0; i < 10; ++i) CHECK(empty.rest(false, false, false, false) == kEmptySleepMs);

    // Plug-in: a connected port snaps back to 1 ms at once (idlePolls < 250).
    CHECK(empty.rest(false, false, false, true) == 1u);
    // Connected idle: once the 250th idle poll is counted, the cadence steps to 4 ms.
    while (empty.idlePolls + 1 < kConnIdleBackoffPolls) CHECK(empty.rest(false, false, false, true) == 1u);
    CHECK(empty.rest(false, false, false, true) == kConnIdleSleepMs && empty.idlePolls == kConnIdleBackoffPolls);

    // An IRQ resets the run and snaps back to 1 ms.
    CHECK(empty.rest(false, false, true, true) == 1u && empty.idlePolls == 0u);

    // Unplugging: 50 idle polls at 1 ms, then the empty backoff.
    for (unsigned i = 0; i + 1 < kEmptyBackoffPolls; ++i) CHECK(empty.rest(false, false, false, false) == 1u);
    CHECK(empty.rest(false, false, false, false) == kEmptySleepMs);

    // A pending interrupt while empty also snaps back at once.
    CHECK(empty.rest(false, false, true, false) == 1u && empty.idlePolls == 0u);

    std::printf("usb-poll-host: %u checks ok\n", checks);
    return 0;
}
