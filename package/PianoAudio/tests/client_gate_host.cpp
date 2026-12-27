// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// AudioClientGate.h on the host, against stand-ins for IOUserClient and task_get_platform_binary (tests/gate_stubs/):
//   open      who may open the Speaker/Mic user clients: the HAL hosts (driver-host entitlement, any value but false, and platform
//             code), and nobody else; an exhaustive matrix plus the named callers (coreaudiod, the driver service, root programs,
//             apps, ad-hoc programs naming the entitlement, daemons); every entitlement value released.
//   controls  who may set a device's level or mute through setProperties: root and the console user; nobody else, whole requests;
//             the hog owner and any other key from anyone, without even asking the caller's privilege (so reads, which never reach
//             setProperties, and the HAL's hog write are untouched).
// run-audio-host.sh also checks that PianoAudioDevice.cpp calls both gates at the entry points.
#include "AudioClientGate.h"
#include <map>
#include <stdio.h>
#include <stdlib.h>
#include <string>

using namespace pianoaudio;

static int checks, failures;
static void expect(bool ok, const char *what)
{
    ++checks;
    if (ok) return;
    printf("FAIL %s\n", what);
    ++failures;
}

namespace {
enum : uint32_t { Root = 0, User = 501, CoreAudioD = 202, Nobody = 4294967294u };

// A setProperties request: key -> value (only presence matters to the gate, as in the kernel).
struct Dictionary {
    std::map<std::string, OSObject *> keys;
    OSObject *getObject(const char *key) const {
        const auto it = keys.find(key);
        return it == keys.end() ? nullptr : it->second;
    }
};
OSObject gValue{false};
Dictionary request(std::initializer_list<const char *> keys)
{
    Dictionary d;
    for (const char *k : keys) d.keys[k] = &gValue;
    return d;
}

bool opens(MockTask task, DeviceOpener *out = nullptr)
{
    const DeviceOpener o = deviceOpener(&task);
    if (out) *out = o;
    return o.allowed();
}
}  // namespace

static void openGate()
{
    // Exhaustive: every entitlement value x platform x UID x console.
    const Entitlement values[] = {Entitlement::Absent, Entitlement::True, Entitlement::False, Entitlement::String};
    const uint32_t uids[] = {Root, User, CoreAudioD, Nobody};
    for (Entitlement e : values)
        for (int platform = 0; platform < 2; ++platform)
            for (uint32_t uid : uids)
                for (int console = 0; console < 2; ++console) {
                    DeviceOpener o;
                    const bool got = opens({e, platform != 0, uid, console != 0}, &o);
                    const bool entitled = e == Entitlement::True || e == Entitlement::String;
                    const bool want = entitled && platform;
                    char what[160];
                    snprintf(what, sizeof what, "open matrix: entitlement %d platform %d uid %u console %d: %s, expected %s",
                             int(e), platform, uid, console, got ? "opens" : "refused", want ? "opens" : "refused");
                    expect(got == want, what);
                    snprintf(what, sizeof what, "open matrix: entitlement %d platform %d uid %u: reported %d %d",
                             int(e), platform, uid, o.entitled, o.platform);
                    expect(o.entitled == entitled && o.platform == (platform != 0), what);
                }

    // The callers that matter, by name.
    expect(opens({Entitlement::True, true, CoreAudioD, false}), "coreaudiod (HAL host, _coreaudiod, not root) opens");
    expect(opens({Entitlement::True, true, CoreAudioD, false}), "Core-Audio-Driver-Service (HAL host) opens");
    expect(opens({Entitlement::String, true, CoreAudioD, false}), "HAL host with a non-boolean value opens (as IOAudio2Family)");
    expect(!opens({Entitlement::Absent, false, Root, false}), "a root program without the entitlement (piano-mic-diag) is refused");
    expect(!opens({Entitlement::True, false, Root, false}), "an ad-hoc root program naming the entitlement is refused");
    expect(!opens({Entitlement::Absent, true, Root, false}), "root platform code without the entitlement is refused");
    expect(!opens({Entitlement::Absent, false, User, true}), "a console user's app (no entitlement) is refused");
    expect(!opens({Entitlement::True, false, User, true}), "an ad-hoc program naming the entitlement (console user) is refused");
    expect(!opens({Entitlement::True, false, CoreAudioD, false}), "an ad-hoc program naming the entitlement (daemon) is refused");
    expect(!opens({Entitlement::Absent, true, CoreAudioD, false}), "platform code without the entitlement (audiomxd) is refused");
    expect(!opens({Entitlement::False, true, User, true}), "platform code with the entitlement false is refused");
    expect(!opens({Entitlement::Absent, false, Nobody, false}), "nobody is refused");

    expect(gOutstanding == 0, "every entitlement value released");
}

