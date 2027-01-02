// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (native touch screen and injection).

// Called once, either before the thread starts or by the exiting worker.
// The shared summary table and the DMA mapping have kernel lifetime on Piano.
void PianoTouch::releaseTouch()
{
  __atomic_store_n(&fServing, false, __ATOMIC_RELEASE);
  if (__atomic_load_n(&gTouch, __ATOMIC_ACQUIRE) == this) {
    __atomic_store_n(&gTouch, nullptr, __ATOMIC_RELEASE);
    sysctl_unregister_oid(&gOidTouchInject);
    sysctl_unregister_oid(&gOidTouchTrace);
    sysctl_unregister_oid(&gOidTouchMode);
    sysctl_unregister_oid(&gOidTouchNative);
  }
  fMutedDark.stop();
  if (fLockNotice) fLockNotice->remove();   // waits for one under way
  fLockNotice = nullptr;
  fDisplayFollow.stop();
  fHallFollow.stop();
  if (fPublished) { fPublished->remove(); fPublished = nullptr; }
  OSSafeReleaseNULL(fEventService);
  if (fScreen) {
    fScreen->terminate(kIOServiceSynchronous);
    OSSafeReleaseNULL(fScreen);
  }
  if (fMt) {
    fMt->terminate(kIOServiceSynchronous);
    OSSafeReleaseNULL(fMt);
  }
  OSSafeReleaseNULL(fReport);
  OSSafeReleaseNULL(fMtReport);
  if (fScreenLock) IOLockFree(fScreenLock);
  if (fUuidLock) IOLockFree(fUuidLock);
  if (fInjectLock) IOLockFree(fInjectLock);
  if (fMtBuffers) IOFreeData(fMtBuffers, sizeof(TrackpadBuffers));
  if (fInjectNext) IOFreeData(fInjectNext, sizeof(InjectScript));
  if (fInjectPlay) IOFreeData(fInjectPlay, sizeof(InjectScript));
  if (fTrace) IOFreeData(fTrace, sizeof(ContactTrace));
  fTrace = nullptr;
  if (fPin.page) {
    fPin.mask();
    if (fPin.ok) {
      __atomic_store_n(&fPin.s->gpio1[fPin.slot], 0u, __ATOMIC_RELEASE);
      __atomic_fetch_and(&fPin.s->claimed, ~(1u << fPin.slot), __ATOMIC_RELEASE);
      fPin.ok = false;
    }
    setCtl(kIrq, gPin[kIrq].ctl);
    for (unsigned i = kMiso; i <= kCs; ++i) {
      wr32(pinVa(i) + kIo, gPin[i].io & 2u);
      setCtl(i, gPin[i].ctl);
    }
  }
  for (auto &pin : gPin) {
    OSSafeReleaseNULL(pin.page.map);
    pin.page.va = 0;
  }
  Region *regions[] = {&gGcc, &gSe, &gQup, &gSmmu};
  for (Region *r : regions) {
    OSSafeReleaseNULL(r->map);
    r->va = 0;
  }
  freeFrameBuffers();
  if (fNumbers) IOFreeData(fNumbers, sizeof(PanelNumbers));
  fNumbers = nullptr;
}

void PianoTouch::stop(IOService *provider)
{
  __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
  wakeWorker();
  while (__atomic_load_n(&fRunning, __ATOMIC_ACQUIRE)) IOSleep(1);
  if (fJoined) PMstop();
  IOService::stop(provider);
}
