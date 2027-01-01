// SPDX-License-Identifier: GPL-2.0-or-later
// dragprobe: the left button and the pointer as macOS has them, one line per change: ms since the start, button, x, y.
// Read-only: no event is made or listened to, so no permission is needed. Run it in the desktop's session.
//   dragprobe [SECONDS]      (default 10)
// For the three-finger drag's end (docs/drivers/keyboard.md §6a, W-539): which pointer moves come while the button is still down.
#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const double seconds = argc > 1 ? atof(argv[1]) : 10;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool first = true, button = false;
    CGPoint at = {0, 0};
    for (;;) {
        const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
        if (ms > seconds * 1000)
            return 0;
        CGEventRef event = CGEventCreate(NULL);
        if (!event) {
            fputs("dragprobe: no event source (run it in the desktop's session)\n", stderr);
            return 1;
        }
        const CGPoint now = CGEventGetLocation(event);
        CFRelease(event);
        const bool down = CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft);
        if (first || down != button || now.x != at.x || now.y != at.y)
            printf("%8.1f left=%d %.1f %.1f\n", ms, down, now.x, now.y);
        first = false;
        button = down;
        at = now;
        usleep(4000);
    }
}
