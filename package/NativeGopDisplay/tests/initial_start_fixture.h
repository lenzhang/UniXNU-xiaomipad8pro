// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopSwapAccounting.h"
#include "../GopModes.h"
#include "../GopPanelPower.h"
#include "../GopDpHead.h"
#include "../GopFrameInfo.h"
#include "../GopCompose.h"
#include "../GopLayerRoles.h"
#include "../GopSwapInfo.h"
#include "../GopTimedPresent.h"
#include "../../PianoDpu/DpuModes.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../PianoDp/DpFake.h"
#include "../../PianoDp/DpStream.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

// Fixed-capacity fake objects for one synchronous IOMFB start. The recorded properties are the
// ones the family needs to register the internal display. No macOS frameworks run in this test.
using IOReturn = int;
enum {
  kIOReturnSuccess = 0,
  kIOReturnUnsupported = static_cast<int>(0xe00002c7u),
  kIOReturnBusy = static_cast<int>(0xe00002d5u),
  kIOReturnNotReady = static_cast<int>(0xe00002d8u),
  kIOReturnAborted = static_cast<int>(0xe00002ebu),
  kIOReturnOffline = static_cast<int>(0xe00002d7u),
  kIOReturnNoResources = static_cast<int>(0xe00002beu),
  kIOReturnBadArgument = static_cast<int>(0xe00002c2u)
};
constexpr unsigned kColorID = gopmodes::kColorID, kTimingID = gopmodes::kTimingID;
enum {
  kElementID, kElementScore, kHardwareStarted, kDisplayWidth, kDisplayHeight, kIOServiceAsynchronous,
  kCurrentSwap, kSwapID, kSwapDropReasons, kSwapInfoTime, kSwapInfoA, kSwapInfoB, kNotifyMask, kNotifyLastTime,
  kNotifyAsyncReference, kNotifyAsyncCallback, kNotifyAsyncRefcon, kTestOffsets
};
void logMessage(const char *, ...) {}
#define GOPLOG(...) logMessage(__VA_ARGS__)
#define IOLog(...) logMessage(__VA_ARGS__)
#define OSSafeReleaseNULL(p) releaseAndClear(p)
template <class T> void releaseAndClear(T *&p) { p = nullptr; }

constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;
unsigned slept, delayCalls;
void IOSleep(unsigned ms)
{
  slept += ms;
  ++delayCalls;
}
unsigned frameInfoArg, relbufInfoArg;
void PE_parse_boot_argn(const char *key, void *result, size_t size)
{
  const unsigned *value = nullptr;
  if (!strcmp(key, "native-gop-display-frame-info"))
    value = &frameInfoArg;
  if (!strcmp(key, "gop-relbufinfo"))
    value = &relbufInfoArg;
  if (value) {
    assert(size == sizeof(*value));
    std::memcpy(result, value, size);
  }
}
#define NATIVE_GOP_IOMFB_ABI 2
bool cursorPlaneAvailable = true;
bool cursorPlaneEnabled() { return cursorPlaneAvailable; }
std::vector<std::string> policyKeys;   // the layer/cursor policy keys in the order the driver publishes them
struct {
  unsigned verified, fallback, firmware, retries, failed;
} gInitialMode;
uint64_t gRetriedPanel;
void registerInitialModeSysctl() {}
unsigned lastNativeWidth, lastNativeHeight;
unsigned lastVendor, lastProduct;
uint64_t lastAspect;
unsigned lastColorSpace, lastMinScale, lastMaxScale;   // ioavColorWithCapabilities' sixth word; RGBLayer_{MinScaleFraction,MaxScale}
bool lastSRGB;
void countInitial(unsigned &count) { ++count; }
template <class T> T &at(void *, unsigned offset)
{
  static T values[kTestOffsets];
  return values[offset];
}
struct IOService {
  void *dpContext = nullptr;
  IOReturn (*mode)(void *, pianodpd::Request &) = nullptr;
  IOReturn callPlatformFunction(const char *name, bool wait, void *p1, void *p2, void *p3, void *p4)
  {
    assert(!strcmp(name, pianodpd::kSubmitFunction) && !wait && p1 && !p2 && !p3 && !p4);
    return mode(dpContext, *static_cast<pianodpd::Request *>(p1));
  }
  unsigned rematches = 0;
  uint64_t getRegistryEntryID() const { return reinterpret_cast<uintptr_t>(this); }
  void registerService(unsigned) { ++rematches; }
};
class OSObject {};
struct OSData : OSObject {
  uint32_t width, height;
  static OSData *withBytes(const void *bytes, size_t size) {
    static OSData data;
    assert(size == 8);
    const auto *pair = static_cast<const uint32_t *>(bytes);
    data.width = __builtin_bswap32(pair[0]);
    data.height = __builtin_bswap32(pair[1]);
    return &data;
  }
};
struct OSNumber : OSObject {
  unsigned value;
  static OSNumber *withNumber(unsigned value, unsigned bits) {
    static OSNumber number[2];
    static unsigned index;
    assert(bits == 32);
    auto &item = number[index++ % 2];
    item.value = value;
    return &item;
  }
};
static unsigned cursorLimits;
struct OSArray;
struct OSDictionary : OSObject {
  bool setObject(const char *, OSArray *);
  uint64_t maxLayers = 0, fullFrame = 0;
  unsigned maxLayersBits = 0, fullFrameBits = 0;
  static OSDictionary *withCapacity(unsigned)
  {
    static OSDictionary object;
    object = {};
    return &object;
  }
  template <class T> bool setObject(const char *key, T value)
  {
    if constexpr (std::is_same_v<T, bool>)
      if (!strcmp(key, "DefaultColorSpaceIsSRGB")) lastSRGB = value;
    return true;
  }
};
struct OSArray : OSObject {
  unsigned count = 0;
  static OSArray *withCapacity(unsigned)
  {
    static OSArray arrays[8];
    static unsigned next;
    auto &array = arrays[next++ % 8];
    array.count = 0;
    return &array;
  }
  void release() {}
  OSData backings[5] = {};
  bool setObject(OSData *data) {
    assert(count < 5);
    backings[count++] = *data;
    return true;
  }
  unsigned sizes[4] = {};
  bool setObject(OSNumber *n) {
    assert(count < 4);
    sizes[count++] = n->value;
    return true;
  }
  bool setObject(OSObject *)
  {
    ++count;
    return true;
  }
  unsigned getCount() const { return count; }
  OSObject *getObject(unsigned) { static OSObject object; return &object; }
};
inline bool OSDictionary::setObject(const char *key, OSArray *values)
{
  if (!strcmp(key, "MaxSrcRectWidthForPipe") || !strcmp(key, "MaxSrcRectHeightForPipe")) {
    assert(values->count == 4 && values->sizes[0] >= 3200 && values->sizes[1] == 512);
    assert(!values->sizes[2] && !values->sizes[3]);
    ++cursorLimits;
  }
  return true;
}
OSDictionary *point(unsigned, unsigned) { return OSDictionary::withCapacity(2); }
bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
  if (!strcmp(key, "MaxNumLayers")) {
    dictionary->maxLayers = value;
    dictionary->maxLayersBits = bits;
  }
  if (!strcmp(key, "FullFrameRequired")) {
    dictionary->fullFrame = value;
    dictionary->fullFrameBits = bits;
  }
  if (!strcmp(key, "NativeFormatHorizontalPixels"))
    lastNativeWidth = unsigned(value);
  if (!strcmp(key, "NativeFormatVerticalPixels"))
    lastNativeHeight = unsigned(value);
  if (!strcmp(key, "LegacyManufacturerID"))
    lastVendor = unsigned(value);
  if (!strcmp(key, "ProductID"))
    lastProduct = unsigned(value);
  if (!strcmp(key, "PreciseAspectRatio"))
    lastAspect = value;
  if (!strcmp(key, "RGBLayer_MinScaleFraction"))
    lastMinScale = unsigned(value);
  if (!strcmp(key, "RGBLayer_MaxScale"))
    lastMaxScale = unsigned(value);
  return true;
}
template <class... Args> bool appendString(Args...) { return true; }
template <class... Args> bool appendDictionary(Args...) { return true; }
template <class... Args> OSObject *ioavColorWithCapabilities(int, int, int, int, int, int space, Args...)
{
  lastColorSpace = unsigned(space);
  static OSObject color;
  return &color;
}
struct Element {
  unsigned width, height, hz, id, hfp;
};
std::vector<Element> elements;
bool appendTiming(OSArray *array, OSArray *, unsigned id, unsigned width, unsigned height, unsigned hz,
                  const pianodpu::Mode *mode, const pianodp::DpExternalTiming *)
{
  elements.push_back({width, height, hz, id, mode ? mode->hfp : 0});
  return array->setObject(static_cast<OSObject *>(nullptr));
}
enum { vblFired, vblankIrqFired, jobDoneAction, holdKickAction, plugFired, dpHeadChanged, gPowerStates };
constexpr unsigned kMillisecondScale = 1000000;
enum { THREAD_UNINT, THREAD_TIMED_OUT };
void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *deadline) { *deadline = uint64_t(interval) * scale; }
void IOLockLock(void *) {}
void IOLockUnlock(void *) {}
bool rejectJobDone;
struct Event {
  static Event *source()
  {
    static Event ev;
    return &ev;
  }
  static Event *timerEventSource(void *, int) { return source(); }
  static Event *interruptEventSource(void *, int action)
  {
    return action == jobDoneAction && rejectJobDone ? nullptr : source();
  }
  static Event *commandGate(OSObject *owner)
  {
    static Event gate;
    gate = {};
    gate.owner = owner;
    return &gate;
  }
  void enable() {}
  void retain() {}
  int addEventSource(Event *) { return kIOReturnSuccess; }
  OSObject *owner = nullptr;
  bool inGate = false;
  unsigned powerWaits = 0;
  template <class Action> IOReturn runAction(Action action, OSObject *target)
  {
    return runActionOn(action, target, nullptr, nullptr);
  }
  template <class Action> IOReturn runAction(Action action, void *arg, void *reply)
  {
    return runActionOn(action, owner, arg, reply);
  }
  template <class Action> IOReturn runAction(Action action, OSObject *target, void *arg)
  {
    return runActionOn(action, target, arg, nullptr);
  }
  template <class Action> IOReturn runActionOn(Action action, OSObject *target, void *arg, void *reply)
  {
    assert(!inGate);
    inGate = true;
    const auto result = action(target, arg, reply, nullptr, nullptr);
    inGate = false;
    return result;
  }
  void commandSleep(void *, int) { assert(false && "no concurrent selector in the startup fixture"); }
  int commandSleep(void *, uint64_t deadline, int)
  {
    assert(inGate && deadline == uint64_t(pianodpu::modes::kModeWaitMs) * kMillisecondScale);
    ++powerWaits;
    return THREAD_TIMED_OUT;
  }
  void commandWakeup(void *, bool) { assert(inGate); }
  void setTimeoutMS(unsigned) {}
  void PMRegisterDevice(void *, void *) {}
};
using IOTimerEventSource = Event;
using IOInterruptEventSource = Event;
using IOCommandGate = Event;
// The display hold's kick registration (GopDisplayHold.h's table lives in NativeGOPPresenter.cpp, which needs a real
// work loop): here registrations are counted, so start_hardware's unconditional kick registration stays checked.
namespace gophold {
inline unsigned kickRegistrations = 0;
struct Failure;
struct DisplayQueue { bool registered = false; };
inline void registerQueue(DisplayQueue &queue, Event *, OSObject *, Event *, void (*)(OSObject *, const Failure &))
{ queue.registered = true; ++kickRegistrations; }
inline void unregisterQueue(DisplayQueue &queue) { if (queue.registered) --kickRegistrations; queue = {}; }
}
namespace IOMFB
{
struct RefreshTimingAttributes;
}
bool iomfbSetDisplayRefreshProperties(void *) { return true; }
struct IOMFBSwapIORequest {};
struct IOMFBNotifyRequest {};
struct SwapInfoBlob {};
using IOMFB_NotificationType = unsigned;
using io_user_reference_t = uint64_t;
constexpr unsigned kIOUserNotifyOptionCanDrop = 1;
constexpr uint64_t kReleaseTime = 1000;
uint64_t mach_absolute_time() { return kReleaseTime; }
static void absolutetime_to_nanoseconds(uint64_t value, uint64_t *ns) { *ns = value; }
struct IOMobileFramebufferLegacy : OSObject {
  alignas(8) uint8_t familyState[9120] = {};
  bool finfo_support_io_shared_queue() { return true; }
  unsigned clientCloses = 0;
  IOReturn last_client_close() { ++clientCloses; return 0x4c1a2e80; }   // its body is `ret`: the low word of "this"
};
struct task;
struct NativeGopDisplay : IOMobileFramebufferLegacy {
  static inline NativeGopDisplay *sDisplays[2];
  bool fExternal = false, fPhysical = false, fPairRequested = false, fBuiltin = true, fDynamicRefresh = false,
       fNativeModes = false, fHardwareAttached = false;
  bool nativeReady = false;
  bool fRefreshContract = true, fFlipMode = true, fDirectEnabled = false, fScalerEnabled = true, fFirmwareMode = false;
  bool fModeGateAttached = false, fDpuPanel = false, fPlugged = false, fDpuNightShift = false;
  bool fModeActive = false, fModeClosing = false, inactive = false;
  bool fTimedPresent = true;
  uint64_t fTimedVblankStamp = 0;
  goptimed::VblankPhase fTimedPhase;
  bool fPowerPublished = false, fPowerPublishedOn = false, fVblankArmed = false, fVblIdle = false;
  uint64_t fVBLDue = 0;
  unsigned fChosenMode = 0;
  uint32_t fDpuPcc = 0;
  uint32_t chosenTimingID() const;
  IOReturn get_block(task *, unsigned, unsigned, const unsigned long long *, unsigned, unsigned char *, unsigned long) const;
  bool deferred() const { return gopmodes::kTimings[fChosenMode].hz != fRefreshHz; }
  // What WindowServer reads at each display-on (IOMobileFramebufferGetDigitalOutMode); 0: an error.
  unsigned current() const
  {
    unsigned words[11];
    std::memset(words, 0xff, sizeof words);
    if (get_block(nullptr, 0x41, 0, nullptr, 0, reinterpret_cast<unsigned char *>(words), sizeof words) != kIOReturnSuccess) return 0;
    for (unsigned i = 0; i < 11; ++i) assert(i == 2 || words[i] == (i == 1 ? 100u : 0u));
    return words[2];
  }
  gopcompose::PanelPower fPanelPower;
  void *fCopyLock = nullptr;
  bool fRelbufInfo = false;
  bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
  unsigned fWidthMM = 239, fHeightMM = 163, fRefreshHz = 120, fDpuModeHz = 120, fFrameInfoMode = 0, fVblankArg = 1,
           fDefer = gopcompose::kDeferAlways, fFrameInfoSend = 1, fCursorMode = 1;
  int fFrameInfoPhaseUs = gopframeinfo::kPhaseDefaultUs;
  struct {
    unsigned long v_width = 3200, v_height = 2136, v_rowBytes = 12800;
  } fVideo;
  pianodpd::Head fDpMode{};
  gopdp::HeadState fDpState;
  uint64_t fDpGeneration = 0;
  unsigned fDpPitch = 96, dpFramesCleared = 0, dpModeCalls = 0;
  uint64_t dpGeneration() const { return fDpGeneration; }
  IOService *fDpPort = nullptr;
  IOService *dpPort() { return fDpPort; }
  IOReturn dpModeStatus = kIOReturnSuccess;
  static inline NativeGopDisplay *sLit[2];
  bool clearDpFrames()
  {
    assert(fModeWorkLoop->inGate);
    ++dpFramesCleared;
    fDpState.observe({});
    fDpGeneration = 0;
    return true;
  }
  bool removeDpHead()
  {
    clearDpFrames();
    fPlugged = false;
    return true;
  }
  pianodp::FakeConfig fFake{};
  const char *fModeIDKey = "DPTimingModeId";
  OSArray *fModeIDs = nullptr;
  Event *fVBL = nullptr, *fVblankIrq = nullptr, *fModeGate = nullptr, *fModeWorkLoop = nullptr, *fJobDone = nullptr,
        *fPlugTimer = nullptr;
  // The event sources allocated in start_hardware.
  struct SwapState {
    gopaccount::Accounting accounting;
    Event *dpHeadEvent = nullptr;
    pianodpd::Request dpHeadQuery, dpHeadConfirm;
    struct DpModeTable {
      pianodpd::HeadMode list[pianodp::kMaxExternalTimingModes]{};
      uint32_t count = 0, nativeIndex = 0;
      uint16_t nativeWidth = 0, nativeHeight = 0;
    } dpModes;
    gopdp::RefusedModes dpRefused;
    struct {
      uint64_t taken = 0, idle = 0, lt2 = 0;
      unsigned left = 0;
    } completionVbl;
    bool completingCursor = false, showing = false;
    uint32_t activeCursorSwapID = 0;
    bool isMarkedCursorSwap(uint32_t id) const { return id && activeCursorSwapID == id; }
    struct Hold {
      Event *kick = nullptr;
      gophold::DisplayQueue queue;
      uint32_t swapID = 0;
      uint64_t deferredSwaps = 0, deferrals = 0, expired = 0;
    } hold;
  };
  void dropFailedSwaps_gated(const gophold::Failure &) {}
  SwapState timeline;
  SwapState *fSwapTimeline = &timeline;
  Event *getWorkLoop() { return Event::source(); }
  Event *getPlatform() { return Event::source(); }
  IOService *getProvider() { return nullptr; }
  void PMinit() {}
  void registerPowerDriver(void *, int, int) {}
  void hotPlug_notify(unsigned plugged) { connected = plugged; }
  // WindowServer's pointer client (IOMobileFramebuffer's kern_GetDisplaySize): the size it read first stays until a power notification.
  bool fDisplayOn = true;
  uint32_t pointerWidth = 0, pointerHeight = 0;
  unsigned powerNotices = 0;
  void powerstate_notify(bool system, bool on)
  {
    assert(system && on == fDisplayOn);
    pointerWidth = pointerHeight = 0;
    ++powerNotices;
  }
  bool pointerSees(uint32_t width, uint32_t height)
  {
    if (!pointerWidth) {
      pointerWidth = at<uint32_t>(this, kDisplayWidth);
      pointerHeight = at<uint32_t>(this, kDisplayHeight);
    }
    return pointerWidth == width && pointerHeight == height;
  }
  void stop_hardware_gated() {}
  IOReturn last_client_close();
  gopcompose::Pipeline fPipe;
  uint64_t fDirectClosedThrough = 0;
  unsigned pauses = 0, resumes = 0;
  bool canRetire = true;
  bool pausePresentation()
  {
    assert(getWorkLoop()->inGate && fDirectClosedThrough == fPipe.serial && !clientCloses);
    ++pauses;
    return canRetire;
  }
  bool pausePresentation(bool, bool = false)
  {
    assert((fModeGate && fModeGate->inGate) || getWorkLoop()->inGate);
    ++pauses;
    return canRetire;
  }
  void invalidateCursorHoldImage() { assert(canRetire && pauses > resumes); }
  void resumePresentation() { assert((getWorkLoop()->inGate || (fModeGate && fModeGate->inGate)) && pauses); ++resumes; }
  bool isInactive() const { return inactive; }
  void disconnectMode(gopmodes::Presentation) { online = false; }
  bool vblankReady() const { return true; }
  void vblankArm(bool armed) { fVblankArmed = armed; }
  void commitDynamicMode(unsigned index)
  {
    assert(fModeGate->inGate || getWorkLoop()->inGate);
    timing = gopmodes::kTimings[index].id;
    fRefreshHz = gopmodes::kTimings[index].hz;
  }
  void releaseStartupOwners() { ++cleanups; }
  void releaseDisplayResources() { ++cleanups; }
  bool prepareRefreshPair() { return (fModeIDs = OSArray::withCapacity(1)) != nullptr; }
  void get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) {}
  void nightShiftCall(const char *) {}
  unsigned panelPublications = 0;
  bool setProperty(const char *key, OSArray *array)
  {
    if (!strcmp(key, "scale-resolutions")) {
      assert(!fExternal && !fPhysical && array->getCount() == 5);
      for (unsigned i = 0; i < 5; ++i) {
        const auto &size = array->backings[i];
        assert(size.width == 400 * (9 - i) && size.height == 267 * (9 - i));
        assert(size.width * 2136 == size.height * 3200);
      }
      ++panelPublications;
    }
    if (!strcmp(key, "TimingElements"))
      timingCount = array->getCount();
    return true;
  }
  bool setProperty(const char *key, OSDictionary *dictionary)
  {
    if (!strcmp(key, "IOMFBNumLayers")) {
      assert(!connected && !registered);
      policyKeys.push_back(key);
      if (!acceptLayerProperty) return false;
      maxLayers = dictionary->maxLayers;
      maxLayersBits = dictionary->maxLayersBits;
      fullFrame = dictionary->fullFrame;
      fullFrameBits = dictionary->fullFrameBits;
      ++layerPublications;
    }
    return true;
  }
  bool setProperty(const char *key, bool value)
  {
    if (!strcmp(key, "IOMFBRGBSupportsCursorOnSCLregionKey")) {
      assert(!connected && !registered && fMaxLayers == 2 && maxLayers == 1 && value);
      sclCursor = value;
      policyKeys.push_back(key);
    } else if (!strcmp(key, "IOMFBYUVSupportKey")) {
      assert(!connected && !registered);
      yuvSupport = value;
      ++yuvSupportPublications;
      policyKeys.push_back(key);
    } else if (!strcmp(key, "IOMFBYUV420UnSupported")) {
      assert(!connected && !registered);
      yuv420Unsupported = value;
      ++yuv420Publications;
    } else if (!strcmp(key, "IOMFBYUVPackedUnSupported")) {
      assert(!connected && !registered);
      yuvPackedUnsupported = value;
      ++yuvPackedPublications;
    } else if (!strcmp(key, "IOMFBSupportsICC")) {
      // QuartzCore reads the limits when the display is registered, and takes a missing key as true.
      assert(!connected && !registered && !value);
      if (!acceptIccProperty) return false;
      ++iccDeclined;
    } else if (!strcmp(key, "IOMFBSupportsGPLite")) {
      // the dedicated cursor plane is advertised exactly with the pointer plane, before registration
      assert(!connected && !registered && fMaxLayers == 2 && maxLayers == 1 && value);
      if (!acceptGpliteProperty) return false;
      gplite = value;
      ++gplitePublications;
      policyKeys.push_back(key);
    }
    return true;
  }
  bool removeProperty(const char *key)
  {
    if (!strcmp(key, "IOMFBSupportsGPLite")) {
      assert(!connected && !registered && gplite && fMaxLayers == 2 && maxLayers == 1);
      gplite = false;
      ++gpliteRemovals;
    }
    return true;
  }
  bool setProperty(const char *key, OSObject *value)
  {
    if (!strcmp(key, "DPTimingModeId")) {
      assert(value == fModeIDs->getObject(0));
      timing = gopmodes::kTimings[0].id;
    }
    return true;
  }
  template <class T> bool setProperty(const char *, T) { return true; }
  bool setProperty(const char *key, uint64_t value, unsigned)
  {
    if (!strcmp(key, "PianoRefreshRefused"))
      refusedHz = unsigned(value);
    if (!strcmp(key, "DisplayWidth"))
      width = value;
    if (!strcmp(key, "DisplayHeight"))
      height = value;
    if (!strcmp(key, "DPTimingModeId"))
      timing = value;
    if (!strcmp(key, "SupportRelbufInfoCb")) {
      assert(!connected && !registered && value == 1);
      if (!acceptRelbufProperty)
        return false;
      relbufProperty = true;
    }
    return true;
  }
  int setPianoDpuMode(unsigned, unsigned &verified, pianodpu::modes::ModeCall *call)
  {
    ++calls;
    if (call) {
      if (!call->runtime) ++hardwarePreflights;
      call->nativeReady = nativeReady;
      call->held = held;
    }
    if (notReady) {
      --notReady;
      return kIOReturnNotReady;
    }
    verified = reportedHz;
    return status;
  }
  bool startOnce(IOService *)
  {
    if (!start_hardware()) return false;
    registeredFrameInfoMode = fFrameInfoMode;
    return registered = true;
  }
  bool start(IOService *);
  bool start_hardware();
  bool createDisplayAttributes();
  void withdrawCursorPlane();
  IOReturn publishInitialMode();
  IOReturn set_digital_out_mode(unsigned colorID, unsigned timingID);
  IOReturn setDpMode(unsigned timingID);
  IOReturn refuseDpMode(unsigned timingID, IOReturn why);
  void setDpGeometry(const pianodpd::Head &);
  IOReturn setDynamicMode(unsigned index);
  IOReturn applyDynamicMode(unsigned index);
  IOReturn restoreDynamicMode();
  IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned);
  IOReturn supported_frame_info(unsigned, unsigned *, char (*)[64], unsigned *);
  bool finfo_support_io_shared_queue();
  IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool);
  IOReturn notify_swap_done_gated(unsigned, SwapInfoBlob *, unsigned *, unsigned);
  IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *);
  void completeDisplaySwap_gated(IOMFBSwapIORequest *);
  void flushSwapInfo_gated();
  void releaseUnshownLayers(IOMFBSwapIORequest *) { assert(false); }   // every swap here is shown
  IOReturn swap_complete_gated()
  {
    fSwapTimeline->showing = true;
    auto *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    completed = notify_swap_done_gated(at<uint32_t>(swap, kSwapID), nullptr, nullptr, 0);
    return completed;
  }
  void holdPanel()
  {
    assert(online && pauses == resumes + 1);   // before the worker goes on
    ++holds;
  }
  bool presentationOnline() const { return online; }
  struct SwapInfo {
    uint32_t swapID;
    uint64_t words[5];
  };
  gopswapinfo::Ring<SwapInfo, 6> fSwapInfo;
  gopframeinfo::Pending fFrameInfoPending;
  gopframeinfo::Stats fFrameInfoStats;
  IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;
  IOReturn completed = kIOReturnNotReady;
  bool online = true, held = false;
  unsigned holds = 0;
  int status = kIOReturnUnsupported;
  unsigned reportedHz = 0, notReady = 0, calls = 0, cleanups = 0, width = 0, height = 0, timing = 0, timingCount = 0;
  unsigned hardwarePreflights = 0, refusedHz = 0;
  unsigned registeredFrameInfoMode = 0;
  bool registered = false, connected = false;
  bool relbufProperty = false, acceptRelbufProperty = true;
  bool acceptLayerProperty = true, sclCursor = false;
  bool acceptGpliteProperty = true, gplite = false;
  unsigned gplitePublications = 0, gpliteRemovals = 0;
  bool yuvSupport = true, yuv420Unsupported = false, yuvPackedUnsupported = false;
  unsigned yuvSupportPublications = 0, yuv420Publications = 0, yuvPackedPublications = 0;
  bool acceptIccProperty = true;
  unsigned iccDeclined = 0;
  uint64_t maxLayers = 0, fullFrame = 0;
  unsigned maxLayersBits = 0, fullFrameBits = 0, layerPublications = 0, fMaxLayers = 1;   // fullFrameBits 0: FullFrameRequired is absent
};

