// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the shipping callbacks. Only a process-local notification center,
// in-memory registry and token ledger are reachable from the test executable.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <libkern/OSThermalNotification.h>
#include <notify.h>
#include <os/log.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <assert.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)
static struct { struct { bool lowPowerModeEnabled; } processInfo; } power;
static struct { __strong NSNotificationCenter *defaultCenter; } center;
static uint64_t high, pressure, posts[32];
static int modes[32], modeCount, postCount, setCount, cancels, destroyed, matches, released[32];
static bool failSet, failPost, failRead, failWrite;
static int failMatch;
static void (^highEvent)(int);
static IOServiceMatchingCallback matched[3];
static IOServiceInterestCallback interest;
static io_service_t pending[3];
static id value;

static unsigned registerPressure(const char *name, int *token)
{
    CHECK(!strcmp(name, "com.apple.system.thermalpressurelevel"));
    *token = 10;
    return NOTIFY_STATUS_OK;
}
static unsigned registerHigh(const char *name, int *token, dispatch_queue_t queue, void (^event)(int))
{
    CHECK(!strcmp(name, "com.apple.system.highpowermode") && queue == dispatch_get_main_queue());
    highEvent = event;
    *token = 11;
    return NOTIFY_STATUS_OK;
}
static unsigned setLevel(int token, uint64_t level)
{
    CHECK(token == 10);
    ++setCount;
    if (failSet) return NOTIFY_STATUS_FAILED;
    pressure = level;
    return NOTIFY_STATUS_OK;
}
static unsigned postLevel(const char *name)
{
    CHECK(!strcmp(name, "com.apple.system.thermalpressurelevel") && !failSet);
    if (failPost) return NOTIFY_STATUS_FAILED;
    posts[postCount++] = pressure;
    return NOTIFY_STATUS_OK;
}
static unsigned getHigh(int token, uint64_t *state)
{
    CHECK(token == 11);
    *state = high;
    return failRead ? NOTIFY_STATUS_FAILED : NOTIFY_STATUS_OK;
}
static int writeEnergy(const char *oid, void *out, size_t *size, void *v, size_t bytes)
{
    CHECK(!strcmp(oid, "machdep.piano_policy_energy") && !out && !size && bytes == sizeof(int));
    if (failWrite) { errno = ENOENT; return -1; }
    modes[modeCount++] = *(int *)v;
    return 0;
}
static kern_return_t matchService(const char *name, IOServiceMatchingCallback fn, io_iterator_t *it)
{
    ++matches;
    CHECK(!strcmp(name, matches == 1 ? "PianoThermal" : "PianoPolicy"));
    if (matches == failMatch) return KERN_FAILURE;
    matched[matches] = fn;
    *it = matches;
    return KERN_SUCCESS;
}
static io_service_t nextService(io_iterator_t i)
{
    io_service_t service = pending[i];
    pending[i] = 0;
    return service;
}
static CFTypeRef readState(io_service_t service, CFStringRef name)
{
    CHECK(service == 5 || service == 6);
    CHECK(CFEqual(name, CFSTR("thermal-state")));
    return value ? CFBridgingRetain(value) : NULL;
}
static void drive(void);
#define NSProcessInfo power
#define NSNotificationCenter center
#define notify_register_check registerPressure
#define notify_register_dispatch registerHigh
#define notify_get_state getHigh
#define notify_set_state setLevel
#define notify_post postLevel
#define notify_cancel(t) (cancels |= 1 << (t))
#define sysctlbyname writeEnergy
#define IORegistryEntryCreateCFProperty(s,k,a,o) readState(s,k)
#define IOServiceMatching(name) (name)
#define IOServiceGetMatchingService(p,m) 5
#define IOIteratorNext nextService
#define IOObjectRelease(i) (++released[i])
#define IONotificationPortCreate(p) ((IONotificationPortRef)(uintptr_t)1)
#define IONotificationPortDestroy(p) (++destroyed)
#define IOServiceAddMatchingNotification(p,k,m,f,r,i) matchService(m,f,i)
#define IOServiceAddInterestNotification(p,s,k,f,r,i) (interest = f, *(i) = (s) + 10, KERN_SUCCESS)
#define CFRunLoopAddSource(...) ((void)0)
#define CFRunLoopRun drive
#undef os_log_create
#define os_log_create(a,b) nil
#define main daemonMain
#include "../piano-thermald.m"
#undef main
#undef NSNotificationCenter

static void change(id state)
{
    value = state;
    interest(NULL, 5, kIOMessageServicePropertyChange, NULL);
}
static void low(bool on)
{
    power.processInfo.lowPowerModeEnabled = on;
    [center.defaultCenter postNotificationName:NSProcessInfoPowerStateDidChangeNotification object:nil];
}
static void drive(void)
{
    CHECK(postCount == 1 && posts[0] == 0 && !modeCount);
    change(@0);
    CHECK(setCount == 1);
    change(@1); change(@2); change(@3); change(@4);
    CHECK(postCount == 4 && posts[1] == 1 && posts[2] == 3 && posts[3] == 4);
    change(nil); change(@(-1)); change(@"unknown");
    CHECK(postCount == 4 && pressure == 4);
    change(@3);
    CHECK(postCount == 5 && posts[4] == 4);
    failSet = true; change(@0); failSet = false;
    CHECK(postCount == 5 && pressure == 4);
    failPost = true; change(@1); failPost = false;
    CHECK(postCount == 5 && pressure == 1);
    change(@3);
    CHECK(postCount == 6 && pressure == 4);
    interest(NULL, 5, kIOMessageServiceIsTerminated, NULL);
    CHECK(released[5] && released[15] && postCount == 6);
    pending[1] = 6;
    matched[1](NULL, 1);
    CHECK(postCount == 7 && posts[6] == 4);
    interest(NULL, 5, kIOMessageServiceIsTerminated, NULL);
    CHECK(!released[6]);

    failWrite = false;
    pending[2] = 7;
    matched[2](NULL, 2);
    low(false);
    CHECK(modeCount == 1 && modes[0] == 0);
    high = 1; highEvent(11); low(true); low(true);
    CHECK(modeCount == 3 && modes[1] == 2 && modes[2] == 3);
    low(false);
    CHECK(modeCount == 4 && modes[3] == 2);
    failRead = true; high = 0; highEvent(11); failRead = false;
    CHECK(modeCount == 4);
    failWrite = true; low(true); failWrite = false;
    CHECK(modeCount == 4);
    low(true); low(false);
    CHECK(modeCount == 6 && modes[4] == 1 && modes[5] == 0);
}
int main(void)
{
    @autoreleasepool {
        center.defaultCenter = [NSNotificationCenter new];
        char *argv[] = {"piano-thermald", NULL};
        failMatch = 2;
        CHECK(daemonMain(1, argv) == 1);
        CHECK(released[1] == 1 && destroyed == 1 && cancels == 3072);
        matches = failMatch = cancels = 0;
        pending[1] = 5;
        value = @0;
        failWrite = true;
        CHECK(daemonMain(1, argv) == 0);
        CHECK(released[1] == 2 && released[2] == 1 && released[7] == 1);
        CHECK(released[6] == 1 && released[16] == 1 && destroyed == 2 && cancels == 3072);
        low(true);
        CHECK(modeCount == 6);
        printf("daemon: %u checks, %d posts, %d Energy Mode writes\n", checks, postCount, modeCount);
    }
}
