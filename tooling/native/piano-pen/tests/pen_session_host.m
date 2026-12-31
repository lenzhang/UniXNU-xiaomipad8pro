// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-pen and piano-pen-agent as they are, over a made-up registry and preference store: no service of the host is asked for or
// written to. Built by run-tests.sh once with -DPIANO_PEN_AGENT and once without.
#import <AppKit/AppKit.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

enum { kTouch = 1, kCharger, kReports };
static bool hasTouch = true, hasCharger = true, connected, refused, coil = true;
static int onEdge = -1, choice = -1;   // -1: no such dictionary or preference
static int scan = -1, writes;            // what the touch driver was told last, and how often

static io_service_t fakeMatch(mach_port_t port, CFDictionaryRef matching) {
    (void)port;
    NSString *name = CFBridgingRelease(CFRetain(CFDictionaryGetValue(matching, CFSTR(kIOProviderClassKey))));
    CFRelease(matching);
    if ([name isEqual:@"PianoTouch"]) return hasTouch ? kTouch : 0;
    if ([name isEqual:@"PianoPenCharger"]) return hasCharger ? kCharger : 0;
    assert([name isEqual:@"PianoPenReports"]);
    return connected ? kReports : 0;
}
static CFTypeRef fakeRead(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)a, (void)o;
    if (entry == kCharger && CFEqual(key, CFSTR("PenCharger")) && onEdge >= 0)
        return CFBridgingRetain(@{@"Docked": onEdge ? @YES : @NO, @"Attached": onEdge == 1 && coil ? @YES : @NO});
    if (entry == kTouch && CFEqual(key, CFSTR("PianoPenScan")) && scan >= 0) return CFRetain(scan ? kCFBooleanTrue : kCFBooleanFalse);
    return NULL;
}
static CFIndex numbersGot;
static kern_return_t fakeWrite(io_registry_entry_t entry, CFStringRef key, CFTypeRef value) {
    if (CFEqual(key, CFSTR("PianoTouchNumbers"))) {
        assert(entry == kTouch && CFGetTypeID(value) == CFDataGetTypeID());
        numbersGot = CFDataGetLength(value);
        return refused ? kIOReturnBadArgument : KERN_SUCCESS;
    }
    assert(entry == kTouch && CFEqual(key, CFSTR("PianoPenScan")));
    ++writes;
    if (refused) return kIOReturnNotPrivileged;
    scan = CFBooleanGetValue(value);
    return KERN_SUCCESS;
}
#ifdef PIANO_PEN_AGENT
static dispatch_block_t later;   // what the agent put off for a second
static void second(void) { dispatch_block_t due = later; later = nil; if (due) due(); }
static IOServiceInterestCallback charged;
static kern_return_t fakeInterest(IONotificationPortRef port, io_service_t s, const io_name_t type, IOServiceInterestCallback call, void *c,
                                  io_object_t *out) {
    (void)port, (void)c, (void)out;
    assert(!strcmp(type, kIOGeneralInterest));
    if (s) charged = call;
    return s ? KERN_SUCCESS : kIOReturnBadArgument;
}
#endif
static CFPropertyListRef fakePreference(CFStringRef key, CFStringRef app) {
    assert(CFEqual(key, CFSTR("Scan")) && CFEqual(app, CFSTR("com.unixnu.piano.pen")));
    return choice < 0 ? NULL : CFRetain(choice ? kCFBooleanTrue : kCFBooleanFalse);
}
#ifndef PIANO_PEN_AGENT
static void fakeChoose(CFStringRef key, CFPropertyListRef value, CFStringRef app) {
    assert(CFEqual(key, CFSTR("Scan")) && CFEqual(app, CFSTR("com.unixnu.piano.pen")));
    choice = CFBooleanGetValue(value);
}
static int waits;
static unsigned fakeSleep(unsigned s) { waits += (int)s; if (waits == 3) hasTouch = true; return 0; }
static int fakeSysctl(const char *name, void *out, size_t *size, void *in, size_t n) {
    assert(!strcmp(name, "machdep.piano_touch_native") && !in && !n);
    strlcpy(out, "published=1 penframes=12 penrel=1", *size);
    return 0;
}
#endif
#define IOServiceGetMatchingService fakeMatch
#define IORegistryEntryCreateCFProperty fakeRead
#define IORegistryEntrySetCFProperty fakeWrite
#define IOServiceAddInterestNotification fakeInterest
#define IOObjectRelease(x) ((void)(x))
#define CFPreferencesAppSynchronize(app) ((void)(app))
#define CFPreferencesCopyAppValue fakePreference
#define CFPreferencesSetAppValue fakeChoose
#define sysctlbyname fakeSysctl
#define sleep fakeSleep
#define main program