struct {
  uint64_t held, flushed, dropped, dispatched;
} gSwapInfoStats;
std::vector<uint64_t> relbufPacket, frameInfoPacket;
unsigned relbufCalls;
IOMFBNotifyRequest subscriber;
IOReturn iomfbRelbufInfoDispatch(NativeGopDisplay *, unsigned id, uint64_t first, uint64_t second)
{
  ++relbufCalls;
  relbufPacket = {id, first, second};
  return kIOReturnNoResources;  // the family can drop this async message
}
IOReturn userClientSendAsyncResult(io_user_reference_t *, IOReturn result, io_user_reference_t *args, unsigned count, unsigned options)
{
  assert(result == kIOReturnSuccess && options == kIOUserNotifyOptionCanDrop);
  frameInfoPacket.assign(args, args + count);
  return kIOReturnSuccess;
}
// IOMobileFramebufferLegacy::add_notification_gated, type 3: only the classic answer fills OSAsyncReference64.
void modelFrameInfoAddNotification(NativeGopDisplay *display)
{
  at<io_user_reference_t>(&subscriber, kNotifyAsyncReference) = 0;
  at<io_user_reference_t>(&subscriber, kNotifyAsyncCallback) = 0;
  at<io_user_reference_t>(&subscriber, kNotifyAsyncRefcon) = 0;
  if (display->finfo_support_io_shared_queue()) return;
  at<io_user_reference_t>(&subscriber, kNotifyAsyncReference) = 0x1001;  // wake port, 64-bit flag
  at<io_user_reference_t>(&subscriber, kNotifyAsyncCallback) = 0x2000;
  at<io_user_reference_t>(&subscriber, kNotifyAsyncRefcon) = 0x3000;
}
void iomfbSwapInfoDispatch(NativeGopDisplay *display, void *blob)
{
  assert(display->do_swap_info_notify_gated(&subscriber, static_cast<SwapInfoBlob *>(blob)) == kIOReturnSuccess);
}

