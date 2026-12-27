// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-thermald: event-driven root task of PianoHelper. It bridges PianoThermal's IORegistry "thermal-state" (0..3)
// property-change notifications to macOS's root-owned "com.apple.system.thermalpressurelevel" notify(3) token consumed by
// Foundation ProcessInfo.thermalState and powerd, and mirrors macOS Low Power Mode into machdep.piano_policy_energy, which
// PianoPolicy turns into the CPU and GPU ceilings. Zero polling or timers.
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <libkern/OSThermalNotification.h>
#include <notify.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <errno.h>

#include "ThermalNotifyMap.h"

_Static_assert((int)kOSThermalPressureLevelNominal == PIANO_OSX_THERMAL_PRESSURE_NOMINAL,
               "Nominal OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelModerate == PIANO_OSX_THERMAL_PRESSURE_MODERATE,
               "Moderate OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelTrapping == PIANO_OSX_THERMAL_PRESSURE_TRAPPING,
               "Trapping OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelSleeping == PIANO_OSX_THERMAL_PRESSURE_SLEEPING,
               "Sleeping OSThermalPressureLevel mismatch");

static os_log_t gLog;
static IONotificationPortRef gPort = NULL;
static io_iterator_t gMatchIter = 0;
static io_service_t gService = 0;
static io_object_t gInterest = 0;
static int gNotifyToken = NOTIFY_TOKEN_INVALID;
static uint64_t gLastPressure = PIANO_THERMAL_PRESSURE_UNKNOWN;
static bool gStderr = false;
static int gLastEnergy = -1;
static int gHighToken = NOTIFY_TOKEN_INVALID;
static io_iterator_t gPolicyIter;


static void publish_pressure_level(int64_t rawState, uint64_t pressure)
{
    if (gNotifyToken == NOTIFY_TOKEN_INVALID || !piano_thermal_pressure_should_post(gLastPressure, pressure)) {
        if (pressure == PIANO_THERMAL_PRESSURE_UNKNOWN)
            gLastPressure = pressure;
        return;
    }
    const char *key = kOSThermalNotificationPressureLevelName ? kOSThermalNotificationPressureLevelName
                                                              : PIANO_THERMAL_NOTIFY_NAME;
    const uint32_t setRc = notify_set_state(gNotifyToken, pressure);
    // A failed set would post the previous level. A failed post after a successful
    // set has already changed the token, so even a return to the old level must publish.
    const uint32_t postRc = setRc == NOTIFY_STATUS_OK ? notify_post(key) : NOTIFY_STATUS_FAILED;
    if (setRc == NOTIFY_STATUS_OK && postRc == NOTIFY_STATUS_OK) {
        gLastPressure = pressure;
        if (gLog)
            os_log(gLog, "thermal-state %lld -> OSThermalPressureLevel %llu",
                   (long long)rawState, (unsigned long long)pressure);
        if (gStderr)
            fprintf(stderr, "piano-thermald: thermal-state %lld -> pressure %llu\n",
                    (long long)rawState, (unsigned long long)pressure);
    } else {
        gLastPressure = PIANO_THERMAL_PRESSURE_UNKNOWN;
        if (gLog)
            os_log_error(gLog, "notify update failed (set=%u post=%u)", setRc, postRc);
        if (gStderr)
            fprintf(stderr, "piano-thermald: notify update failed (set=%u post=%u)\n", setRc, postRc);
    }
}

// powerd resolves the per-power-source setting; NSProcessInfo is the public reader of the result, paired with
// NSProcessInfoPowerStateDidChangeNotification (NSProcessInfo.h).
static void sync_low_power_mode(void)
{
    uint64_t high;
    if (notify_get_state(gHighToken, &high) != NOTIFY_STATUS_OK) {
        if (gLog) os_log_error(gLog, "Cannot read High Power Mode");
        return;
    }
    // The paired PianoPolicy OID takes one snapshot. Low wins while both
    // are asserted and clearing it restores the current High Power choice.
    int energy = (NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0) | (high ? 2 : 0);
    if (energy == gLastEnergy)
        return;
    if (sysctlbyname(PIANO_POLICY_ENERGY_SYSCTL, NULL, NULL, &energy, sizeof energy) == 0) {
        gLastEnergy = energy;
        if (gLog) os_log(gLog, "Energy Mode %d -> %s", energy, PIANO_POLICY_ENERGY_SYSCTL);
        if (gStderr) fprintf(stderr, "piano-thermald: Energy Mode %d\n", energy);
    } else {
        const int err = errno;
        if (gLog) os_log_error(gLog, "Energy Mode %d: %s not written (errno %d)", energy, PIANO_POLICY_ENERGY_SYSCTL, err);
        if (gStderr) fprintf(stderr, "piano-thermald: Energy Mode %d failed (%d)\n", energy, err);
    }
}

// PianoPolicy registers its energy OID before publishing the service. An
// earlier launch need not wait for a second user action to deliver the mode.
static void on_policy_matched(void *refcon, io_iterator_t iterator)
{
    (void)refcon;
    for (io_service_t s; (s = IOIteratorNext(iterator)) != 0;) {
        IOObjectRelease(s);
        gLastEnergy = -1;
        sync_low_power_mode();
    }
}

