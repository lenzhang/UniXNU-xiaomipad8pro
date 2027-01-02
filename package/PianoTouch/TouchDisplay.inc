// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (package/PianoTouch/PianoTouch.cpp).

// The power work loop may publish synchronously. Keep its short UUID
// critical section independent of HID report delivery and termination.
bool PianoTouch::watchDisplay()
{
  fPower.followDisplay = gArgs.display != 0;
  if (gArgs.level >= 2) {
    fScreenLock = IOLockAlloc();
    fUuidLock = IOLockAlloc();
    fReport = IOBufferMemoryDescriptor::withCapacity(kScreenReportBytes, kIODirectionNone);
    fMtReport = IOBufferMemoryDescriptor::withCapacity(kMtMaxReport, kIODirectionNone);
    fMtBuffers = static_cast<TrackpadBuffers *>(IOMallocZeroData(sizeof(TrackpadBuffers)));
    if (!fScreenLock || !fUuidLock || !fReport || !fMtReport || !fMtBuffers) return false;
    fReport->setLength(kScreenReportBytes);
    fMtReport->setLength(kMtMaxReport);
    watchEventServices();
    if (!fPublished) return false;
    if (!publishTrackpad()) note("trackpad: not there: the touch screen alone, machdep.piano_touch_mode stays 0");
    watchLock();
    if (gArgs.nativeUuid[0]) {
      strlcpy(fNativeUuid, gArgs.nativeUuid, sizeof fNativeUuid);
      fNativeUuidSource = "piano-touch-native-uuid";
      if (!publishNative(true)) return false;
    }
  }
  if (!fDisplayFollow.start([](void *context, int state) {
        auto *t = static_cast<PianoTouch *>(context);
        if (t->fPower.followDisplay) t->displayKick(state == pianodisplay::kOff);
      }, this, [](void *context, IOService *panel) {
        auto *t = static_cast<PianoTouch *>(context);
        if (t->fUuidLock && !gArgs.nativeUuid[0] && t->fUuid.record(panel, t->fUuidLock)) t->wakeWorker();
      })) note("display: failed to watch NativeGopDisplay");
  if (!fHallFollow.start([](void *context, int state) {
        auto *t = static_cast<PianoTouch *>(context);
        t->displayKick(state == pianodisplay::kOff);
      }, this)) note("hall: failed to watch PianoKeyboard");
  if (fPower.followDisplay)
    fMutedDark.start(pianodark::kSlotTouch, [](void *context) {
      auto *t = static_cast<PianoTouch *>(context);
      t->displayKick(t->fMutedDark.active());
    }, this);
  syncDisplay();
  return true;
}

void PianoTouch::syncDisplay()
{
  char uuid[sizeof fNativeUuid] = {};
  if (!fUuidLock || !fUuid.takePending(fUuidLock, uuid, sizeof uuid)) return;
  IOLockLock(fScreenLock);
  if (fScreenReplacing || fUuidOverride) {
    IOLockUnlock(fScreenLock);
    return;
  }
  strlcpy(fNativeUuid, uuid, sizeof fNativeUuid);
  fNativeUuidSource = "NativeGopDisplay";
  if (!fScreen) {
    IOLockUnlock(fScreenLock);
    publishNative(true);
    return;
  }
  // Serialize with the first-publish copy. Otherwise a matching child
  // can overwrite a replacement UUID with the previous screen property.
  fNativeUuidOnService = updateScreenDisplayUuid(fScreen, fEventService, uuid);
  IOLockUnlock(fScreenLock);
}

int PianoTouch::displayState() const
{
  if (!fPower.followDisplay) return pianodisplay::kUnknown;
  return fMutedDark.active() ? pianodisplay::kOff : fDisplayFollow.state();
}

void PianoTouch::displayKick(bool off)
{
  if (off) __atomic_store_n(&fBlankPending, true, __ATOMIC_RELEASE);
  wakeWorker();
}