void testFrameInfoNotifications()
{
  NativeGopDisplay d;
  d.fFrameInfoMode = gopframeinfo::kContinuous;
  IOMFBSwapIORequest request;
  at<IOMFBSwapIORequest *>(&d, kCurrentSwap) = &request;
  at<uint32_t>(&request, kSwapID) = 7;
  at<uint64_t>(&request, kSwapInfoA) = 0x123456789ull;
  unsigned count, flags;
  char key[64];
  assert(!d.finfo_support_io_shared_queue());
  modelFrameInfoAddNotification(&d);
  assert(at<io_user_reference_t>(&subscriber, kNotifyAsyncReference) == 0x1001);
  assert(at<io_user_reference_t>(&subscriber, kNotifyAsyncCallback) == 0x2000);
  assert(at<io_user_reference_t>(&subscriber, kNotifyAsyncRefcon) == 0x3000);
  assert(d.supported_frame_info(4, &count, &key, &flags) == kIOReturnSuccess && count == 6 && !std::strcmp(key, "CA_mode"));
  assert(d.supported_frame_info(5, &count, &key, &flags) == kIOReturnSuccess && !std::strcmp(key, "Min_FrameTime"));
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 0x4000003f) == kIOReturnSuccess);
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 3) == kIOReturnSuccess);
  assert(d.set_frame_info_notification_state_gated(&subscriber, false) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 3);
  d.fFrameInfoPending = {7, 100, 120};
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnSuccess && relbufCalls == 0);
  assert((relbufPacket.empty() && frameInfoPacket == std::vector<uint64_t>{3, 7, 100, 0}));
  assert(d.fFrameInfoStats.packets == 1 && d.fFrameInfoStats.sendErrors == 0);

  // The kernel accepts a reference with no port without sending. The driver must not call that a delivered packet.
  at<io_user_reference_t>(&subscriber, kNotifyAsyncReference) = 3;  // flag bits only: still no port
  frameInfoPacket.clear();
  NativeGopDisplay::SwapInfo noPort{11, {150, 0, 0, 0, 0}};
  assert(d.do_swap_info_notify_gated(&subscriber, reinterpret_cast<SwapInfoBlob *>(&noPort)) == kIOReturnSuccess);
  assert(frameInfoPacket.empty() && d.fFrameInfoStats.packets == 1 && d.fFrameInfoStats.sendErrors == 0);
  assert(d.fFrameInfoStats.noPort == 1 && at<uint64_t>(&subscriber, kNotifyLastTime) == 100);
  modelFrameInfoAddNotification(&d);

  d.fRelbufInfo = true;
  assert(!d.finfo_support_io_shared_queue());
  modelFrameInfoAddNotification(&d);
  assert(at<io_user_reference_t>(&subscriber, kNotifyAsyncReference) == 0x1001);
  assert(d.supported_frame_info(2, &count, &key, &flags) == kIOReturnSuccess && count == 6 && !flags);
  assert(!std::strcmp(key, "Requested_presentation"));
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 0x8000003fu) == kIOReturnSuccess);
  assert(d.set_frame_info_notification_state_gated(&subscriber, true) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 0x8000003fu && at<uint64_t>(&subscriber, kNotifyLastTime) == 0);
  at<uint32_t>(&request, kSwapInfoB) = 42;
  d.fFrameInfoPending = {7, 200, 220, 400000};  // shown at 60 Hz: the next frame is due 400000 ticks later
  d.completeDisplaySwap_gated(&request);
  assert((d.completed == kIOReturnSuccess && relbufCalls == 1 && relbufPacket == std::vector<uint64_t>{7, 220, 220}));
  assert((frameInfoPacket == std::vector<uint64_t>{0x8000003f, 7, 200, 0, 0, 0, 0x23456789, 1, 42, 0, 0, 0, 400200, 0}));
  assert(d.notify_swap_done_gated(7, nullptr, nullptr, 0) == kIOReturnNotReady);
  assert(relbufCalls == 1);
  at<uint32_t>(&request, kSwapID) = 8;
  frameInfoPacket.clear();
  d.completeDisplaySwap_gated(&request);  // an immediate retirement with no matching hardware latch
  assert((d.completed == kIOReturnNotReady && relbufCalls == 2 && relbufPacket == std::vector<uint64_t>{8, kReleaseTime, kReleaseTime}));
  assert(frameInfoPacket.empty());
  at<uint32_t>(&request, kSwapID) = 9;
  d.fFrameInfoPending = {9, 0, 320};  // type-3 send switch off
  d.completeDisplaySwap_gated(&request);
  assert((d.completed == kIOReturnNotReady && relbufCalls == 3 && relbufPacket == std::vector<uint64_t>{9, 320, 320}));
  assert(frameInfoPacket.empty());
  at<uint32_t>(&request, kSwapID) = 10;
  d.fFrameInfoPending = {10, 300, 320};
  at<uint32_t>(&request, kSwapDropReasons) = 1;
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnUnsupported && relbufCalls == 3);
  at<uint32_t>(&request, kSwapDropReasons) = 0;
  d.fFrameInfoPending = {0, 300, 320};
  at<uint32_t>(&request, kSwapID) = 0;
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnSuccess && relbufCalls == 3);
  assert(d.set_frame_info_notification_state_gated(&subscriber, false) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 0 && at<uint64_t>(&subscriber, kNotifyLastTime) == 0);
  assert(d.fFrameInfoStats.packets == 3 && d.fFrameInfoStats.noPort == 1 && d.fFrameInfoStats.sendErrors == 0);
  d.fFrameInfoMode = gopframeinfo::kOff;
  assert(!d.finfo_support_io_shared_queue());
  d.fExternal = true;
  assert(d.finfo_support_io_shared_queue());
  d.fFrameInfoMode = gopframeinfo::kContinuous;   // the USB-C display sends the same packets (W-511)
  assert(!d.finfo_support_io_shared_queue());
  at<uint64_t>(&subscriber, kNotifyLastTime) = 300;
  assert(d.set_frame_info_notification_state_gated(&subscriber, true) == kIOReturnSuccess && !at<uint64_t>(&subscriber, kNotifyLastTime));
  d.fFrameInfoMode = gopframeinfo::kOff;
}

