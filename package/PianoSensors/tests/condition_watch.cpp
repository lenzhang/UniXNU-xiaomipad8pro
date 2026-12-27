// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PianoSensors/SensorsWatch.h:
// verifies NativeGopDisplay Follow integration, the board keyboard's gIOFirstPublishNotification + CAS,
// interest registration, and filtering for both lid and attachment.
#include "SensorsWatch.h"
#include <assert.h>
#include <cstdio>
#include <string>
#include <vector>

namespace {

struct SensorHarness {
  pianosensors::ConditionWatch watch{};
  int wakes = 0;
  std::vector<std::pair<std::string, bool>> found{};
  int displayStateAtFound = pianodisplay::kUnknown;

  static void onWake(void *ctx)
  {
    ++static_cast<SensorHarness *>(ctx)->wakes;
  }

  static void onFound(void *ctx, const char *cls, bool interested)
  {
    auto *h = static_cast<SensorHarness *>(ctx);
    h->found.emplace_back(cls, interested);
    if (strcmp(cls, "NativeGopDisplay") == 0) {
      h->displayStateAtFound = h->watch.displayState();
    }
  }
};

void
testDisplayAndKeyboardNotifications()
{
  host_iokit::reset();
  SensorHarness h;
  h.watch.start(SensorHarness::onWake, SensorHarness::onFound, &h, true);
  assert(h.watch.displayState() == pianodisplay::kUnknown);
  assert(h.watch.keyboard() == nullptr);
  assert(h.found.empty() && h.wakes == 0);

  // Late NativeGopDisplay with power already off: state() is kOff by the time found fires.
  auto *panel = new IOService("NativeGopDisplay");
  panel->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
  panel->setProp(pianodisplay::kPowerKey, new OSBoolean(false));
  host_iokit::publishService(panel);
  assert(h.found.size() == 1 && h.found[0].first == "NativeGopDisplay" && h.found[0].second);
  assert(h.displayStateAtFound == pianodisplay::kOff);
  assert(h.watch.displayState() == pianodisplay::kOff);
  const int wakesAfterPanel = h.wakes;
  assert(wakesAfterPanel >= 1);

  // Power on wakes the main thread immediately.
  panel->setProp(pianodisplay::kPowerKey, new OSBoolean(true));
  panel->messagePropertyChange(pianodisplay::kPowerKey);
  assert(h.watch.displayState() == pianodisplay::kOn);
  assert(h.wakes == wakesAfterPanel + 1);

  // Late keyboard claimed once via gIOFirstPublishNotification and interest registered.
  auto *kb = new IOService("PianoKeyboard");
  kb->setProp("piano-keyboard-attached", new OSBoolean(true));
  host_iokit::publishService(kb);
  assert(h.watch.keyboard() == kb && h.watch.keyboardInterested());
  assert(h.found.size() == 2 && h.found[1].first == "PianoKeyboard" && h.found[1].second);
  const int wakesAfterKb = h.wakes;
  assert(wakesAfterKb == wakesAfterPanel + 2);

  // Both hall and attachment changes affect Piano demand.
  kb->messagePropertyChange("piano-keyboard-hall");
  assert(h.wakes == wakesAfterKb + 1);
  kb->setProp("piano-keyboard-attached", new OSBoolean(false));
  kb->messagePropertyChange("piano-keyboard-attached");
  assert(h.wakes == wakesAfterKb + 2);
  kb->messagePropertyChange("unrelated");
  assert(h.wakes == wakesAfterKb + 2);

  // A second keyboard instance is rejected by CAS without leaking or re-logging.
  auto *kb2 = new IOService("PianoKeyboard");
  host_iokit::publishService(kb2);
  assert(h.watch.keyboard() == kb && h.found.size() == 2);
  assert(kb2->interestCount() == 0 && kb2->retainCount() == 1);

  auto *light = new IOService("AppleARMBacklight");
  host_iokit::publishService(light);
  assert(h.watch.backlight() == light && h.wakes == wakesAfterKb + 3);
  light->messagePropertyChange(nullptr);
  assert(h.wakes == wakesAfterKb + 4);
  h.watch.stop();
  assert(!panel->interestCount() && !kb->interestCount() && !light->interestCount());
  light->release();
  panel->release();
  kb->release();
  kb2->release();
  assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

void
testAlreadyPublishedServicesAndMessageFilter()
{
  host_iokit::reset();
  assert(!pianosensors::isKeyboardMessage(0xe0000001u, "piano-keyboard-attached"));
  assert(pianosensors::isKeyboardMessage(kIOMessageServicePropertyChange, "piano-keyboard-hall"));
  assert(pianosensors::isKeyboardMessage(kIOMessageServicePropertyChange, "piano-keyboard-attached"));
  assert(pianosensors::isKeyboardMessage(kIOMessageServicePropertyChange, nullptr));

  auto *panel = new IOService("NativeGopDisplay");
  panel->setProp(pianodisplay::kMessagesKey, new OSBoolean(true));
  panel->setProp(pianodisplay::kPowerKey, new OSBoolean(true));
  auto *kb = new IOService("PianoKeyboard");
  host_iokit::publishService(panel);
  host_iokit::publishService(kb);

  SensorHarness h;
  h.watch.start(SensorHarness::onWake, SensorHarness::onFound, &h, true);
  assert(h.found.size() == 2);
  assert(h.found[0].first == "NativeGopDisplay" && h.found[0].second);
  assert(h.found[1].first == "PianoKeyboard" && h.found[1].second);
  assert(h.watch.displayState() == pianodisplay::kOn && h.watch.keyboard() == kb);

  h.watch.stop();
  panel->release();
  kb->release();
  assert(host_iokit::liveLocks == 0 && host_iokit::liveNotifiers == 0 && host_iokit::liveObjects == 0);
}

}  // namespace

int
main()
{
  testDisplayAndKeyboardNotifications();
  testAlreadyPublishedServicesAndMessageFilter();
  std::printf("PASS sensors condition_watch host\n");
  return 0;
}
