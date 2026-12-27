// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Host stand-in for the parts of IOKit/IOUserClient.h that AudioClientGate.h uses (tests/client_gate_host.cpp). A task is a
// MockTask: its signature's driver-host entitlement, whether it is platform code, its effective UID and whether that UID is on
// console. copyClientEntitlement answers as XNU does (the value retained, or null; the booleans are the kOSBoolean singletons);
// clientHasPrivilege (kIOClientPrivilegeConsoleUser comes from PianoCallerPrivilege.h, as in the
// kext headers) answers "root" by UID 0 and "console" by the console flag (root is never listed in IOConsoleUsers).
#ifndef PIANO_AUDIO_TEST_IOUSERCLIENT_H
#define PIANO_AUDIO_TEST_IOUSERCLIENT_H
#include <stdint.h>
#include <string.h>

typedef int IOReturn;
#define kIOReturnSuccess 0
#define kIOReturnNotPrivileged ((IOReturn)0xe00002c1)
#define kIOClientPrivilegeAdministrator "root"

inline int gOutstanding;        // entitlement values handed out and not yet released
inline int gPrivilegeQueries;   // clientHasPrivilege calls

struct OSObject {
    bool heap;
    void release() {
        --gOutstanding;
        if (heap) delete this;
    }
};
inline OSObject gTrue{false}, gFalse{false};
#define kOSBooleanTrue (&gTrue)
#define kOSBooleanFalse (&gFalse)

enum class Entitlement { Absent, True, False, String };
struct MockTask {
    Entitlement driverHost;
    bool platform;
    uint32_t uid;
    bool console;
};
typedef MockTask *task_t;

struct IOUserClient {
    static OSObject *copyClientEntitlement(task_t task, const char *name) {
        if (strcmp(name, "com.apple.private.audio.driver-host") || task->driverHost == Entitlement::Absent) return nullptr;
        ++gOutstanding;
        if (task->driverHost == Entitlement::True) return kOSBooleanTrue;
        if (task->driverHost == Entitlement::False) return kOSBooleanFalse;
        return new OSObject{true};
    }
    static IOReturn clientHasPrivilege(task_t task, const char *privilege) {
        ++gPrivilegeQueries;
        if (!strcmp(privilege, kIOClientPrivilegeAdministrator)) return task->uid == 0 ? kIOReturnSuccess : kIOReturnNotPrivileged;
        if (!strcmp(privilege, "console"))   // kIOClientPrivilegeConsoleUser
            return task->uid != 0 && task->console ? kIOReturnSuccess : kIOReturnNotPrivileged;
        return kIOReturnNotPrivileged;
    }
};

#endif