void testCursorLayerPolicy()
{
  using namespace gopcompose;
  rejectJobDone = false;
  IOService nub;
  NativeGopDisplay panel;
  panel.status = kIOReturnSuccess;
  panel.reportedHz = 120;
  assert(panel.start(&nub) && panel.registered);
  // The built-in flip path with the DMA4 cursor publishes one composed layer, a 32-bit number, once, before registration. Any more
  // is QuartzCore 27.3's supports-detaching bit: beside GPLite it then hands over a window's RGB picture as a plane that nothing
  // here shows (a black full-screen movie, W-560). The pointer's plane is GPLite's alone.
  assert(panel.maxLayers == 1 && panel.maxLayersBits == 32 && panel.fMaxLayers == 2 && panel.layerPublications == 1);
  assert(!panel.sclCursor && "the dedicated cursor layer does not implement QuartzCore's separate SCL connection");
  assert(panel.gplite && panel.gplitePublications == 1 && panel.gpliteRemovals == 0);
  assert(panel.yuvSupport && !panel.yuv420Unsupported && panel.yuvPackedUnsupported);
  assert(panel.yuvSupportPublications == 1 && panel.yuv420Publications == 1 && panel.yuvPackedPublications == 1);

  // Swap 1952 of 20261117-flash2242 under the two-layer contract: slot 0 cleared, the fullscreen '&BGA' desktop on slot 1,
  // '420v' video on slot 2. Without role mapping (the old fixed slots) layer 0 is off and the panel black; with it the
  // desktop stays layer 0 and the cursor slot stays empty.
  uint32_t desktop = 0xff224466, newDesktop = 0xff336699;
  int video = 0, glyph = 0, newGlyph = 0;
  const SwapLayers blackout{.mask = 0x7, .surface = {nullptr, &desktop, &video}, .dirty = {}};
  const SwapLayers composedVideo{.mask = 0x1, .surface = {&newDesktop}, .dirty = {}};
  const SlotKind blackoutKinds[kLayers] = {SlotKind::none,
                                           slotKind(1, kFormatBGRALossless, 3200, 2136, 3200, 2136),
                                           slotKind(2, '420v', 3200, 2136, 3200, 2136), SlotKind::none};
  assert(blackoutKinds[1] == SlotKind::base && blackoutKinds[2] == SlotKind::other);
  LayerChange change;
  for (bool mapped : {false, true}) {
    uint32_t previous = 0xff010203;
    Pipeline pipe;
    pipe.layers.surface[0] = &previous;
    LayerRoles roles;
    roles.kind[0] = SlotKind::base;
    const SwapLayers in = mapped ? roles.resolve(blackout, blackoutKinds) : blackout;
    const auto job = pipe.swapJob(in, true, 1, true, &change);
    assert(job.kind == Job::kFull);
    if (mapped)
      assert(change.base && !change.baseOff && job.base == &desktop && !job.overlay && pipe.layers.surface[2] == &video &&
             roles.baseSlot == 1 && !in.dirty.known);
    else
      assert(change.baseOff && !job.base && job.overlay == &desktop);
    const RowSource base{static_cast<const uint8_t *>(job.base), 4, 1, 1, kFormatBGRA};
    const RowSource overlay{static_cast<const uint8_t *>(job.overlay), 4, 1, 1, kFormatBGRALossless};
    const Overlay rectangle{.visible = job.overlay != nullptr, .glyph = {0, 0, 1, 1}};
    uint32_t pixel = 0, scratch[2] = {};
    composeRow(&pixel, scratch, 0, 0, 1, &base, &overlay, rectangle, overlayOnPanel(rectangle, 1, 1), {});
    assert(pixel == (mapped ? desktop : kBlack));
    if (!mapped) continue;
    // The desktop's next frame on slot 1, then the cursor back once slot 0 holds the desktop again.
    const SlotKind deskKinds[kLayers] = {SlotKind::none, SlotKind::base};
    auto next = pipe.swapJob(roles.resolve({.mask = 0x2, .surface = {nullptr, &newDesktop}, .dirty = {}}, deskKinds), true, 1, true, &change);
    assert(change.base && next.base == &newDesktop && !next.overlay && roles.baseSlot == 1);
    // A swap touching only the video slot changes nothing of layers 0 and 1.
    const SlotKind none[kLayers] = {};
    next = pipe.swapJob(roles.resolve({.mask = 0x4, .surface = {}, .dirty = {}}, none), true, 1, true, &change);
    assert(!change.base && !change.baseOff && !change.overlay && pipe.layers.surface[0] == &newDesktop);
    const SlotKind back[kLayers] = {SlotKind::base, SlotKind::cursor};
    next = pipe.swapJob(roles.resolve({.mask = 0x3, .surface = {&desktop, &glyph}, .x1 = 5, .y1 = 6, .dirty = {}}, back), true, 1,
                        true, &change);
    assert(change.base && change.overlay && next.base == &desktop && next.overlay == &glyph && next.x1 == 5 && roles.baseSlot == 0);
    // Slot 1 drops the stale desktop identity: the cursor role follows the new glyph, the desktop stays.
    assert(roles.kind[1] == SlotKind::cursor);
    // Clearing slot 0 while the only other surface is the cursor: layer 0 off, as with one layer.
    next = pipe.swapJob(roles.resolve({.mask = 0x1, .surface = {}, .dirty = {}}, none), true, 1, true, &change);
    assert(change.baseOff && !next.base && next.overlay == &glyph);
  }
  // The one-layer contract's own composed frame still replaces the desktop in place.
  {
    Pipeline pipe;
    pipe.layers.surface[0] = &desktop;
    const auto job = pipe.swapJob(composedVideo, true, 1, true, &change);
    assert(change.base && !change.baseOff && job.base == &newDesktop && !job.overlay && !change.other);
  }
  // Ordinary traffic is unchanged by the mapping: frames on slot 0, the cursor on slot 1, dirty regions kept.
  {
    LayerRoles roles;
    const SlotKind k[kLayers] = {SlotKind::base, SlotKind::cursor};
    SwapLayers frame{.mask = 0x3, .surface = {&desktop, &glyph}, .x1 = -3, .y1 = 4, .dirty = {}};
    frame.dirty.known = true;
    frame.dirty.rect = {1, 2, 3, 4};
    const auto out = roles.resolve(frame, k);
    assert((out.mask & 3) == 0x3 && out.surface[0] == &desktop && out.surface[1] == &glyph && out.x1 == -3 && out.y1 == 4 &&
           out.dirty.known && out.dirty.rect.x == 1 && out.dirty.rect.h == 4 && roles.baseSlot == 0);
    const SlotKind cursorOnly[kLayers] = {SlotKind::none, SlotKind::cursor};
    for (int i = 0; i < 100; ++i) {
      const auto move = roles.resolve({.mask = 0x2, .surface = {nullptr, &glyph}, .x1 = i, .y1 = -i, .dirty = {}}, cursorOnly);
      assert((move.mask & 3) == 0x2 && move.surface[1] == &glyph && move.x1 == i && move.y1 == -i);
    }
    const auto hide = roles.resolve({.mask = 0x2, .surface = {}, .dirty = {}}, cursorOnly);
    assert((hide.mask & 3) == 0x2 && !hide.surface[1]);
    // A small BGRA surface is the cursor in any slot; a panel-sized RGB one is a desktop; other formats are neither.
    assert(slotKind(1, kFormatBGRA, 128, 128, 3200, 2136) == SlotKind::cursor);
    assert(slotKind(1, kFormatBGRA, 3200, 2136, 3200, 2136) == SlotKind::base);
    assert(slotKind(3, kFormatBGRA, 64, 64, 3200, 2136) == SlotKind::cursor);
    assert(slotKind(0, '420v', 64, 64, 3200, 2136) == SlotKind::other);
  }

  Pipeline pipe;
  pipe.layers.surface[0] = &desktop;
  PanelState flipped{.flipped = true, .cursor = {}, .sinceFull = {}};
  for (auto swap : {SwapLayers{.mask = 0x2, .surface = {nullptr, &glyph}, .dirty = {}},
                    SwapLayers{.mask = 0x2, .surface = {nullptr, &glyph}, .x1 = -3, .y1 = 4, .dirty = {}},
                    SwapLayers{.mask = 0x2, .dirty = {}}}) {
    const auto job = pipe.swapJob(swap, true, 1, true, &change);
    assert(job.kind == Job::kCursor && !change.base && !change.baseOff && !change.released[0]);
    assert(job.base == &desktop && job.overlay == swap.surface[1]);
    if (job.overlay) assert(job.x1 == swap.x1 && job.y1 == swap.y1);
    assert(cursorWork(panel.gplite, flipped, job, change.overlay) == CursorWork::update);
  }
  const SwapLayers combined{.mask = 0x3, .surface = {&newDesktop, &newGlyph}, .dirty = {}};
  const auto job = pipe.swapJob(combined, true, 1, true, &change);
  assert(change.base && change.overlay && job.base == &newDesktop && job.overlay == &newGlyph);
  assert(cursorWork(panel.gplite, flipped, job, change.overlay) == CursorWork::frame);
  const auto next = pipe.swapJob(composedVideo, true, 1, true, &change);
  assert(change.base && !change.overlay && next.base == &newDesktop && next.overlay == &newGlyph);

  for (unsigned i = 0; i < 6; ++i) {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.fExternal = i == 0 || i == 1;
    d.fPhysical = i == 1;
    d.fCursorMode = i == 2 ? 0 : 1;
    cursorPlaneAvailable = i != 3;
    rejectJobDone = i == 4;
    assert(d.start(&nub) && d.registered);
    // Every display publishes one composed layer, a 32-bit 1, once. The ordinary built-in path (i == 5) and the USB-C display
    // (i == 1) have a pointer plane besides, which GPLite alone names.
    assert(!d.sclCursor && d.maxLayers == 1 && d.maxLayersBits == 32 && d.layerPublications == 1);
    // Only the USB-C display asks for the mirrored picture at its full size (W-593); on the others the key is absent.
    assert(d.fullFrame == (i == 1 ? 1 : 0) && d.fullFrameBits == (i == 1 ? 32u : 0u));
    assert(d.fMaxLayers == (i == 5 || i == 1 ? 2 : 1));
    // The dedicated cursor plane is published exactly where createDisplayAttributes chose one (i == 1, 4 and 5), and i == 4 (no
    // work-loop source: flip mode lost in start_hardware) took it back, both before registration.
    assert(d.gplite == (i == 5 || i == 1));
    assert(d.gplitePublications == (i >= 4 || i == 1 ? 1u : 0u));
    assert(d.gpliteRemovals == (i == 4 ? 1u : 0u));
  }
  rejectJobDone = false;
  cursorPlaneAvailable = true;
  NativeGopDisplay refusedCount;
  refusedCount.acceptLayerProperty = false;
  assert(!refusedCount.start(&nub) && !refusedCount.registered && !refusedCount.sclCursor);
  assert(refusedCount.gplitePublications == 0 && !refusedCount.gplite);
}

