// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for TouchDisplaySync.h + pianodisplay::Follow:
// verifies late NativeGopDisplay publication, invalid UUID rejection, and synchronized
// displayUUID updates on both the touch screen and its child IOHIDEventService.
#include <PianoDisplayFollow.h>
#include "TouchDisplaySync.h"
#include <assert.h>
#include <cstdio>
#include <string>

namespace {

std::string
readPropString(IOService *svc, const char *key)
{
    OSObject *o = svc ? svc->copyProperty(key) : nullptr;
    const OSString *s = OSDynamicCast(OSString, o);
    std::string out = s ? s->getCStringNoCopy() : "";
    OSSafeReleaseNULL(o);
    return out;
}

struct TouchHarness {
    IOLock *lock = nullptr;
    IOService *screen = nullptr;
    IOService *eventService = nullptr;
    pianotouch::DisplayUuidLatch latch{};
    pianodisplay::Follow follow{};
    int kicks = 0;
    int screenUpdates = 0;
    int uuidOnService = -1;

    static void onPower(void *, int) {}

    static void onDisplayPublished(void *ctx, IOService *display)
    {
        auto *self = static_cast<TouchHarness *>(ctx);
        if (self->latch.record(display, self->lock)) {
            ++self->kicks;
        }
    }

    void sync()
    {
        char uuid[40]{};
        if (!latch.takePending(lock, uuid, sizeof(uuid))) return;
        if (!screen) {
            screen = new IOService("PianoTouchScreen");
            screen->setProperty("displayUUID", uuid);
            eventService = new IOService("IOHIDEventDriver");
            eventService->setProperty("displayUUID", uuid);
            uuidOnService = 1;
            return;
        }
        const int st = pianotouch::updateScreenDisplayUuid(screen, eventService, uuid);
        if (st >= 0) uuidOnService = st;
        ++screenUpdates;
    }

