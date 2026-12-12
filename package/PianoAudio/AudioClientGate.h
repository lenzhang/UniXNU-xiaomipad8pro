// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Who may reach the Speaker and Mic devices (PianoAudioDevice.cpp). Two gates, both judged on the calling task:
//
//   open      IOServiceOpen on either device (PianoAudioDevice::newUserClient), refused before a user client exists. A user client
//             starts the device and maps its ring: on the Mic that reads the microphone below coreaudiod, which is where the TCC
//             microphone grant is enforced. Allowed: a host of the HAL (the task holds com.apple.private.audio.driver-host, any value
//             but false, as macOS 27.3's IOAudio2Device::newUserClient takes it, AND is platform code: under the development boot
//             policy an ad-hoc program can name a com.apple.private entitlement in its own signature, while coreaudiod and
//             Core-Audio-Driver-Service are in the system trust cache), or root (the root-only engineering diagnostic
//             tooling/native/piano-mic-diag.c opens the Mic directly). Anything else gets kIOReturnNotPrivileged.
//   controls  IORegistryEntrySetCFProperties on a device (PianoAudioDevice::setProperties) that carries the device's level or mute
//             key ("piano-audio-volume"/"piano-audio-mute", "piano-audio-input-level"/"piano-audio-input-mute"): root or the user
//             at the console, whose settings these are; refused whole for anyone else. "exclusive access owner" (hog mode) alone
//             is taken from any caller, as IOAudio2Device::setProperties takes it on 27.3. The HAL's own level/mute path is
//             selector 2 (SetControlValue) and its hog write is the user client's setProperties: both behind the open gate.
//             Reads (the registry properties) are not gated.
//
// The calling task: in newUserClient the owning task IOServiceOpen names; in setProperties current_task(), since
// is_io_registry_entry_set_properties runs in the caller's thread. Privileges as IOUserClient::clientHasPrivilege answers them:
// kIOClientPrivilegeAdministrator is effective UID 0 (admin group membership does not count), kIOClientPrivilegeConsoleUser a UID
// listed in IOConsoleUsers as on console (root is not listed there, so it is asked first).
// Host tests: tests/client_gate_host.cpp, against stand-ins for IOUserClient and task_get_platform_binary (tests/gate_stubs/).
#ifndef PIANO_AUDIO_CLIENT_GATE_H
#define PIANO_AUDIO_CLIENT_GATE_H
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include "AudioControl.h"

#ifndef kIOClientPrivilegeConsoleUser
#define kIOClientPrivilegeConsoleUser "console"   // xnu IOKitKeysPrivate.h, not in the kext headers (as PianoTouch.cpp)
#endif
#define PIANO_AUDIO_DRIVER_HOST_ENTITLEMENT "com.apple.private.audio.driver-host"

namespace pianoaudio {

enum class CallerPrivilege { None, Console, Root };

inline CallerPrivilege callerPrivilege(task_t task)
{
    if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess) return CallerPrivilege::Root;
    if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeConsoleUser) == kIOReturnSuccess) return CallerPrivilege::Console;
    return CallerPrivilege::None;
}

// What the open gate found out about a task; allowed() is the decision.
struct DeviceOpener {
    bool entitled, platform, root;
    bool halHost() const { return entitled && platform; }
    bool allowed() const { return halHost() || root; }
};

inline DeviceOpener deviceOpener(task_t task)
{
    OSObject *value = IOUserClient::copyClientEntitlement(task, PIANO_AUDIO_DRIVER_HOST_ENTITLEMENT);
    const bool entitled = value && value != kOSBooleanFalse;
    if (value) value->release();
    return {entitled, task_get_platform_binary(task) != 0,
            IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess};
}

// Does a setProperties request carry this device's level or mute (any value: the request is judged whole, before apply())?
template <class Dictionary>
inline bool requestsLevelOrMute(const Dictionary *d, bool input)
{
    return d && (d->getObject(piano_audio_level_key(input)) || d->getObject(piano_audio_mute_key(input)));
}

inline bool deviceControlsAllowed(bool levelOrMute, CallerPrivilege who)
{
    return !levelOrMute || who != CallerPrivilege::None;
}

// PianoAudioDevice::setProperties' whole decision: refuse a level or mute from anyone but root or the console user. The caller's
// privilege is asked only when the request carries one, so the hog write and every other key cost nothing.
template <class Dictionary>
inline bool deviceControlsRefused(task_t caller, const Dictionary *d, bool input)
{
    const bool levelOrMute = requestsLevelOrMute(d, input);
    return levelOrMute && !deviceControlsAllowed(levelOrMute, callerPrivilege(caller));
}

}  // namespace pianoaudio

#endif