// IOMFBSupportsGPLite (QuartzCore 27.3's AppleDisplay constructor stores it into the byte its dedicated_cursor_plane slot
// returns; with it begin_cursor_update puts the cursor on the hardware branch, mode 5): published exactly with the
// pointer plane, once, before registration, never on a display without one, and taken back by the start that loses it.
void testGpliteFollowsLayers()
{
  cursorLimits = 0;
  IOService nub;
  NativeGopDisplay panel;
  panel.status = kIOReturnSuccess;
  panel.reportedHz = 120;
  assert(panel.start(&nub) && panel.registered && panel.connected);
  assert(lastColorSpace == 16 && !lastSRGB && lastMinScale == 4 && lastMaxScale == 4);   // the built-in panel's stay
  // start_hardware creates the hold's kick source and registers it on the work loop (GopDisplayHold.h, 2026-12-14).
  assert(panel.fSwapTimeline->hold.kick && panel.fSwapTimeline->hold.queue.registered);
  assert(cursorLimits == 2);
  assert(panel.fMaxLayers == 2 && panel.maxLayers == 1 && panel.gplite && panel.gplitePublications == 1 && panel.gpliteRemovals == 0);
  assert(!panel.sclCursor);
  // Every display that keeps one composed plane registers without the key: the rehearsal display, the USB-C display with the cursor off,
  // the cursor off, no DMA4 cursor plane, flip mode off, the firmware framebuffer, and the built-in panel on the 27.0.1 family layout.
  const char *why[] = {"external", "USB-C display, cursor off", "cursor off", "no cursor plane", "flip mode off", "firmware framebuffer"};
  for (unsigned i = 0; i < 6; ++i) {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.fExternal = i < 2;
    d.fPhysical = i == 1;
    d.fCursorMode = i == 1 || i == 2 ? 0 : 1;
    cursorPlaneAvailable = i != 3;
    d.fFlipMode = i != 4;
    d.notReady = i == 5 ? 80 : 0;
    frameInfoArg = gopframeinfo::kContinuous;
    assert(d.start(&nub) && d.registered && why[i]);
    assert(bool(d.fSwapTimeline->dpHeadEvent) == d.fPhysical);
    // The USB-C display has the frame-info schema from its start, before anything is plugged in; the rehearsal display has no scanout (W-511).
    if (d.fExternal) assert(d.registeredFrameInfoMode == (d.fPhysical ? gopframeinfo::kContinuous : gopframeinfo::kOff));
    frameInfoArg = gopframeinfo::kOff;
    assert(d.fMaxLayers == 1 && d.maxLayers == 1 && d.fFirmwareMode == (i == 5));
    assert(!d.gplite && d.gplitePublications == 0 && d.gpliteRemovals == 0 && why[i]);
  }
  cursorPlaneAvailable = true;
  // No work-loop source for the deferred completions: flip mode is lost after the attributes, so the key is taken
  // back before registration. The layer count stays as published.
  rejectJobDone = true;
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    assert(d.start(&nub) && d.registered && d.connected);
    assert(d.fMaxLayers == 1 && d.maxLayers == 1 && d.layerPublications == 1 && !d.fFlipMode);
    assert(d.gplitePublications == 1 && d.gpliteRemovals == 1 && !d.gplite && "the fallback has no dedicated cursor plane");
  }
  rejectJobDone = false;
  // A refused key fails hardware start like a refused layer count: the display does not register with half of its contract.
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.acceptGpliteProperty = false;
    assert(!d.start(&nub) && !d.registered && !d.gplite && d.gplitePublications == 0 && d.maxLayers == 1);
  }
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.acceptLayerProperty = false;
    assert(!d.start(&nub) && !d.registered && d.gplitePublications == 0 && !d.gplite);
  }
  // The panel never registers without declining the ICC blocks.
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    assert(d.start(&nub) && d.registered && d.iccDeclined == 1);
  }
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.acceptIccProperty = false;
    assert(!d.start(&nub) && !d.registered);
  }
  // The layer count and the dedicated cursor plane are published before the YUV capability and client attachment.
  policyKeys.clear();
  {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    assert(d.start(&nub) && d.registered && d.connected);
  }
  assert((policyKeys == std::vector<std::string>{"IOMFBNumLayers", "IOMFBSupportsGPLite", "IOMFBYUVSupportKey"}));
}

