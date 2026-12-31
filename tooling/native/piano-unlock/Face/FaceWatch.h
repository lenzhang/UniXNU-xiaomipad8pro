// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// When the panel goes on and off and when the system goes to sleep, for FaceService. The same signals as piano-sleepd: NativeGopDisplay's
// piano-display-power, with a message per change, and the root power domain. Who sits at the console: SystemConfiguration. No polling.
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>

#include "../../piano-sleepd/SleepPolicy.h"
#include "FaceService.h"

namespace piano_face {

class FaceWatch {
public:
    explicit FaceWatch(FaceService &service) : service_(service), queue_(dispatch_queue_create("com.unixnu.piano.face", DISPATCH_QUEUE_SERIAL)) {}

    void start() {   // once; this object stays for the life of the process
        port_ = IONotificationPortCreate(kIOMainPortDefault);
        if (port_) {
            IONotificationPortSetDispatchQueue(port_, queue_);
            io_iterator_t found = IO_OBJECT_NULL;
            if (IOServiceAddMatchingNotification(port_, kIOFirstMatchNotification, IOServiceMatching("NativeGopDisplay"), &FaceWatch::matched, this,
                                                 &found) == KERN_SUCCESS)
                dispatch_sync(queue_, ^{ matched(this, found); });
        }
        IONotificationPortRef power = nullptr;
        root_ = IORegisterForSystemPower(this, &power, &FaceWatch::system, &rootNotifier_);
        if (root_ && power) IONotificationPortSetDispatchQueue(power, queue_);

        SCDynamicStoreContext context = {0, this, nullptr, nullptr, nullptr};
        store_ = SCDynamicStoreCreate(nullptr, CFSTR("com.unixnu.piano.face"), &FaceWatch::console, &context);
        if (!store_) return;
        CFStringRef key = SCDynamicStoreKeyCreateConsoleUser(nullptr);
        CFArrayRef keys = CFArrayCreate(nullptr, reinterpret_cast<const void **>(&key), 1, &kCFTypeArrayCallBacks);
        (void)SCDynamicStoreSetNotificationKeys(store_, keys, nullptr);
        (void)SCDynamicStoreSetDispatchQueue(store_, queue_);
        CFRelease(keys);
        CFRelease(key);
    }

private:
    static int flag(io_registry_entry_t e, CFStringRef key) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(e, key, kCFAllocatorDefault, 0);
        int v = -1;
        if (p && CFGetTypeID(p) == CFBooleanGetTypeID()) v = CFBooleanGetValue(static_cast<CFBooleanRef>(p));
        else if (p && CFGetTypeID(p) == CFNumberGetTypeID() && CFNumberGetValue(static_cast<CFNumberRef>(p), kCFNumberIntType, &v)) v = v != 0;
        if (p) CFRelease(p);
        return v;
    }
    static bool external(io_registry_entry_t e) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(e, CFSTR("NativeGopDisplayRole"), kCFAllocatorDefault, 0);
        char role[64] = "";
        if (p && CFGetTypeID(p) == CFStringGetTypeID()) (void)CFStringGetCString(static_cast<CFStringRef>(p), role, sizeof(role), kCFStringEncodingUTF8);
        if (p) CFRelease(p);
        return piano_sleep_is_external_gop_role(role);
    }

    void read() {   // unknown counts as on: the camera's own limits hold either way
        const int on = flag(panel_, CFSTR("piano-display-power"));
        if (on >= 0) service_.displayWent(on == 1);
    }

    static void matched(void *self, io_iterator_t it) {
        FaceWatch *me = static_cast<FaceWatch *>(self);
        while (const io_service_t s = IOIteratorNext(it)) {
            const bool messages = flag(s, CFSTR("piano-display-power-messages")) == 1;
            if (external(s) || (me->panel_ && (me->messages_ || !messages))) {
                IOObjectRelease(s);
                continue;
            }
            if (me->interest_) IOObjectRelease(me->interest_);
            if (me->panel_) IOObjectRelease(me->panel_);
            me->interest_ = IO_OBJECT_NULL;
            me->panel_ = s, me->messages_ = messages;
            (void)IOServiceAddInterestNotification(me->port_, s, kIOGeneralInterest, &FaceWatch::changed, me, &me->interest_);
            me->read();
        }
    }
    static void changed(void *self, io_service_t, natural_t type, void *) {
        if (type == kIOMessageServicePropertyChange) static_cast<FaceWatch *>(self)->read();
    }
    static void console(SCDynamicStoreRef store, CFArrayRef, void *self) {
        uid_t uid = 0;
        char name[256] = "";
        if (CFStringRef user = SCDynamicStoreCopyConsoleUser(store, &uid, nullptr)) {
            if (uid >= piano_unlock::kFirstPersonUid) (void)CFStringGetCString(user, name, sizeof(name), kCFStringEncodingUTF8);
            CFRelease(user);
        }
        static_cast<FaceWatch *>(self)->service_.consoleIs(name);
    }
    static void system(void *self, io_service_t, natural_t type, void *arg) {
        FaceWatch *me = static_cast<FaceWatch *>(self);
        if (type == kIOMessageSystemWillSleep) me->service_.willSleep();
        if (type == kIOMessageSystemWillSleep || type == kIOMessageCanSystemSleep) IOAllowPowerChange(me->root_, reinterpret_cast<long>(arg));
        if (type == kIOMessageSystemHasPoweredOn && me->panel_) me->read();
    }

    FaceService &service_;
    dispatch_queue_t queue_;
    IONotificationPortRef port_ = nullptr;
    io_service_t panel_ = IO_OBJECT_NULL;
    io_object_t interest_ = IO_OBJECT_NULL, rootNotifier_ = IO_OBJECT_NULL;
    io_connect_t root_ = IO_OBJECT_NULL;
    bool messages_ = false;
    SCDynamicStoreRef store_ = nullptr;
};

} // namespace piano_face
