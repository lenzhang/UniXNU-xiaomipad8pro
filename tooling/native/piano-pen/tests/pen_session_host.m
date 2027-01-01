// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-pen and piano-pen-agent as they are, over a made-up registry and preference store: no service of the host is asked for or
// written to. Built by run-tests.sh once with -DPIANO_PEN_AGENT and once without.
#import <AppKit/AppKit.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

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
static int product = 0x5081;
static CFTypeRef fakeSearch(io_registry_entry_t entry, const io_name_t plane, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)a;
    assert(entry == kReports && !strcmp(plane, kIOServicePlane) && CFEqual(key, CFSTR("ProductID")) && o & kIORegistryIterateParents);
    return CFBridgingRetain(@(product));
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
static IOServiceMatchingCallback pens;   // a pen came or went
static int left;                         // in the one iterator there is
static kern_return_t fakeWatch(IONotificationPortRef port, const io_name_t type, CFDictionaryRef matching, IOServiceMatchingCallback call, void *c,
                               io_iterator_t *out) {
    (void)port, (void)type, (void)c;
    pens = call;
    left = 0;
    *out = 9;
    return fakeMatch(0, matching) ? KERN_SUCCESS : KERN_SUCCESS;
}
static kern_return_t fakeMatchAll(mach_port_t port, CFDictionaryRef matching, io_iterator_t *out) {
    left = fakeMatch(port, matching) != 0;
    *out = 9;
    return KERN_SUCCESS;
}
static io_object_t fakeNext(io_iterator_t all) { (void)all; return left ? (left = 0, kReports) : 0; }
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
    assert(!strcmp(name, "machdep.piano_touch_pen") && !in && !n);
    strlcpy(out, "connected=1 model=3 penframes=12", *size);
    return 0;
}
#endif
#define IOServiceGetMatchingService fakeMatch
#define IORegistryEntryCreateCFProperty fakeRead
#define IORegistryEntrySetCFProperty fakeWrite
#define IORegistryEntrySearchCFProperty fakeSearch
#define IOServiceAddMatchingNotification fakeWatch
#define IOServiceGetMatchingServices fakeMatchAll
#define IOIteratorNext fakeNext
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
// What the setup program, a shell script here, was told until its input ended.
static NSString *toldTo(NSString *place, bool ended) {
    NSString *text = nil;
    for (int i = 0; i < 400; ++i, usleep(10000)) {
        text = [NSString stringWithContentsOfFile:place encoding:NSUTF8StringEncoding error:NULL];
        if ([text hasSuffix:ended ? @"end\n" : @"\n"]) break;
    }
    return text;
}
static void radioPen(void) {
    NSString *folder = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString], *got = [folder stringByAppendingPathComponent:@"got"];
    assert([NSFileManager.defaultManager createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:NULL]);
    keeperTool = [folder stringByAppendingPathComponent:@"tool"];
    NSString *script = [NSString stringWithFormat:@"#!/bin/sh\n{ echo \"$*\"; while read line; do echo \"$line\"; done; echo end; } >> '%@'\n", got];
    assert([script writeToFile:keeperTool atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    assert(!chmod(keeperTool.fileSystemRepresentation, 0755));
    connected = true;
    product = 0x4d80;
    pens(NULL, 9);
    assert(!keeper);                    // the M80p needs none
    connected = false;
    pens(NULL, 9);
    product = 0x5081;
    connected = true;
    pens(NULL, 9);
    assert(keeper);
    NSTask *const first = keeper;
    pens(NULL, 9);
    assert(keeper == first);            // one for a connection
    onEdge = 0;
    change();
    dark = true;
    tellKeeper();
    connected = false;
    pens(NULL, 9);
    assert(!keeper && [toldTo(got, true) isEqual:@"keep\nlifted=0 screen=1\nlifted=1 screen=1\nlifted=1 screen=0\nend\n"]);
    change();                           // nobody listens
    connected = true;                   // the pen is back: set up anew
    pens(NULL, 9);
    assert(keeper && keeper != first);
    [keeper terminate];
    [keeper waitUntilExit];
    tellKeeper();                       // it ended by itself: no signal ends the agent
    connected = false;
    pens(NULL, 9);
    assert(!keeper);
    later = nil;
    onEdge = 1;
    docked = true;
    dark = false;
    [NSFileManager.defaultManager removeItemAtPath:folder error:NULL];
}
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
    radioPen();
    scan = 0;
    writes = 1;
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