#ifndef GOP_FIXTURE_NO_MAIN
// Physical DP head publication: the real supported-mode list (each timing element with its own raster/refresh and ID
// kFirstExternalTimingId + index), the true EDID native size for NativeFormat*, the chosen mode as initial ID, and any
// published mode ID accepted by set_digital_out_mode.
void testDpModePublication()
{
  NativeGopDisplay d;
  d.fExternal = true;
  d.fPhysical = true;
  d.fDpuModeHz = 0;
  d.fRefreshContract = false;
  d.fDpMode.generation = d.fDpGeneration = 7;
  d.fModeWorkLoop = d.getWorkLoop();
  d.fHardwareAttached = d.fPlugged = true;
  d.fVBL = Event::source();
  IOService port;
  d.fDpPort = &port;
  port.dpContext = &d;
  port.mode = [](void *context, pianodpd::Request &request) {
    auto &d = *static_cast<NativeGopDisplay *>(context);
    assert(d.fModeWorkLoop->inGate && d.pauses > d.resumes && request.action == pianodpd::Action::setMode);
    assert(request.generation == d.fDpMode.generation && request.generation == d.dpGeneration());
    ++d.dpModeCalls;
    if (d.dpModeStatus != kIOReturnSuccess) return d.dpModeStatus;
    const auto &table = d.fSwapTimeline->dpModes;
    const auto *selected = pianodpd::HeadModes{table.list, table.count}.find(request.timingId);
    assert(selected);
    request.head = d.fDpMode;
    ++request.head.generation;
    request.head.timingId = request.timingId;
    request.head.mode = selected->timing;
    return d.dpModeStatus;
  };
  d.fDpMode.sink.manufacturer = 0x4c2d;
  d.fDpMode.sink.product = 0x1234;
  d.fDpMode.sink.widthMm = 527;
  d.fDpMode.sink.heightMm = 296;
  d.fDpMode.sink.serial = 12345;
  d.fDpMode.mode = {{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16};
  constexpr unsigned hd = 20101, qhd = 614123, uhd = 212310;
  d.fDpMode.timingId = hd;
  d.fVideo.v_width = 1920;
  d.fVideo.v_height = 1080;
  auto &m = d.fSwapTimeline->dpModes;
  m.count = 3;
  m.nativeWidth = 3840;
  m.nativeHeight = 2160;
  m.nativeIndex = 0;
  m.list[0] = {d.fDpMode.mode, hd};
  m.list[1] = {{{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241500000, 60u << 16}, qhd};
  m.list[2] = {{{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 297000000, 30u << 16}, uhd};
  elements.clear();
  lastNativeWidth = lastNativeHeight = 0;
  lastAspect = 0;
  assert(d.createDisplayAttributes());
  assert(d.iccDeclined == 1);
  assert(elements.size() == 3);
  assert(elements[0].width == 1920 && elements[0].height == 1080 && elements[0].hz == 60 &&
         elements[0].id == hd);
  assert(elements[1].width == 2560 && elements[1].height == 1440 && elements[1].hz == 60 &&
         elements[1].id == qhd);
  assert(elements[2].width == 3840 && elements[2].height == 2160 && elements[2].hz == 30 &&
         elements[2].id == uhd);
  assert(lastNativeWidth == 3840 && lastNativeHeight == 2160 && lastAspect == ((uint64_t(3840) << 16) / 2160));
  assert(d.timing == hd);
  // The output flips single-plane BGRA at its own size and has a cursor plane: BT.709, sRGB, no scaling, two layers.
  assert(lastColorSpace == 1 && lastSRGB && lastMinScale == 1 && lastMaxScale == 1 && d.fMaxLayers == 2);
  assert(d.maxLayers == 1 && d.fullFrame == 1 && d.fullFrameBits == 32);   // no scaling and no placing: WindowServer sends the whole frame
  assert(d.pointerSees(1920, 1080));
  const unsigned notices = d.powerNotices;
  assert(d.set_digital_out_mode(100, hd) == kIOReturnSuccess && !d.dpModeCalls && d.powerNotices == notices);
  assert(d.set_digital_out_mode(100, uhd) == kIOReturnSuccess);
  assert(d.pointerSees(3840, 2160) && d.powerNotices == notices + 1);   // else the pointer ends at 1920 x 1080 (W-658)
  assert(d.current() == uhd);   // its own mode, not the panel's
  assert(d.fDpMode.timingId == uhd && d.timing == uhd && d.width == 3840 && d.height == 2160 && d.fRefreshHz == 30);
  assert(d.dpGeneration() == 8 && d.dpFramesCleared == 1 && d.fVideo.v_rowBytes == 3840 * 4);
  d.dpModeStatus = kIOReturnAborted;
  // A refused mode takes the display away, to be plugged in again (test_gop_external.py, refusedMode).
  assert(d.set_digital_out_mode(100, hd) == kIOReturnAborted && !d.dpGeneration() && !d.fPlugged && d.pauses == d.resumes);
  assert(d.fDpMode.timingId == uhd && d.fRefreshHz == 30 && d.current() == uhd);
  d.dpModeStatus = kIOReturnSuccess;
  d.fPlugged = true;
  d.fDpGeneration = 8;
  assert(d.set_digital_out_mode(100, hd) == kIOReturnSuccess && d.dpGeneration() == 9);
  assert(d.timing == hd && d.fRefreshHz == 60 && d.current() == hd);
  assert(d.set_digital_out_mode(100, hd + 1) == kIOReturnBadArgument);
  assert(d.set_digital_out_mode(101, hd) == kIOReturnBadArgument);
  // Training down compacts the list, while saved IDs retain their meanings.
  m.count = 1;
  elements.clear();
  assert(d.createDisplayAttributes() && elements.size() == 1 && elements[0].id == hd);
  assert(d.set_digital_out_mode(100, hd) == kIOReturnSuccess);
  assert(d.set_digital_out_mode(100, uhd) == kIOReturnBadArgument);
}

void testInternalDisplayOpen()
{
  for (const auto saved : gopmodes::kTimings) {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    d.fPairRequested = d.fDirectEnabled = d.nativeReady = true;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    assert(d.start(&nub) && d.registered && d.connected && d.fNativeModes);

    // AppleInternalDisplay::open runs before API power-on. It reads block 0x41,
    // the mode in force, then selector 0x17 receives the saved color/timing pair. Every valid saved timing must succeed without the 5 s
    // power wait that makes WindowServer abort.
    d.fPowerPublished = true;
    assert(d.fPanelPower.request(false));
    const auto iomfb = [&d](unsigned selector, uint64_t color, uint64_t timing) {
      assert(selector == 0x17);
      return d.set_digital_out_mode(unsigned(color), unsigned(timing));
    };
    assert(d.connected && d.timingCount == 4 && d.gplite && d.fDirectEnabled);
    assert(d.current() == 1000);
    assert(d.timing == 1000 && elements.front().id == 1000 && elements.front().hz == 120);
    const IOReturn opened = iomfb(0x17, 100, saved.id);
    if (opened != kIOReturnSuccess)
      std::fprintf(stderr, "Internal display open selector 0x17 [100 %u]: %#x after %u power wait(s)\n",
                   saved.id, unsigned(opened), d.fModeGate->powerWaits);
    assert(opened == kIOReturnSuccess);
    assert(d.fModeGate->powerWaits == 0 && d.calls == 1 && !d.pauses && !d.resumes);
    assert(!d.fPowerPublishedOn && !d.fPanelPower.canPresent());
    assert(d.current() == saved.id && d.deferred() == (saved.hz != 120));
    assert(d.timing == 1000 && d.fRefreshHz == 120);

    // Bad requests do not overwrite a valid deferred selection. A newer
    // selection wins, and selecting the active 120 Hz cancels the deferral.
    assert(iomfb(0x17, 101, saved.id) == kIOReturnBadArgument);
    assert(uint32_t(iomfb(0x17, 100, 1007)) == 0xe00002c7u);
    assert(d.current() == saved.id);
    if (saved.hz != 120) {
      const unsigned other = saved.id == 1002 ? 1001 : 1002;
      assert(iomfb(0x17, 100, other) == kIOReturnSuccess);
      assert(d.current() == other);
      assert(iomfb(0x17, 100, 1000) == kIOReturnSuccess);
      assert(d.current() == 1000 && !d.deferred());
      // 1004..1006 were 50, 48 and 30 Hz: a display store that still holds one selects 120 Hz.
      assert(iomfb(0x17, 100, saved.id) == kIOReturnSuccess && iomfb(0x17, 100, 1004) == kIOReturnSuccess);
      assert(d.current() == 1000 && !d.deferred());
      assert(iomfb(0x17, 100, saved.id) == kIOReturnSuccess);
      assert(d.current() == saved.id && d.calls == 1 && !d.fModeGate->powerWaits);
    }

    // This is the wake-completion step in jobDoneAction: PianoDpu verifies the
    // latest deferred rate before the published mode changes and the backlight
    // is allowed on. No request remains staged after the transaction.
    d.reportedHz = saved.hz;
    assert(d.fPanelPower.request(true));
    bool on = false;
    assert(d.fPanelPower.begin(on) && on);
    if (saved.hz == 90) {
      assert(d.fPanelPower.request(false));
      d.fPanelPower.finish(on);
      assert(!d.fPanelPower.wakeComplete && !d.fPanelPower.canPresent());
      assert(d.current() == 1003 && d.fRefreshHz == 120);
      assert(d.fPanelPower.begin(on) && !on);
      d.fPanelPower.finish(on);
      assert(d.fPanelPower.request(true) && d.fPanelPower.begin(on) && on);
    }
    d.fPanelPower.finish(on);
    assert(d.fPanelPower.canPresent());
    const IOReturn restored = d.getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) {
      return static_cast<NativeGopDisplay *>(owner)->restoreDynamicMode();
    }, &d);
    assert(restored == kIOReturnSuccess);
    d.fPowerPublishedOn = true;
    assert(d.current() == saved.id && !d.deferred());
    assert(d.timing == saved.id && d.fRefreshHz == saved.hz);
    unsigned restoredCalls = saved.hz == 120 ? 1 : 2;
    assert(d.calls == restoredCalls && d.pauses == restoredCalls - 1 && d.resumes == restoredCalls - 1);
    assert(!d.fModeGate->powerWaits);

    // Once API power is on, unchanged selections stay cheap and each real
    // change still executes and verifies the ordinary hardware transaction.
    for (const auto mode : gopmodes::kTimings) {
      const bool change = mode.hz != d.fRefreshHz;
      d.reportedHz = mode.hz;
      assert(iomfb(0x17, 100, mode.id) == kIOReturnSuccess);
      assert(d.timing == mode.id && d.fRefreshHz == mode.hz && !d.refusedHz);
      assert(d.calls == restoredCalls + unsigned(change));
      if (change) {
        assert(d.pauses == d.resumes);
        assert(d.pauses == restoredCalls);
      }
      assert(d.current() == mode.id && !d.fModeGate->powerWaits);
      if (change)
        ++restoredCalls;

      // Display off and on again (pmset displaysleepnow, 2026-12-31): WindowServer asks for the mode in force before the panel is lit and
      // keeps the one it is told. The panel comes back at that rate without a change of mode.
      assert(d.fPanelPower.request(false) && d.fPanelPower.begin(on) && !on);
      d.fPanelPower.finish(on);
      d.fPowerPublishedOn = false;
      assert(d.current() == mode.id);
      assert(iomfb(0x17, 100, d.current()) == kIOReturnSuccess);
      assert(d.fPanelPower.request(true) && d.current() == mode.id && d.fPanelPower.begin(on) && on);
      d.fPanelPower.finish(on);
      assert(d.getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) {
        return static_cast<NativeGopDisplay *>(owner)->restoreDynamicMode();
      }, &d) == kIOReturnSuccess);
      d.fPowerPublishedOn = true;
      assert(d.current() == mode.id && d.timing == mode.id && d.fRefreshHz == mode.hz && d.calls == restoredCalls);

      // A wake whose commands never went out (W-451) leaves the panel asleep and the display attached. WindowServer aborts on any error
      // here, so it is told the mode in force, and a request succeeds at once and waits for the panel.
      assert(d.fPanelPower.request(false) && d.fPanelPower.begin(on) && !on);
      d.fPanelPower.finish(on);
      d.fPowerPublishedOn = false;
      assert(d.fPanelPower.request(true) && d.fPanelPower.begin(on) && on);
      d.fPanelPower.finish(false, true);
      assert(!d.fPanelPower.canPresent() && !d.fPanelPower.wakeComplete && !d.fPanelPower.offline);
      const unsigned wanted = mode.id == 1000 ? 1002 : 1000;
      assert(d.current() == mode.id && iomfb(0x17, 100, d.current()) == kIOReturnSuccess);
      assert(iomfb(0x17, 100, wanted) == kIOReturnSuccess && d.current() == wanted && d.timing == mode.id);
      assert(iomfb(0x17, 100, mode.id) == kIOReturnSuccess && d.current() == mode.id);
      assert(d.calls == restoredCalls && !d.fModeGate->powerWaits && d.online);
      assert(d.fPanelPower.request(false) && d.fPanelPower.begin(on) && !on);
      d.fPanelPower.finish(on);
      assert(d.fPanelPower.request(true) && d.fPanelPower.begin(on) && on);
      d.fPanelPower.finish(on);
      assert(d.fPanelPower.canPresent() && d.fPanelPower.wakeComplete);
      d.fPowerPublishedOn = true;
    }
    assert(d.calls == restoredCalls && d.pauses == restoredCalls - 1 && d.resumes == restoredCalls - 1);
    d.fModeClosing = true;
    assert(iomfb(0x17, 100, 1000) == kIOReturnOffline);
    d.fModeClosing = false;
    d.inactive = true;
    assert(iomfb(0x17, 100, 1000) == kIOReturnOffline);
    d.inactive = false;
    d.online = false;
    assert(iomfb(0x17, 100, 1000) == kIOReturnOffline && d.calls == restoredCalls && !d.current());
  }

  // A refused rate leaves the old one on the panel. QuartzCore aborts WindowServer on any error for the built-in display, so the answer
  // is success, nothing is staged for later, and the refused rate is published until a request is taken.
  NativeGopDisplay d;
  d.fPairRequested = d.fDirectEnabled = d.nativeReady = true;
  d.fDynamicRefresh = d.fNativeModes = true;
  d.fPowerPublished = d.fPowerPublishedOn = true;
  assert((d.fModeIDs = OSArray::withCapacity(gopmodes::kMaxTimings)) != nullptr);
  for (unsigned i = 0; i < gopmodes::kMaxTimings; ++i)
    assert(d.fModeIDs->setObject(static_cast<OSObject *>(nullptr)));
  d.fModeGate = Event::commandGate(&d);
  for (int status : {kIOReturnBusy, kIOReturnNotReady}) {
    d.status = status;
    assert(d.set_digital_out_mode(100, 1002) == kIOReturnSuccess && d.refusedHz == 144);
    assert(d.fRefreshHz == 120 && d.current() == 1000 && d.online);
  }
  d.status = kIOReturnAborted;
  d.reportedHz = 120;
  assert(d.set_digital_out_mode(100, 1002) == kIOReturnSuccess && d.refusedHz == 144);
  assert(d.fRefreshHz == 120 && d.current() == 1000 && d.online);
  // A deferred choice refused at wake is published the same way, and the display still comes on.
  d.fChosenMode = 3;
  assert(d.getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) {
    return static_cast<NativeGopDisplay *>(owner)->restoreDynamicMode();
  }, &d) == kIOReturnSuccess);
  assert(d.refusedHz == 90 && d.fRefreshHz == 120 && d.current() == 1000 && d.online);
  // A change and its way back that both failed their check: the old rate stays selected and the panel's wake is asked for, once.
  d.status = kIOReturnNotReady;
  d.held = d.fVblankArmed = true;
  assert(d.set_digital_out_mode(100, 1002) == kIOReturnSuccess && d.refusedHz == 144);
  assert(d.fRefreshHz == 120 && d.current() == 1000 && d.online && d.holds == 1 && !d.fVblankArmed);
  d.held = false;
  assert(d.set_digital_out_mode(100, 1002) == kIOReturnSuccess && d.holds == 1);
  d.status = kIOReturnAborted;
  // The words the framework reads need the whole block.
  unsigned char block[gopmodes::kOutModeSize];
  assert(d.get_block(nullptr, 0x41, 0, nullptr, 0, block, sizeof block - 1) == kIOReturnBadArgument);
  assert(d.get_block(nullptr, 0x41, 0, nullptr, 0, nullptr, sizeof block) == kIOReturnBadArgument);
  // An unverified scanout is no rollback: it stays an error.
  d.reportedHz = 0;
  assert(d.set_digital_out_mode(100, 1002) == kIOReturnOffline);
}

