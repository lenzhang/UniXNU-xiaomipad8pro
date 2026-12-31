// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/stylus/erhai-pen.c.
// The user's choice, kept for the agent, and on one screen how far the pen got.
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include "PenSession.h"

static void status(io_service_t touch, io_service_t charger) {
    printf("choice     %s\n", penChosen() ? "on" : "off");
    printf("tablet     pen %s\n", penDocked(charger) ? "attached, scan off" : "not attached");
    io_service_t pen = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenReports"));
    printf("bluetooth  %s\n", pen ? "connected" : "no pen connected: press a side button, or pair it in Piano Monitor, Touch & Keyboard");
    if (pen) IOObjectRelease(pen);
    printf("scan       %s\n", penProperty(touch, CFSTR("PianoPenScan")) ? "on" : "off");
    char line[1024] = "";
    size_t size = sizeof(line);
    sysctlbyname("machdep.piano_touch_native", line, &size, NULL, 0);
    const char *frames = strstr(line, "penframes=");
    printf("frames     %s\n", frames ? frames : "not reported");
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

int main(int argc, char **argv) {
    const char *verb = argc == 2 ? argv[1] : "";
    if (strcmp(verb, "status") && strcmp(verb, "on") && strcmp(verb, "off")) {
        fprintf(stderr, "Usage: piano-pen status|on|off\n");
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