static void controlsGate()
{
    const MockTask root{Entitlement::Absent, false, Root, false}, rootOnConsole{Entitlement::Absent, false, Root, true};
    const MockTask consoleUser{Entitlement::Absent, false, User, true}, otherUser{Entitlement::Absent, false, User, false};
    const MockTask hal{Entitlement::True, true, CoreAudioD, false}, nobody{Entitlement::Absent, false, Nobody, false};
    auto privilege = [](MockTask t) { return callerPrivilege(&t); };
    expect(privilege(root) == CallerPrivilege::Root, "root is Root");
    expect(privilege(rootOnConsole) == CallerPrivilege::Root, "root is Root even when on console");
    expect(privilege(consoleUser) == CallerPrivilege::Console, "the console user is Console");
    expect(privilege(otherUser) == CallerPrivilege::None, "a user not on console (ssh, fast user switch) is None");
    expect(privilege(hal) == CallerPrivilege::None, "coreaudiod is None (it sets level/mute through selector 2)");
    expect(privilege(nobody) == CallerPrivilege::None, "a daemon is None");

    // The decision table.
    expect(!deviceControlsAllowed(true, CallerPrivilege::None), "None with a level or mute: refused");
    expect(deviceControlsAllowed(true, CallerPrivilege::Console), "Console with a level or mute: taken");
    expect(deviceControlsAllowed(true, CallerPrivilege::Root), "Root with a level or mute: taken");
    for (CallerPrivilege who : {CallerPrivilege::None, CallerPrivilege::Console, CallerPrivilege::Root})
        expect(deviceControlsAllowed(false, who), "without a level or mute: taken from anyone");

    // Which requests carry a level or mute, per device.
    const bool speaker = false, mic = true;
    struct Case { Dictionary d; bool input, want; const char *what; } cases[] = {
        {request({"piano-audio-volume"}), speaker, true, "Speaker volume"},
        {request({"piano-audio-mute"}), speaker, true, "Speaker mute"},
        {request({"piano-audio-input-level"}), mic, true, "Mic level"},
        {request({"piano-audio-input-mute"}), mic, true, "Mic mute"},
        {request({"exclusive access owner", "piano-audio-volume"}), speaker, true, "hog owner with a volume"},
        {request({"exclusive access owner"}), speaker, false, "Speaker hog owner only"},
        {request({"exclusive access owner"}), mic, false, "Mic hog owner only"},
        {request({}), speaker, false, "empty request"},
        {request({"piano-audio-input-level"}), speaker, false, "the Mic's key on the Speaker (apply ignores it)"},
        {request({"piano-audio-volume", "piano-audio-mute"}), mic, false, "the Speaker's keys on the Mic (apply ignores them)"},
    };
    for (const Case &c : cases) expect(requestsLevelOrMute(&c.d, c.input) == c.want, c.what);
    expect(!requestsLevelOrMute(static_cast<const Dictionary *>(nullptr), speaker), "not a dictionary: no level or mute");

    // setProperties' whole decision, per caller and request.
    auto refused = [](MockTask t, const Dictionary &d, bool input) { return deviceControlsRefused(&t, &d, input); };
    const Dictionary vol = request({"piano-audio-volume"}), mute = request({"piano-audio-mute"});
    const Dictionary micLevel = request({"piano-audio-input-level"}), micMute = request({"piano-audio-input-mute"});
    const Dictionary hog = request({"exclusive access owner"}), both = request({"exclusive access owner", "piano-audio-mute"});
    for (const Dictionary *d : {&vol, &mute, &both}) {
        expect(refused(nobody, *d, speaker), "a daemon's Speaker level/mute: refused");
        expect(refused(otherUser, *d, speaker), "a user not on console: Speaker level/mute refused");
        expect(refused(hal, *d, speaker), "coreaudiod through the device (not its user client): refused");
        expect(!refused(consoleUser, *d, speaker), "the console user's Speaker level/mute: taken");
        expect(!refused(root, *d, speaker), "root's Speaker level/mute: taken");
    }
    for (const Dictionary *d : {&micLevel, &micMute}) {
        expect(refused(nobody, *d, mic), "a daemon muting the microphone: refused");
        expect(refused(otherUser, *d, mic), "a user not on console muting the microphone: refused");
        expect(!refused(consoleUser, *d, mic), "the console user's Mic level/mute: taken");
        expect(!refused(root, *d, mic), "root's Mic level/mute: taken");
    }
    // The hog owner and other keys: taken from anyone, and the caller is not even asked.
    const int asked = gPrivilegeQueries;
    for (MockTask t : {nobody, otherUser, hal, consoleUser, root}) {
        expect(!refused(t, hog, speaker), "Speaker hog owner only: taken from anyone");
        expect(!refused(t, hog, mic), "Mic hog owner only: taken from anyone");
        expect(!refused(t, request({"some-other-key"}), mic), "an unrelated key: taken from anyone");
        expect(!refused(t, micLevel, speaker), "the Mic's key on the Speaker: not a Speaker control");
    }
    expect(gPrivilegeQueries == asked, "no privilege lookup for requests without a level or mute");
}

int main()
{
    openGate();
    controlsGate();
    if (failures) {
        printf("client_gate_host: %d of %d checks FAILED\n", failures, checks);
        return EXIT_FAILURE;
    }
    printf("client_gate_host: %d checks passed\n", checks);
    return 0;
}