int main()
{
  for (unsigned i = 0; i < 6; ++i) {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    slept = 0;
    if (i == 1) {
      d.status = kIOReturnSuccess;
      d.reportedHz = 60;
    }
    if (i == 2) {
      d.status = kIOReturnSuccess;
      d.reportedHz = 120;
      d.notReady = 2;
    }
    if (i == 3)
      d.notReady = 80;
    if (i == 4) {
      d.status = kIOReturnAborted;
      d.reportedHz = 120;
    }
    if (i == 5)
      d.status = kIOReturnSuccess; // malformed DPU reply with no rate
    assert(d.start(&nub));
    const unsigned hz = i == 2 || i == 4 ? 120 : 60;
    assert(d.registered && d.connected && d.width == 3200 && d.height == 2136);
    assert(d.timing == kTimingID && d.timingCount == 1 && elements.size() == 1);
    assert(elements.front().width == 3200 && elements.front().height == 2136 && elements.front().hz == hz);
    assert(d.fRefreshHz == hz && d.fFirmwareMode == (i == 0 || i == 3 || i == 5));
    if (d.fFirmwareMode)
      assert(!d.fFlipMode && !d.fVblankArg && !d.fRefreshContract);
    assert(d.calls == (i == 2 ? 3u : i == 3 ? 80u : 1u) && !nub.rematches);
  }
  for (bool recover : {false, true}) {
    IOService nub;
    NativeGopDisplay first, second;
    gRetriedPanel = 0;
    first.status = kIOReturnOffline;
    slept = 0;
    assert(!first.start(&nub) && !first.connected && first.cleanups == 2);
    assert(nub.rematches == 1 && gRetriedPanel == nub.getRegistryEntryID() && slept == 250);
    second.status = recover ? kIOReturnUnsupported : kIOReturnOffline;
    assert(second.start(&nub) == recover && second.connected == recover && second.registered == recover);
    assert(nub.rematches == 1 && (gRetriedPanel == 0) == recover && slept == 250);
  }
  assert(gInitialMode.firmware == 4 && gInitialMode.fallback == 2 && gInitialMode.verified == 1);
  assert(gInitialMode.retries == 2 && gInitialMode.failed == 1);
  for (bool earlyContract : {false, true}) {
    for (unsigned verifiedHz : {60u, 120u}) {
      IOService nub;
      NativeGopDisplay d;
      d.fRefreshContract = earlyContract;
      d.fRefreshHz = earlyContract ? 120 : 60;
      d.status = kIOReturnSuccess;
      d.reportedHz = verifiedHz;
      frameInfoArg = gopframeinfo::kContinuous;
      assert(d.start(&nub) && d.registered);
      assert(d.registeredFrameInfoMode == (verifiedHz == 120 ? frameInfoArg : gopframeinfo::kOff));
    }
  }
  for (unsigned i = 0; i < 9; ++i) {
    IOService nub;
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = i == 3 ? 60 : 120;
    relbufInfoArg = i == 0 ? 0 : i == 2 ? 2 : 1;
    frameInfoArg = i == 4 ? gopframeinfo::kOff : gopframeinfo::kContinuous;
    d.fDirectEnabled = i == 5;
    d.acceptRelbufProperty = i != 6;
    d.fExternal = i == 7;
    rejectJobDone = i == 8;
    assert(d.start(&nub) && d.registered);
    // A lease-capable display can also present ordinary flips and advertise their release callbacks.
    assert(d.relbufProperty == (i == 1 || i == 3 || i == 4 || i == 5) && d.fRelbufInfo == d.relbufProperty);
  }
  for (bool builtin : {false, true}) {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    d.fBuiltin = builtin;
    d.fPairRequested = true;
    d.fDirectEnabled = builtin;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    frameInfoArg = gopframeinfo::kContinuous;
    assert(d.start(&nub) && d.registered && d.connected);
    assert(d.hardwarePreflights == 1);
    assert(d.fDynamicRefresh == builtin && d.timingCount == (builtin ? 2 : 1));
    assert(d.fRefreshHz == 120);
    assert(d.registeredFrameInfoMode == (builtin ? gopframeinfo::kContinuous : gopframeinfo::kOff));
    if (builtin) assert(elements.size() == 2 && elements.back().hz == 60);
  }
  {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    d.fPairRequested = d.fDirectEnabled = d.nativeReady = true;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    lastVendor = lastProduct = 0;
    assert(d.start(&nub) && d.registered && d.connected);
    assert(d.fNativeModes && d.timingCount == 4 && elements.size() == 4 && d.fRefreshHz == 120);
    assert(d.panelPublications == 1 && lastVendor == 0x61a9 && lastProduct == 0x8750);
    assert(lastNativeWidth == 3200 && lastNativeHeight == 2136 && lastAspect == ((uint64_t(3200) << 16) / 2136));
    assert(elements[0].hz == 120 && elements[0].id == 1000 && elements[0].hfp == 234);
    assert(elements[1].hz == 60 && elements[1].id == 1001 && elements[1].hfp == 234);
    assert(elements[2].hz == 144 && elements[2].id == 1002 && elements[2].hfp == 42);
    assert(elements[3].hz == 90 && elements[3].id == 1003 && elements[3].hfp == 618);
    for (const auto &element : elements)
      assert(element.width == 3200 && element.height == 2136);
  }
  testFrameInfoNotifications();
  for (bool enabled : {false, true}) {
    for (bool settled : {false, true}) {
      NativeGopDisplay d;
      d.fDirectEnabled = enabled;
      d.fHardwareAttached = true;
      d.fPipe.serial = 7;
      d.canRetire = settled;
      assert(d.last_client_close() == kIOReturnSuccess && d.clientCloses == 1);
      assert(d.fDirectClosedThrough == (enabled ? 7u : 0u));
      assert(d.pauses == unsigned(enabled) && d.resumes == unsigned(enabled && settled));
    }
  }
  testCursorLayerPolicy();
  testGpliteFollowsLayers();
  testDpModePublication();
  testInternalDisplayOpen();
  std::puts("NativeGopDisplay: 22 startup paths, release-buffer/selector 74 retirement, four display closes and cursor layer policy passed");
  std::puts("NativeGopDisplay: internal open 0x41 then 0x17 [100 1000..1003] before API power-on, deferred wake commits, real mode changes, refused rates kept off WindowServer and offline guards passed");
}
#endif