static void sync_from_service(io_service_t service)
{
    if (!service)
        return;
    CFStringRef keyStr = CFStringCreateWithCString(kCFAllocatorDefault, PIANO_THERMAL_STATE_PROP,
                                                   kCFStringEncodingUTF8);
    if (!keyStr)
        return;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(service, keyStr, kCFAllocatorDefault, 0);
    CFRelease(keyStr);
    int64_t state = -1;
    if (prop && (CFGetTypeID(prop) != CFNumberGetTypeID() ||
                 !CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt64Type, &state)))
        state = -1;
    if (prop)
        CFRelease(prop);
    publish_pressure_level(state, piano_thermal_pressure_from_state(state));
}

static void detach_service(void)
{
    if (gInterest) {
        IOObjectRelease(gInterest);
        gInterest = 0;
    }
    if (gService) {
        IOObjectRelease(gService);
        gService = 0;
    }
}

static void on_service_interest(void *refcon, io_service_t service, uint32_t messageType, void *messageArgument)
{
    (void)refcon;
    (void)messageArgument;
    if (service != gService) return;
    if (messageType == kIOMessageServicePropertyChange) {
        sync_from_service(service);
    } else if (messageType == kIOMessageServiceIsTerminated) {
        detach_service();
        publish_pressure_level(-1, PIANO_THERMAL_PRESSURE_UNKNOWN);
    }
}

static void on_service_matched(void *refcon, io_iterator_t iterator)
{
    (void)refcon;
    for (io_service_t s; (s = IOIteratorNext(iterator)) != 0;) {
        detach_service();
        gService = s;
        if (gPort) {
            const kern_return_t kr = IOServiceAddInterestNotification(
                gPort, gService, kIOGeneralInterest, on_service_interest, NULL, &gInterest);
            if (kr != KERN_SUCCESS && gLog)
                os_log_error(gLog, "IOServiceAddInterestNotification failed: 0x%x", kr);
        }
        sync_from_service(gService);
    }
}

int main(int argc, char **argv)
{
    bool doOnce = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--once") == 0) {
            doOnce = true;
        } else if (strcmp(argv[i], "--stderr") == 0) {
            gStderr = true;
        } else {
            fprintf(stderr, "usage: piano-thermald [--once] [--stderr]\n");
            return 2;
        }
    }

    gLog = os_log_create("com.unixnu.piano-thermald", "daemon");
    const char *key = kOSThermalNotificationPressureLevelName ? kOSThermalNotificationPressureLevelName
                                                              : PIANO_THERMAL_NOTIFY_NAME;
    const uint32_t regRc = notify_register_check(key, &gNotifyToken);
    if (regRc != NOTIFY_STATUS_OK || gNotifyToken == NOTIFY_TOKEN_INVALID) {
        if (gLog)
            os_log_error(gLog, "notify_register_check(%s) failed: %u", key, regRc);
        if (gStderr)
            fprintf(stderr, "piano-thermald: notify_register_check(%s) failed: %u\n", key, regRc);
        return 1;
    }

    if (notify_register_dispatch("com.apple.system.highpowermode", &gHighToken, dispatch_get_main_queue(),
                                 ^(int token) { (void)token; sync_low_power_mode(); }) != NOTIFY_STATUS_OK) {
        notify_cancel(gNotifyToken);
        return 1;
    }
    if (doOnce) {
        sync_low_power_mode();
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching(PIANO_THERMAL_SERVICE_CLASS));
        if (svc) {
            sync_from_service(svc);
            IOObjectRelease(svc);
        }
        notify_cancel(gHighToken);
        notify_cancel(gNotifyToken);
        return 0;
    }

    gPort = IONotificationPortCreate(kIOMainPortDefault);
    if (!gPort) {
        notify_cancel(gHighToken);
        notify_cancel(gNotifyToken);
        return 1;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(gPort), kCFRunLoopDefaultMode);

    const kern_return_t kr = IOServiceAddMatchingNotification(
        gPort, kIOFirstPublishNotification, IOServiceMatching(PIANO_THERMAL_SERVICE_CLASS),
        on_service_matched, NULL, &gMatchIter);
    if (kr != KERN_SUCCESS || IOServiceAddMatchingNotification(
            gPort, kIOFirstPublishNotification, IOServiceMatching("PianoPolicy"),
            on_policy_matched, NULL, &gPolicyIter) != KERN_SUCCESS) {
        if (gMatchIter) IOObjectRelease(gMatchIter);
        IONotificationPortDestroy(gPort);
        notify_cancel(gHighToken);
        notify_cancel(gNotifyToken);
        return 1;
    }
    on_service_matched(NULL, gMatchIter);

    id observer = [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
                                                    (void)note;
                                                    sync_low_power_mode();
                                                }];
    on_policy_matched(NULL, gPolicyIter);
    sync_low_power_mode();

    CFRunLoopRun();
    [NSNotificationCenter.defaultCenter removeObserver:observer];
    detach_service();
    IOObjectRelease(gPolicyIter);
    IOObjectRelease(gMatchIter);
    IONotificationPortDestroy(gPort);
    notify_cancel(gHighToken);
    notify_cancel(gNotifyToken);
    return 0;
}
