// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/stylus/erhai-pen.c.
// The user's choice, kept for the agent, and on one screen how far the pen got.
// "numbers FILE" is piano-update's, once per start as root: the panel's numbers of this tablet (package/PianoTouch/PanelNumbers.h).
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "PenSession.h"

static void status(io_service_t touch, io_service_t charger) {
    printf("choice     %s\n", penChosen() ? "on" : "off");
    if (penNumbers(touch)) puts("numbers    of this tablet's panel: there");
    else puts("numbers    MISSING: the pen cannot write (no numbers of this tablet's panel; install the update again)");
    printf("tablet     pen %s\n", penDocked(charger) ? "attached, scan off" : "not attached");
    io_service_t pen = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenReports"));
    if (pen) {
        const int product = penProduct(pen);
        const PenKind *kind = penKindAt(penKindIndex((uint32_t)product));
        printf("bluetooth  connected: %s, product 0x%04x\n", kind->name, (unsigned)product & 0xffff);
        IOObjectRelease(pen);
    } else puts("bluetooth  no pen connected: press a side button, or pair it in Piano Monitor, Touch & Keyboard");
    printf("scan       %s\n", penProperty(touch, CFSTR("PianoPenScan")) ? "on" : "off");
    char line[1024] = "";
    size_t size = sizeof(line);
    // r5: its force, r2: its buttons, as Bluetooth brought them; penframes: what the panel saw of it (PianoTouch::penStatus).
    sysctlbyname("machdep.piano_touch_pen", line, &size, NULL, 0);
    printf("driver     %s\n", line[0] ? line : "not reported");
}

static int choose(io_service_t touch, io_service_t charger, bool on) {
    CFPreferencesSetAppValue(kPenChoice, on ? kCFBooleanTrue : kCFBooleanFalse, kPenApp);
    CFPreferencesAppSynchronize(kPenApp);
    const kern_return_t rc = penApply(touch, charger);
    if (rc != KERN_SUCCESS) {
        fprintf(stderr, "Pen request failed: 0x%x\n", rc);
        return 1;
    }
    if (on && penDocked(charger)) puts("The pen is attached; this applies once it is lifted.");
    return 0;
}

enum { kNumbersMost = 4096, kTouchWait = 10 };   // bytes, more than any form has; seconds

// The driver checks them (kIOReturnBadArgument) and says in the log what it did.
static int numbers(const char *path) {
    UInt8 bytes[kNumbersMost + 1];
    FILE *f = fopen(path, "rb");
    const size_t n = f ? fread(bytes, 1, sizeof bytes, f) : 0;
    if (f) fclose(f);
    if (!n || n > kNumbersMost) {
        fprintf(stderr, "No numbers of a panel in the file\n");
        return 1;
    }
    io_service_t touch = 0;
    for (int i = 0; !(touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"))) && i < kTouchWait; ++i) sleep(1);
    if (!touch) {
        fprintf(stderr, "Touch controller unavailable\n");
        return 1;
    }
    CFDataRef data = CFDataCreate(NULL, bytes, (CFIndex)n);
    const kern_return_t rc = data ? IORegistryEntrySetCFProperty(touch, CFSTR("PianoTouchNumbers"), data) : KERN_RESOURCE_SHORTAGE;
    if (data) CFRelease(data);
    IOObjectRelease(touch);
    if (rc != KERN_SUCCESS) fprintf(stderr, "The touch driver refused: 0x%x\n", rc);
    return rc != KERN_SUCCESS;
}

int main(int argc, char **argv) {
    const char *verb = argc == 2 ? argv[1] : "";
    if (argc == 3 && !strcmp(argv[1], "numbers")) return numbers(argv[2]);
    if (strcmp(verb, "status") && strcmp(verb, "on") && strcmp(verb, "off")) {
        fprintf(stderr, "Usage: piano-pen status|on|off\n       piano-pen numbers FILE   (root)\n");
        return 2;
    }
    io_service_t touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"));
    if (!touch) {
        fprintf(stderr, "Touch controller unavailable\n");
        return 1;
    }
    io_service_t charger = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenCharger"));
    int result = 0;
    if (strcmp(verb, "status")) result = choose(touch, charger, !strcmp(verb, "on"));
    else status(touch, charger);
    IOObjectRelease(touch);
    if (charger) IOObjectRelease(charger);
    return result;
}