#ifdef PIANO_PEN_AGENT
#define dispatch_after(when, queue, block) ((void)(when), later = (block))
#include "../piano-pen-agent.m"
#undef main
static void change(void) { charged(NULL, kCharger, 0, NULL); }
int main(int argc, char **argv) {
    (void)argv;
    (void)program;   // it would open the session's event loop: watchDock is all of it but the cursor
    hasCharger = argc < 2;
    onEdge = 1;
    watchDock();
    if (!hasCharger) {   // a tablet without the charger's driver: the pen is never docked
        assert(scan == 1 && writes == 1 && !charged);
        puts("piano-pen-agent PASS (no charger)");
        return 0;
    }
    assert(scan == 0 && writes == 1);   // docked at login
    change();
    assert(writes == 1);                // its battery changed
    coil = false;
    change();
    coil = true;
    change();
    assert(scan == 0 && writes == 1);   // the coil's supply paused: the pen lies there all the same
    for (int i = 0; i < 3; ++i) {       // the magnets lose it for a moment (public issue 37): the scan never goes on
        onEdge = 0;
        change();
        assert(scan == 0 && later);
        onEdge = 1;
        change();
        assert(scan == 0);
        second();
        assert(scan == 0);
    }
    writes = 1;
    onEdge = 0;
    change();
    assert(scan == 0 && writes == 1);
    second();
    assert(scan == 1 && writes == 2);   // lifted
    onEdge = 1;
    change();
    assert(scan == 0 && writes == 3 && !later);   // docked: at once
    choice = 0;                         // the user turned the pen off
    onEdge = 0;
    change();
    second();
    assert(scan == 0 && writes == 4);
    puts("piano-pen-agent PASS");
}
#else
#include "../piano-pen.c"
#undef main
static int call(const char *verb) {
    char name[] = "piano-pen", copy[16];
    strlcpy(copy, verb, sizeof copy);
    char *argv[] = {name, copy, NULL};
    return program(2, argv);
}
static int give(size_t bytes) {
    char name[] = "piano-pen", verb[] = "numbers", path[] = "/tmp/piano-pen-test.XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0 && !ftruncate(fd, (off_t)bytes) && !close(fd));
    char *argv[] = {name, verb, path, NULL};
    const int rc = program(3, argv);
    unlink(path);
    char *again[] = {name, verb, path, NULL};
    assert(program(3, again) == 1);   // no such file
    return rc;
}
static void testNumbers(void) {
    numbersGot = 0;
    assert(give(0) == 1 && give(4097) == 1 && !numbersGot);
    assert(give(988) == 0 && numbersGot == 988 && !waits && !writes);
    hasTouch = false;                 // the driver is there three seconds later
    assert(give(448) == 0 && numbersGot == 448 && waits == 3);
    refused = true;
    assert(give(988) == 1);
    refused = hasTouch = false;
    assert(give(988) == 1 && waits == 13);   // never: the start goes on
    hasTouch = true;
}
int main(void) {
    testNumbers();
    char name[] = "piano-pen";
    char *none[] = {name, NULL};
    assert(program(1, none) == 2 && call("toggle") == 2 && !writes);
    assert(call("status") == 0 && !writes && choice < 0);
    assert(call("off") == 0 && choice == 0 && scan == 0);
    assert(call("on") == 0 && choice == 1 && scan == 1);
    onEdge = 1;
    assert(call("on") == 0 && choice == 1 && scan == 0);   // docked: the choice is kept for later
    connected = true;
    assert(call("status") == 0);
    refused = true;
    assert(call("off") == 1);
    hasTouch = false;
    assert(call("status") == 1);
    puts("piano-pen PASS");
}
#endif