    void teardown()
    {
        follow.stop();
        OSSafeReleaseNULL(eventService);
        OSSafeReleaseNULL(screen);
        if (lock) {
            IOLockFree(lock);
            lock = nullptr;
        }
    }
};

void
testLatePublishAndInvalidUuidRejection()
{
    host_iokit::reset();
    TouchHarness th;
    th.lock = IOLockAlloc();
    assert(th.follow.start(&TouchHarness::onPower, &th, &TouchHarness::onDisplayPublished));

    // Before NativeGopDisplay publishes, no screen is published (no 60 s fallback without displayUUID).
    th.sync();
    assert(!th.screen && th.kicks == 0 && !th.latch.hasPending());

    // An unmarked NativeGopDisplay with an invalid IOMFBUUID is rejected.
    auto *bad = new IOService("NativeGopDisplay");
    bad->setProperty("IOMFBUUID", "<main>");
    host_iokit::publishService(bad);
    th.sync();
    assert(!th.screen && th.kicks == 0);

    // Marked panel arrives late with valid IOMFBUUID -> wakes worker and publishes screen + eventService.
    auto *panel = new IOService("NativeGopDisplay");
    panel->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
    panel->setProperty("IOMFBUUID", "4E474F50-4449-5350-0000-000000008750");
    host_iokit::publishService(panel);
    assert(th.kicks == 1 && th.latch.hasPending());
    th.sync();
    assert(th.screen != nullptr && th.eventService != nullptr);
    assert(readPropString(th.screen, "displayUUID") == "4E474F50-4449-5350-0000-000000008750");
    assert(readPropString(th.eventService, "displayUUID") == "4E474F50-4449-5350-0000-000000008750");
    assert(th.uuidOnService == 1 && !th.latch.hasPending());

    th.teardown();
    bad->release();
    panel->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

void
testPanelReplacementUpdatesScreenAndEventService()
{
    host_iokit::reset();
    TouchHarness th;
    th.lock = IOLockAlloc();
    assert(th.follow.start(&TouchHarness::onPower, &th, &TouchHarness::onDisplayPublished));

    // Unmarked instance publishes first with uuid1 -> screen & IOHIDEventService bind to uuid1.
    auto *unmarked = new IOService("NativeGopDisplay");
    unmarked->setProperty("IOMFBUUID", "00000000-0000-0000-0000-000000000001");
    host_iokit::publishService(unmarked);
    th.sync();
    assert(readPropString(th.screen, "displayUUID") == "00000000-0000-0000-0000-000000000001");
    assert(readPropString(th.eventService, "displayUUID") == "00000000-0000-0000-0000-000000000001");

    // Marked panel replaces unmarked with panel UUID -> BOTH PianoTouchScreen and child IOHIDEventService update.
    auto *panel = new IOService("NativeGopDisplay");
    panel->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
    panel->setProperty("IOMFBUUID", "4E474F50-4449-5350-0000-000000008750");
    host_iokit::publishService(panel);
    assert(th.kicks == 2 && th.latch.hasPending());
    th.sync();
    assert(th.screenUpdates == 1);
    assert(readPropString(th.screen, "displayUUID") == "4E474F50-4449-5350-0000-000000008750");
    assert(readPropString(th.eventService, "displayUUID") == "4E474F50-4449-5350-0000-000000008750");
    assert(th.uuidOnService == 1);

    // Repeating same UUID does not trigger redundant work.
    assert(!th.latch.record(panel, th.lock));

    th.teardown();
    unmarked->release();
    panel->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

// The keyboard cover's hall sensor: a number of PianoKeyboard, 0 with the cover closed, unread counts as open.
void
testKeyboardCoverHallFollow()
{
    host_iokit::reset();
    const char *const key = "piano-keyboard-hall";
    auto *panel = new IOService("NativeGopDisplay");
    panel->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
    panel->setProp(pianodisplay::kPowerKey, new OSBoolean(true));
    host_iokit::publishService(panel);

    struct HallRig {
        int calls = 0;
        int last = pianodisplay::kUnknown;
        static void onHall(void *ctx, int state)
        {
            auto *self = static_cast<HallRig *>(ctx);
            ++self->calls;
            self->last = state;
        }
    } rig;

    pianodisplay::Follow hall{"PianoKeyboard", key};
    assert(hall.start(&HallRig::onHall, &rig));
    assert(!hall.found() && !hall.dark() && rig.calls == 0);

    // Published before GPIO80 is read: kUnknown, not closed.
    auto *keyboard = new IOService("PianoKeyboard");
    host_iokit::publishService(keyboard);
    assert(hall.found() && hall.state() == pianodisplay::kUnknown && !hall.dark() && rig.calls == 0);

    // Unrelated property messages do not move the hall state.
    keyboard->setProp(key, new OSNumber(0));
    keyboard->messagePropertyChange(pianodisplay::kPowerKey);
    assert(!hall.dark() && rig.calls == 0);

    // Cover closed (0) while panel stays lit (external display clamshell) -> dark() true.
    keyboard->messagePropertyChange(key);
    assert(hall.dark() && rig.calls == 1 && rig.last == pianodisplay::kOff);

    // Cover opened (1) -> dark() false.
    keyboard->setProp(key, new OSNumber(1));
    keyboard->messagePropertyChange(key);
    assert(!hall.dark() && rig.calls == 2 && rig.last == pianodisplay::kOn);

    hall.stop();
    assert(keyboard->interestCount() == 0);
    keyboard->release();
    panel->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

void
testCopyPanelSkipsPhysicalAndFakeExternalHeads()
{
    host_iokit::reset();
    auto *fake = new IOService("NativeGopDisplay");
    fake->setProperty("NativeGopDisplayRole", "piano-dp-fake");
    fake->setProperty("IOMFBUUID", "00000000-0000-0000-0000-000000000001");
    host_iokit::publishService(fake);

    auto *physical = new IOService("NativeGopDisplay");
    physical->setProperty("NativeGopDisplayRole", "piano-dp-physical");
    physical->setProperty("IOMFBUUID", "BFD67FC9-9200-453A-AA29-7B4469948A27");
    host_iokit::publishService(physical);

    // Neither external display head is mistaken for the built-in panel.
    assert(pianodisplay::copyPanel() == nullptr);

    auto *builtin = new IOService("NativeGopDisplay");
    builtin->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
    builtin->setProperty("IOMFBUUID", "4E474F50-4449-5350-0000-000000008750");
    host_iokit::publishService(builtin);

    IOService *picked = pianodisplay::copyPanel();
    assert(picked == builtin);
    OSSafeReleaseNULL(picked);

    builtin->release();
    physical->release();
    fake->release();
    assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

}  // namespace

int
main()
{
    for (auto role : {"piano-dp-fake", "piano-dp-physical"}) {
        IOService dp("NativeGopDisplay");
        dp.setProperty("NativeGopDisplayRole", role);
        dp.setProperty("IOMFBUUID", "00000000-0000-0000-0000-000000000001");
        char text[40]{};
        assert(!pianotouch::readDisplayUuid(&dp, text, sizeof text));
    }
    host_iokit::reset();
    host_iokit::failMatching = true;
    pianodisplay::Follow failed;
    assert(!failed.start(nullptr, nullptr));
    assert(!host_iokit::liveLocks && !host_iokit::liveNotifiers && !host_iokit::liveObjects);
    testLatePublishAndInvalidUuidRejection();
    testPanelReplacementUpdatesScreenAndEventService();
    testKeyboardCoverHallFollow();
    testCopyPanelSkipsPhysicalAndFakeExternalHeads();
    std::printf("PASS touch display-sync host\n");
    return 0;
}
