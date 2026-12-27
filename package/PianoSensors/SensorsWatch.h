// SPDX-License-Identifier: BSD-2-Clause-Patent
// Notification-driven watchers for NativeGopDisplay (via PianoDisplayFollow.h) and the board's keyboard
// (gIOFirstPublishNotification + gIOGeneralInterest filtered to attachment and lid).
#ifndef PIANO_SENSORS_WATCH_H
#define PIANO_SENSORS_WATCH_H

#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <PianoDisplayFollow.h>
#include <string.h>

namespace pianosensors {

constexpr const char *kKeyboardAttachedKey = "piano-keyboard-attached";

inline bool isKeyboardMessage(UInt32 type, const void *arg)
{
  if (type != kIOMessageServicePropertyChange) return false;
  const char *name = static_cast<const char *>(arg);
  return name == nullptr || strcmp(name, kKeyboardAttachedKey) == 0 || strcmp(name, "piano-keyboard-hall") == 0;
}

class ConditionWatch {
 public:
  using WakeFn = void (*)(void *ctx);
  using FoundFn = void (*)(void *ctx, const char *service, bool interested);

  // Install callbacks once, before any synchronous matching or concurrent publication.
  void start(WakeFn wake, FoundFn found, void *ctx, bool followBacklight)
  {
    wake_ = wake;
    found_ = found;
    ctx_ = ctx;
    if (!display_.start(&ConditionWatch::onDisplayPower, this, &ConditionWatch::onDisplayPublished))
      found_(ctx_, "NativeGopDisplay", false);
    subscribe(keyboard_);
    if (followBacklight) subscribe(backlight_);
  }

  void stop()
  {
    display_.stop();
    unsubscribe(keyboard_);
    unsubscribe(backlight_);
  }

  int displayState() const { return display_.state(); }
  bool displayInterested() const { return display_.interested(); }
  IOService *keyboard() const { return __atomic_load_n(&keyboard_.service, __ATOMIC_ACQUIRE); }
  bool keyboardInterested() const { return keyboard_.interest != nullptr; }
  IOService *backlight() const { return __atomic_load_n(&backlight_.service, __ATOMIC_ACQUIRE); }

 private:
  static void onDisplayPower(void *ctx, int)
  {
    auto *self = static_cast<ConditionWatch *>(ctx);
    if (self->wake_) self->wake_(self->ctx_);
  }

  static void onDisplayPublished(void *ctx, IOService *)
  {
    auto *self = static_cast<ConditionWatch *>(ctx);
    if (self->found_) self->found_(self->ctx_, "NativeGopDisplay", self->display_.interested());
    if (self->wake_) self->wake_(self->ctx_);
  }

  struct Provider {
    const char *cls;
    IOService *service = nullptr;
    IONotifier *publish = nullptr, *interest = nullptr;
  };

  void subscribe(Provider &p)
  {
    OSDictionary *matching = IOService::serviceMatching(p.cls);
    if (matching) {
      p.publish = IOService::addMatchingNotification(
          gIOFirstPublishNotification, matching, &ConditionWatch::published, this, &p);
      matching->release();
    }
    if (!p.publish) found_(ctx_, p.cls, false);
  }

  static void unsubscribe(Provider &p)
  {
    if (p.publish) { p.publish->remove(); p.publish = nullptr; }
    if (p.interest) { p.interest->remove(); p.interest = nullptr; }
    IOService *service = __atomic_exchange_n(&p.service, nullptr, __ATOMIC_ACQ_REL);
    OSSafeReleaseNULL(service);
  }

  static IOReturn changed(void *target, void *ref, UInt32 type, IOService *, void *arg, vm_size_t)
  {
    auto *self = static_cast<ConditionWatch *>(target);
    if (type == kIOMessageServicePropertyChange && (ref != &self->keyboard_ || isKeyboardMessage(type, arg)))
      self->wake_(self->ctx_);
    return kIOReturnSuccess;
  }

  static bool published(void *target, void *ref, IOService *service, IONotifier *)
  {
    auto *self = static_cast<ConditionWatch *>(target);
    auto &p = *static_cast<Provider *>(ref);
    IOService *expected = nullptr;
    service->retain();
    if (!__atomic_compare_exchange_n(&p.service, &expected, service, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      service->release();
      return true;
    }
    p.interest = service->registerInterest(gIOGeneralInterest, &ConditionWatch::changed, self, &p);
    self->found_(self->ctx_, p.cls, p.interest != nullptr);
    self->wake_(self->ctx_);
    return true;
  }

  pianodisplay::Follow display_{};
  Provider keyboard_{"PianoKeyboard"}, backlight_{"AppleARMBacklight"};
  WakeFn wake_ = nullptr;
  FoundFn found_ = nullptr;
  void *ctx_ = nullptr;
};

}  // namespace pianosensors

#endif
