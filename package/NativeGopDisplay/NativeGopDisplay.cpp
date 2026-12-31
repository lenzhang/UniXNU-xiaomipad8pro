// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay: macOS 27's display on piano's panel without a display controller driver. An IOMobileFramebufferLegacy
// (IOMobileGraphicsFamily) whose scanout is the linear BGRA framebuffer the firmware left running: ABL's splash region, which
// UEFI's SimpleFbDxe exposes as the GOP and DarwinBoot hands to XNU as the boot console (boot_args Video, PE_state.video). The DPU
// pipeline ABL started keeps scanning that memory at the panel's refresh; this driver only writes it. No display register is touched.
//
// The CPU copy of each swap's main IOSurface into the boot framebuffer, with the family hooks AppleParavirtDisplay (vma2) overrides
// (provenance: UPSTREAM). There is no virtio-gpu scanout and no wait for a virtual GPU's 3D work; the defaults are the panel's.
//
// Since 2026-11-12 the copy is a composition (GopCompose.h, host-tested; docs/drivers/native-gop-display.md §5a): layer 0 (the frame)
// with layer 1 (WindowServer's cursor, straight-alpha 'BGRA') blended over it at the layer's origin, and a cursor-only swap redraws only
// the cursor's old and new rectangles. A swap that takes a surface off the screen while the copy thread still reads it completes only
// once that read is done (the family hands the surface back to WindowServer at the completion, and WindowServer draws into it at once:
// the flicker and white bands of 2026-11-11). DMA4 shares the desktop flush when both layers change.
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) counts the DisplayPortCount of the AppleParavirtGPU
// services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for that many framebuffers. The native ADT has
// such a node (tooling/adt/make-piano-adt.py, configs/k27-gop-display.toml) and this kext provides the nub, AppleParavirtGPU (end of
// this file), so no other display kext is linked natively. probe() takes the nub only on a node marked native-gop-display (that
// opt-in ADT's own node), not with boot-arg native-gop-display=0, and not when an /arm-io/virtio-gpu exists (a virtual machine's
// ADT, where another display driver owns the nub); the refusal strings below still name the VM-era display kext of that case. One
// display is published either way, unless PianoDp's D6 probe is armed (piano-dp=1 with piano-dp-fake=S or piano-dp-fake-boot=1,
// package/PianoDp/DpFake.h, docs/drivers/displayport.md D6): then the nub reports two display ports and a second instance of this
// class, matched by the personality NativeGopDisplayExternal, is a test display backed by a RAM surface, disconnected until its plug
// schedule connects it, that touches no hardware. Without those arguments its probe refuses silently and nothing of it runs.
//
// Every step logs "NativeGopDisplay: ..." (IOLog), so the pstore console mailbox of a headless boot tells how far it got; the second
// display's lines say "NativeGopDisplay-ext: ...".
#include "../include/PianoDriverDefaults.h"
#include "IOMobileFramebufferABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/device_tree.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "../PianoDpu/PianoDpuFlipClient.h"   // the zero-copy flip's request
#include "../PianoDpu/DpuModes.h"
#include <PianoRam.h>
#include "../PianoDp/DpFake.h"                 // D6: the second, RAM-backed test display (piano-dp-fake)
#include "../PianoA830/adreno830/NativeAdrenoABI.h"             // NativeAdrenoAbiFenceDiscarded
#include "../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"   // the per-surface GPU fence: the provider's reply and the pick (tests/gop_surface_fence_host.cpp)
#include "GopCompose.h"                        // the composition and the swap pipeline (portable, tests/gop_host.cpp)
#include "GopBootCover.h"
#include "GopInFlight.h"
#include "GopFrameTrace.h"                     // what was shown, and the frame timeline (machdep.piano_trace_display_on, off by default)
#include "GopFlipTrace.h"                      // the flip trace: the last presents (portable, tests/gop_flip_trace_host.cpp)
#include "GopDesktopTiles.h"                   // whether the desktop is tiles, for both ends (tests/gop_direct_scanout_host.cpp)
#include "GopDirectScanout.h"
#include "GopDirectLeaseStats.h"
#include "SwapChainTimeline.h"
#include "../include/PianoTemporary.h"
#include "GopLayerRoles.h"                     // swap slots -> desktop/cursor roles under MaxNumLayers=2 (tests/gop_host.cpp)
#include "GopDpHead.h"
#include "../PianoDp/DpStream.h"
#include "GopFence.h"
#include "NativeGOPPresenter.h"
#include "GopSwapInfo.h"
#include "GopSwapAccounting.h"
#include "GopSwapTickets.h"
#include "GopFrameInfo.h"                      // frame info for CoreAnimation's heartbeat (native-gop-display-frame-info; tests/gop_frame_info_host.cpp)
#include "GopModes.h"
#include "GopPanelPower.h"
#include "PianoWakeFrameSync.h"
#include "../PianoBacklight/PianoBacklightClient.h"
#include "../PianoTouch/PianoTouchClient.h"
#include "GopScale.h"                          // a desktop the DPU's scaler does not take (tests/test_gop_scaled_desktop.py)
#include "GopRefresh.h"                        // the fixed refresh contract (native-gop-display-120=1; tests/gop_host.cpp)
#include "GopTimedPresent.h"
#include "GopColorLog.h"                       // the Night Shift observer (native-gop-display-color-log=1; tests/gop_host.cpp)
#include "GopColorBlock.h"                     // ColorSync's ICC block transport (piano-dpu-pcc; tests/gop_color_block_host.cpp)
#include "GopShot.h"
#include "GopVideoPixels.h"
#include "GopShotDiagnostics.h"
#include "GopSubmitDiagnostics.h"
#include "CopyRows.h"
#include "../include/PianoGpuFrame.h"
#include "../include/PianoGpuQualificationDisplay.h"
#include "../include/PianoGpuAndroidPreset.h"    // piano-gpu-r3b: the Android-curve preset once the token leaves the boot line
#include "../include/PianoDarkIdle.h"            // piano-dark-idle: the owner of the display-off mode (the panel's instance)

extern "C" void vc_progress_set(boolean_t enable, uint32_t vc_delay);   // osfmk/console/video_console.h
// The preset's boot-argument getter (the preset's cookie is unused; the line is read directly).
static bool gpuPresetBootArg(void *, const char *name, uint32_t *value) {
    return PE_parse_boot_argn(name, value, sizeof *value);
}
static void qualificationDisplay(const PianoGpuQualificationDisplay *evidence) {
    uint32_t enabled=0, gpuLevel=pianoboot::kDefaultGpuLevel;
    PE_parse_boot_argn("piano-gpu",&gpuLevel,sizeof gpuLevel);
    if(!PE_parse_boot_argn("piano-gpu-r3b",&enabled,sizeof enabled))
        enabled=pianogpu::presetArg(gpuPresetBootArg,nullptr,gpuLevel,"piano-gpu-r3b",0);   // the token left the line: the preset gives it
    if(enabled!=1)return;
    IOService *gpu=IOService::copyMatchingService(IOService::serviceMatching("PianoA830"));
    if(!gpu)return;
    gpu->callPlatformFunction("piano-gpu-qualification-display",false,const_cast<PianoGpuQualificationDisplay *>(evidence),nullptr,nullptr,nullptr);
    gpu->release();
}

using gopcompose::Job;
using gopcompose::Rect;

static uint64_t refreshAbsoluteTime(uint64_t ns);

extern "C" task_t kernel_task;

SYSCTL_DECL(_machdep);
static volatile uint32_t gCopyThreads = gopcopy::kMaxWorkers;
static struct sysctl_oid gCopyThreadsOid;
static bool gCopyThreadsRegistered = false;

static int nativeGopCopyThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value < 1)
        value = 1;
    if (value > static_cast<int>(gopcopy::kMaxWorkers))
        value = gopcopy::kMaxWorkers;
    __atomic_store_n(&gCopyThreads, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

static void registerNativeGopCopyThreadsSysctl()
{
    if (gCopyThreadsRegistered)
        return;
    bzero(&gCopyThreadsOid, sizeof gCopyThreadsOid);
    gCopyThreadsOid.oid_parent = &sysctl__machdep_children;
    gCopyThreadsOid.oid_number = OID_AUTO;
    gCopyThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gCopyThreadsOid.oid_name = "native_gop_display_copy_threads";
    gCopyThreadsOid.oid_handler = nativeGopCopyThreadsSysctl;
    gCopyThreadsOid.oid_fmt = "I";
    gCopyThreadsOid.oid_descr = "NativeGopDisplay parallel row-copy workers (1..6)";
    gCopyThreadsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = true;
}

static void unregisterNativeGopCopyThreadsSysctl()
{
    if (!gCopyThreadsRegistered)
        return;
    sysctl_unregister_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = false;
}

// Every line of an instance names it: "NativeGopDisplay: " (the panel), "NativeGopDisplay-ext: " (D6's second display).
#define GOPLOG(fmt, ...) IOLog("NativeGopDisplay%s: " fmt, logTag(), ##__VA_ARGS__)

// NATIVE_GOP_IOMFB_ABI (tooling/k27/build-native-gop-display.sh, from the collection the kernel collection is built from):
// 1 (the default), macOS 27.0.1's vma2 collection, the offsets below; 2, macOS 27.3's mac17j collection (the 27.3 line,
// docs/k273-line.md), whose IOMobileGraphicsFamily is built for a Mac: IOMobileFramebufferLegacy is 9120 bytes (7640 in vma2) and
// IOMFBSwapIORequest 4056 (3400), same vtables. Its offsets follow the #else: each is the one the family's own functions use where
// vma2's use the 27.0.1 offset, instruction for instruction (tooling/k273/diff-field-offsets.py over the 1105 functions of the same
// length in both, every offset unambiguous); the 27.0.1 offsets read from AppleParavirtDisplay's code alone keep their value where
// the family's code shows them unchanged (the swap's rectangles, dirty region, the notify request, the IOAVElement).
#ifndef NATIVE_GOP_IOMFB_ABI
#define NATIVE_GOP_IOMFB_ABI 1
#endif
#if NATIVE_GOP_IOMFB_ABI == 2
// IOMobileFramebufferLegacy (instance 0x23a0)
static constexpr size_t kCurrentSwap = 8192;
static constexpr size_t kSwapQueueFirst = 8200;
static constexpr size_t kVsyncClients = 0x2078;  // donor IOMFB ABI 2, same 0x23a0 layout
static constexpr size_t kSwapQueueLast = 8208;
static constexpr size_t kDisplayWidth = 8624;
static constexpr size_t kDisplayHeight = 8628;
static constexpr size_t kSystemPowerState = 8652;
static constexpr size_t kAPIPowerState = 8656;
static constexpr size_t kHardwarePowered = 8660;
// The family's own create_default_fb_surface() / get_displayed_surface() / getCurrentSurface_gated() fields: the IOSurfaceRoot
// pointer, the default surface, and the displayed-layer array layer 0 is read from before the first swap creates a request.
static constexpr size_t kIOMFBSurfaceRoot = 8448;
static constexpr size_t kIOMFBDefaultSurface = 8472;
static constexpr size_t kIOMFBDisplayedSurfaces = 7152;
static constexpr size_t kSwapInfoTime = 264;
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 1144;
static constexpr size_t kSwapID = 1140;
static constexpr size_t kSwapDropReasons = 1164;
static constexpr size_t kSwapInfoA = 1072;
static constexpr size_t kSwapSubmittedAt = 1080;  // swap_submit stores get_current_absolute_time() (continuous ticks) before queueing
static constexpr size_t kSwapInfoB = 1136;
static constexpr size_t kSwapMainSurface = 3336;
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 4040;
static constexpr size_t kSwapPrev = 4048;
// 2026-11-21 (BRIGHTNESS-SLIDER.md): the swap's brightness in the client's record (27.3 IOMobileFramebuffer kern_SwapSetBrightness
// 0x1b5ed92d8 stores 1 at ctx+0x3cc and the nits, a double, at ctx+0x3d6; the record starts at ctx+0x18, as SwapDirtyRegion's
// ctx+0x2f0/+0x344 are the family's rec+0x2d8/+0x32c): flag byte rec+0x3b4, packed double rec+0x3be (s_swap_submit reads rec+0x452).
static constexpr bool kRecBrightnessKnown = true;
static constexpr size_t kRecBrightnessSet = 0x3b4;
static constexpr size_t kRecBrightnessNits = 0x3be;
static constexpr size_t kNotifyAsyncReference = 24;
static constexpr size_t kNotifyMask = 120;
static constexpr size_t kNotifyLastTime = 128;
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#else
// macOS 27.0.1's (26A434, the k27 collection's) offsets, each read from AppleParavirtDisplay's code (provenance: UPSTREAM).
// IOMobileFramebufferLegacy (instance 0x1dd8)
static constexpr size_t kCurrentSwap = 6720;       // the swap being programmed
static constexpr size_t kSwapQueueFirst = 6728;    // TAILQ head of the pending swaps
static constexpr size_t kSwapQueueLast = 6736;     // its tqh_last
static constexpr size_t kDisplayWidth = 7152;      // display_width() / display_height()
static constexpr size_t kDisplayHeight = 7156;
static constexpr size_t kSystemPowerState = 7180;  // u32: setPowerState's state
static constexpr size_t kAPIPowerState = 7184;     // u32: setAPIPowerState's state
static constexpr size_t kHardwarePowered = 7188;   // u32: the display is powered (swap_wait fails kIOReturnOffline while it is 0)
// The 27.3 fields at 8448 / 8472 / 7152 moved by the Legacy layout's +1472 (k273-line.md: 6720 -> 8192 ...).
static constexpr size_t kIOMFBSurfaceRoot = 6976;
static constexpr size_t kIOMFBDefaultSurface = 7000;
static constexpr size_t kIOMFBDisplayedSurfaces = 5680;
static constexpr size_t kSwapInfoTime = 264;       // the swap info's time
// IOMobileFramebuffer (instance 144): set before power management in AppleParavirtDisplay's start_hardware block
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 984;         // bit 0: main surface, bit 1: cursor surface
static constexpr size_t kSwapID = 980;             // u32: the swap's ID
static constexpr size_t kSwapDropReasons = 1004;   // programmed when nothing but bit 3 is set, else dropped
static constexpr size_t kSwapInfoA = 912;          // swap info words 3 and 4
static constexpr size_t kSwapSubmittedAt = 920;   // as in k27.3, the family's own submission timestamp
static constexpr size_t kSwapInfoB = 976;
static constexpr size_t kSwapMainSurface = 2944;   // layer i's surface at + 8 * i
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
// Layer 1's origin on the panel, two unaligned s32 (added 2026-11-12, read the same way from AppleParavirtDisplay's code, in the
// k27 collection kc27.bin with the k27 tree's scripts/kc-disasm.py): AppleParavirtDisplay::program_hardware_gated(bool)
// (0xfffffe000869d4f8) tests bit 1 of +984, then loads ldur w2, [x8, #97] and ldur w3, [x8, #101] (+0x28, +0x2c) and calls
// program_hardware_cursor_gated(IOSurface *, int, int) with layer 1's surface (+2952) and the two words; that function adds the
// surface's hot spot (IOSurface::getImageOriginAndExtents, words 4 and 5, checked to lie inside the glyph rectangle of words 0-3) to
// them and hands the sums to program_hardware_cursor_position_gated(bool, unsigned short, unsigned short), the host cursor's hot spot
// position. So the words are where the surface's pixel (0, 0) goes on the panel. A null layer-1 surface there hides the cursor.
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
// The swap's dirty region (added 2026-11-12, read the same way from the family's own code in kc27.bin):
// IOMobileFramebufferLegacy::swap_submit(IOMFBSwapRec *, ...) copies 16 bytes of the client's record (+664) to the request's +417
// (str q0, [x9, #417]) and the low bit of rec +716 to +552; IOMobileFramebufferLegacy::getCurrentDirtyRegion_gated() (0xfffffe00094c8fec)
// returns current swap + 417 when +552 bit 0 is set. The 16 bytes are an IOMFBRect (x, y, width, height; GopCompose.h dirtyRegion).
// The layers' source and destination rectangles beside it: +17 + 16 i and +81 + 16 i (layer 1's destination is +97, the cursor's origin).
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 3384;          // TAILQ entry of the queue
static constexpr size_t kSwapPrev = 3392;
static constexpr bool kRecBrightnessKnown = false;   // the 27.0.1 record's layout was not read
static constexpr size_t kRecBrightnessSet = 0, kRecBrightnessNits = 0;
// IOMFBNotifyRequest
static constexpr size_t kNotifyAsyncReference = 24;   // OSAsyncReference64 of the user client
static constexpr size_t kNotifyMask = 120;            // which swap info words the client wants; bit 31: as 32-bit halves
static constexpr size_t kNotifyLastTime = 128;        // the time of the previous notification (word 1 is the delta)
// IOAVElement: the element ID and its score
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#endif

// IOMobileFramebufferLegacy::swap_signal_gated ORs each signalled layer here
// (kc27.bin +988 and kc273 +1148 in IOMFBSwapIORequest).
static constexpr size_t kSwapFenceReady = kSwapLayers + 4;

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
// 27.3 IOMobileFramebufferLegacy::setDisplayRefreshProperties() (0xfffffe000ac329d0, exported, called by no family code): it calls
// the virtual get_timing_attributes_gated and publishes the six words as the dictionary IOMFBDisplayRefresh (displayMinRefreshInterval,
// ...MachTime, displayMaxRefreshInterval, ...MachTime, displayRefreshStep, ...MachTime); true when published.
bool iomfbSetDisplayRefreshProperties(IOMobileFramebufferLegacy *) __asm("__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
#if NATIVE_GOP_IOMFB_ABI == 2
// NativeLegacyDisplay.cpp uses this 27.3 family callback with two absolute-clock latch stamps (GopFramebuffer, see NOTICE).
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
#endif
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");   // protected in IOUserClient.h
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
IOSurface *ioSurfaceRootCreateSurface(void *, task *, OSDictionary *)
    __asm("__ZN13IOSurfaceRoot13createSurfaceEP4taskP12OSDictionary");
IOReturn ioSurfaceCopyPortNameForSurfaceInTask(void *, task *, IOSurface *, uint32_t *)
    __asm("__ZN13IOSurfaceRoot28copyPortNameForSurfaceInTaskEP4taskP9IOSurfacePj");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfaceBytesPerElement(const IOSurface *) __asm("__ZNK9IOSurface18getBytesPerElementEv");
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
#if PIANO_GOP_IOSURFACE_ID
uint32_t ioSurfaceID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");   // the flip trace names a surface by its id
#else
// The target's IOSurface does not export getSurfaceID (build-native-gop-display.sh): a surface is named by its address' low word.
static inline uint32_t ioSurfaceID(const IOSurface *surface) { return uint32_t(reinterpret_cast<uintptr_t>(surface)); }
#endif
#if PIANO_GOP_IOSURFACE_LAYOUT
bool ioSurfaceIsTiled(IOSurface *) __asm("__ZN9IOSurface7isTiledEv");
uint32_t ioSurfaceCompressionType(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
uint64_t ioSurfaceAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");   // IOSurfaceGetAllocSize's number
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
OSObject *ioSurfaceCopyValue(const IOSurface *, const char *, uint32_t *) __asm("__ZNK9IOSurface9copyValueEPKcPj");
#endif
static gopdirect::Layout ioSurfaceLayout(IOSurface *surface, uint32_t planes)
{
#if PIANO_GOP_IOSURFACE_LAYOUT
    uint32_t compression = planes ? ioSurfaceCompressionType(surface, 0) : 0;
    if (planes == 2 && !compression)
        compression = ioSurfaceCompressionType(surface, 1);
    return gopdirect::storageLayout(ioSurfaceIsTiled(surface), compression);
#else
    return gopdirect::Layout::unknown;
#endif
}
static bool ioSurfaceLinear(IOSurface *surface, uint32_t planes)
{
    return ioSurfaceLayout(surface, planes) == gopdirect::Layout::linear;
}
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");

#if PIANO_GOP_IOSURFACE_LAYOUT
// The Direct plugin marks each surface it binds as UBWC5 tiles (SurfacePixels.h). Old pre-UBWC userland draws rows
// into the same lossless-tagged CA surface and leaves no marker.
static bool ioSurfaceUbwcInitialized(IOSurface *surface)
{
    uint32_t why = 0;
    OSObject *value = ioSurfaceCopyValue(surface, SurfaceUbwcValueKey, &why);
    if (value)
        value->release();
    return value != nullptr;
}
#endif

static gopdirect::Surface ioSurfacePackedRgb(IOSurface *surface, IOMemoryDescriptor *memory)
{
    gopdirect::Surface pixels;
    pixels.fourcc = ioSurfacePixelFormat(surface);
    pixels.planes = ioSurfacePlaneCount(surface);
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    if (width > UINT32_MAX || height > UINT32_MAX)
        return pixels;
    pixels.width = static_cast<uint32_t>(width);
    pixels.height = static_cast<uint32_t>(height);
    if (pixels.planes > 1)
        return pixels;
    uint64_t element;
    if (pixels.planes) {
        // An explicit plane describes the pixel storage, including any padding.
        // The allocation-wide pitch and offset need not describe that plane.
        if (ioSurfacePlaneWidth(surface, 0) < width || ioSurfacePlaneHeight(surface, 0) < height)
            return pixels;
        pixels.offset = ioSurfacePlaneOffset(surface, 0);
        pixels.rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        element = ioSurfacePlaneBytesPerElement(surface, 0);
    } else {
        pixels.offset = ioSurfaceBaseOffset(surface);
        pixels.rowBytes = ioSurfaceBytesPerRow(surface);
        element = ioSurfaceBytesPerElement(surface);
    }
    if (element <= UINT32_MAX)
        pixels.bytesPerElement = static_cast<uint32_t>(element);
    pixels.allocation = memory ? memory->getLength() : 0;
    pixels.layout = ioSurfaceLayout(surface, pixels.planes);
#if PIANO_GOP_IOSURFACE_LAYOUT
    if (pixels.planes == 1)
        gopdirect::placeLossless(pixels, ioSurfaceCompressionType(surface, 0), ioSurfaceAllocSize(surface),
                                 gopdirect::ubwcTiles(goptiles::desktop.active(), ioSurfaceCacheMode(surface),
                                                      ioSurfaceUbwcInitialized(surface)));
#endif
    pixels.layout = gopdirect::packedRgbLayout(pixels.layout, pixels);
    return pixels;
}

// A cursor surface's glyph rectangle (x, y, width, height) and hot spot (x, y) as six words, returned through x8: AppleParavirtDisplay
// zeroes 24 bytes and reads them so (program_hardware_cursor_gated +0xb8..+0x110). GopCompose.h's glyphRect checks them.
struct IOSurfaceOriginAndExtents {
    uint32_t words[6];
};
IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(IOSurface *) __asm("__ZN9IOSurface24getImageOriginAndExtentsEv");
// IOAVVideoTimingData: per axis (horizontal, vertical) 32 bytes of which total +4, active +8, sync width +12, back porch +16,
// front porch +20, sync rate +24, sync polarity +28, then the pixel clock at +68.
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

// Use the generated selector parameter types for the ID and cutoff.
template<class C, class A> A gopCancelArgument(IOReturn (C::*)(A));
using GopCancelID = decltype(gopCancelArgument(&IOMobileFramebufferLegacy::swap_cancel));
using GopCancelCutoff = decltype(gopCancelArgument(&IOMobileFramebufferLegacy::swap_cancel_all));

class NativeGopDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeGopDisplay)
public:
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn last_client_close() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_complete_gated() override;
    IOReturn swap_cancel(GopCancelID) override;
    IOReturn swap_cancel_all(GopCancelCutoff) override;
    IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool) override;
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *, IOMFBSwapCompletionState) override;
    bool swapActive_gated() const;
    void swapChanged_gated(uint32_t aborted = 0);
    void swapEdge_gated(uint64_t now);
    IOReturn waitForSwap_gated(uint32_t id, uint32_t options, uint64_t deadline);
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_start(unsigned int *, IOUserClient *) override;
    IOReturn waitForSwap(IOMobileFramebufferUserClient *, unsigned int swapID, unsigned int options, unsigned int timeout);
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn create_default_fb_surface() override;
    IOReturn get_displayed_surface(task *, unsigned int *, unsigned int) override;
    bool bootDisplayedSurface_gated(task *, unsigned int *, IOReturn *);
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_matrix(unsigned int, unsigned long long const (*)[3][3]) override;   // slot 309: Night Shift (GopColorLog.h)
    IOReturn setBrightnessCorrection(unsigned int) override;                            // slot 314: its brightness correction
    IOReturn set_block(task *, unsigned int, unsigned int, unsigned long long const *, unsigned int, unsigned char const *,
                       unsigned long) override;                                         // slot 332: ColorSync's ICC blocks (GopColorBlock.h)
    IOReturn get_block(task *, unsigned int, unsigned int, unsigned long long const *, unsigned int, unsigned char *,
                       unsigned long) const override;                                   // slot 333: their readback
    IOReturn get_block_size(task *, unsigned int, unsigned int *) override;             // slot 339: their size
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
#if NATIVE_GOP_IOMFB_ABI == 2
    bool finfo_support_io_shared_queue() override;
#endif
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    bool are_timings_enabled() const override;
    IOReturn do_power_state_change_gated() override;
    using IOMobileFramebufferLegacy::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;   // piano-dark-idle's block
    IOReturn get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) const override;

private:
    // The presentation rate exposed to macOS. fDpuModeHz tracks the verified boot scanout profile.
    uint32_t fRefreshHz;
    // native-gop-display-120=1 (default 0; GopRefresh.h, docs/drivers/native-gop-display.md "120 Hz"): the panel's own 120 Hz told
    // through every interface WindowServer reads: the timing element at fRefreshHz (120 unless native-gop-display-hz says otherwise),
    // get_timing_attributes_gated at one fRefreshHz period (the family's answers 1/60 s whatever the mode), IOMFBDisplayRefresh published
    // from it before the service registers, and the VBL tick on absolute deadlines. Off: the family's slot and the relative tick, as before.
    bool startOnce(IOService *provider);
    void releaseStartupOwners();
    void releaseDisplayResources();
    bool fHardwareAttached = false;
    bool fFirmwareMode = false;
    bool fRefreshContract = false;
    unsigned fDpuModeHz = 0;
    bool fPairRequested = false, fDynamicRefresh = false, fNativeModes = false;
    bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
    bool softwarePaced() const { return fDynamicRefresh && !fNativeModes && fBuiltin && fRefreshHz != fDpuModeHz; }
    bool fModeActive = false, fModeClosing = false;   // family gate
    uint8_t fPresentation = uint8_t(gopmodes::Presentation::online);
    OSArray *fModeIDs = nullptr, *fModeRefresh = nullptr;
    const OSSymbol *fModeIDKey = nullptr, *fModeRefreshKey = nullptr, *fDpuModeSymbol = nullptr;
    const OSSymbol *fDpuQuarantineSymbol = nullptr;
    IOCommandGate *fModeGate = nullptr;
    bool fModeGateAttached = false;
    IOWorkLoop *fModeWorkLoop = nullptr;  // retained through free, including selectors waking at stop
    IOReturn setPianoDpuMode(unsigned hz, unsigned &verifiedHz, pianodpu::modes::ModeCall *call = nullptr);
    bool prepareRefreshPair();
    IOReturn publishInitialMode();
    IOReturn setDynamicMode(unsigned index);
    IOReturn applyDynamicMode(unsigned index);
    IOReturn restoreDynamicMode();
    // The mode macOS chose last, or the one in force after a refused choice (kTimings' index; written on the family work loop). It is
    // ahead of fRefreshHz while the display is off: the wake completion brings the panel to it.
    unsigned fChosenMode = 0;
    uint32_t chosenTimingID() const;
    void commitDynamicMode(unsigned index);
    void disconnectMode(gopmodes::Presentation);
    void holdPanel();
    bool fPanelHeld = false;   // work loop: from holdPanel to the next completed wake
    void closeModes();
    gopmodes::Presentation presentationState() const
    {
        return gopmodes::Presentation(__atomic_load_n(&fPresentation, __ATOMIC_ACQUIRE));
    }
    bool presentationOnline() const { return presentationState() == gopmodes::Presentation::online; }
    mutable uint32_t fTimingAttributeCalls = 0;
    // The panel's physical size (ADT panel-width-mm / panel-height-mm, boot-arg native-gop-display-mm=WIDTHxHEIGHT; default piano's
    // 239x163 mm, about 340 dpi at 3200x2136). macOS offers its HiDPI ("looks like" half the pixels) modes by the density these give.
    uint32_t fWidthMM, fHeightMM;
    static constexpr uint32_t kColorID = gopmodes::kColorID, kTimingID = gopmodes::kTimingID;

    bool readFramebuffer();
    bool clean_queue_gated();
    void program_hardware_gated(bool cursorPositionOnly);
    struct FrameStats;
    void sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width, uint64_t height,
                   FrameStats &stats, bool thumb);
    void logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    struct BandWork;
    struct BandWorker;
    static void copyBandThreadMain(void *, wait_result_t);
    void composeBands(BandWorker &);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *, bool *cached);
    void releaseSurfaceMaps();
    void stopCopies();
    // The composition (GopCompose.h): the jobs the swaps and the refresh ticks hand the copy thread, what it draws.
    struct Mapped {                   // a surface opened for one job
        IOMemoryDescriptor *memory;   // prepared while its map is kept (SurfaceMap)
        bool cached;
    };
    bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
    bool __attribute__((noinline)) openDecoded(IOSurface *, IOMemoryDescriptor *, gopcompose::RowSource *, Mapped *);
    void dropDecoded();
    bool coverBootSwap(const Job &, IOSurface *, bool covered);
    bool copyBootFramebufferToSurface(IOSurface *);
    IOSurface *createBootSurface();
    IOSurface *createBgraSurface(uint64_t width, uint64_t height, uint64_t rowBytes);
    bool scaleCursor(PianoDpuCursorRequest &, IOSurface *, const gopcompose::Overlay &, bool positionOnly);
    bool captureBootDisplayedSurface(IOReturn, const char *, unsigned, bool *);
    void armBootDisplayedLayer(IOSurface *);
    void retireBootDisplayedSurface();
    static int copyBootArtwork(void *, const OSObject *, IOMemoryMap *, uint64_t offset, uint32_t stride);
    static int decodeBootArtwork(void *, OSObject *, OSObject *, const PianoDpuCompressed &);
    int saveBootArtwork(IOMemoryMap *, uint64_t offset, uint32_t stride);
    int saveStretched(IOMemoryMap *, uint64_t offset, uint32_t stride, pianodpu::overlay::BaseSize);
    bool ensureBuffers();
    struct ScaledCopy {
        pianodpu::overlay::BaseSize size;
        uint32_t stride;
        uint8_t *pixels;
    };
    enum class ScaledResult { fallback, shown, retry };
    ScaledResult runScaledJob(const Job &);
    uint32_t callScaler(pianodpu::overlay::BaseSize, uint32_t stride, uintptr_t kind);
    bool __attribute__((noinline)) restoreScaled();
    bool watchPresentation();
    static void scalerEvent(OSObject *, IOInterruptEventSource *, int);
    IOReturn scaleRecovery(PianoDpuScaleRecovery);
    bool runNativeRecovery(const Job &, bool retired);
    void markScaleTerminal();
    void finishScaleQuarantine();
    __attribute__((noinline)) bool finishDraw(const Job &, bool *, bool *, IOSurface *, IOSurface *,
        const gopcompose::Overlay &, const Rect &, bool, uint64_t);
    __attribute__((noinline)) void prepareProgrammed(IOMFBSwapIORequest *, uint8_t, bool, bool cursorPositionOnly);
    // The GPU's clock follows the frames of one display (GopRefresh.h setsGpuClock), whose GPU work PianoA830 measures (PianoGpuFrame.h).
    static inline NativeGopDisplay *sDisplays[2];   // the panel, the external one
    uint32_t litHz() const;
    PianoGpuFrame beginFrame();
    void endFrame(PianoGpuFrame &frame, uint32_t fence);
    __attribute__((noinline)) bool drawJob(const Job &, bool covered, bool *flipped, bool *shown);
    __attribute__((noinline)) bool flipOnceWhole(const Job &, IOSurface *base, PianoDpuFlipRequest &);
    __attribute__((noinline)) void admitProgrammed(IOMFBSwapIORequest *, const gopcompose::LayerChange &);
    __attribute__((noinline)) bool copyStats(const gopcompose::Plan &, uint64_t began,
                                            uint64_t width, uint64_t height, bool haveBase, bool first, bool thumb, bool refresh);
    void noteJobFence(const Job &, bool covered);
    bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
    gopgpu::Frame gpuCopySource(IOSurface *);
    bool overlayOf(IOSurface *, int32_t x, int32_t y, gopcompose::Overlay *, const gopcompose::CursorGeometry & = {});
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &,
                 const Rect &onPanel, bool *complete = nullptr, const ScaledCopy *scaled = nullptr, bool recovering = false,
                 bool *frameCopied = nullptr, bool leasedShadow = false, bool deferPublish = false);
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow);
    void queueRefresh(const Job &, bool nativeRecovery = false);
    static void retainJob(const Job &);
    static void releaseJob(const Job &);
    void noteLayers(const gopcompose::SwapLayers &, uint32_t swapID);
    static void jobDoneAction(OSObject *, IOInterruptEventSource *, int);
    static void holdKickAction(OSObject *, IOInterruptEventSource *, int);
    bool cursorHoldIndependent(IOMFBSwapIORequest *swap);
    IOMFBSwapIORequest *unlinkQueuedSwap_gated(IOMFBSwapIORequest *swap);
    bool completeInFlight();
    void discardInFlight();
    void finishRequest(IOMFBSwapIORequest *, bool shown);
    void noteIdleSwap(bool cursorOnly);
    void noteDpuActivity();
    struct SwapDrain {
        uint64_t pacedWake = 0;
        bool waitingForTime = false, waitingForHold = false;
    };
    SwapDrain drainSwaps_gated(uint64_t pacedPeriod);
    gophold::Verdict holdDefers(IOMFBSwapIORequest *swap);   // expired: the swap was dropped
    void dropHeldSwap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *);
    void dropFailedSwaps_gated(const gophold::Failure &);
    bool createDisplayAttributes();
    bool publishLayerLimit(unsigned count);
    void drawBars();
    static void vblFired(OSObject *, IOTimerEventSource *);
    // K11 #6 (audit #37/#38): the DPU's vsync (PianoDpu's SPI 83 line) as the tick source instead of the software vblank
    // timer, where its interrupt is live. The provider-less source is triggered by PianoDpu's handler per armed INTF
    // vsync (PianoDpuVblank, PianoDpuFlipClient.h): the panel's instance arms INTF1's bit (its tick), the DP head's
    // INTF0's (its head poll). fVBL stays as the bounded leash (2.5 frames while a tick is due; the DP head 250 ms):
    // three leash fires without a vsync in between send this instance back to the pure timer for the boot
    // (native-gop-display-vblank-irq=0 never arms it).
    void vblankTick(bool fromIrq);
    static void vblankIrqFired(OSObject *, IOInterruptEventSource *, int);
    bool vblankArm(bool arm, bool keepPeriod = false);
    bool vblankReady() const
    {
        return fVblankArg && !fVblankDead && fVblankIrq && !(fExternal && !fPhysical) && !softwarePaced();
    }
    bool cursorVblankEligible() const;
    void observeVblankStamp_gated();
    IOInterruptEventSource *fVblankIrq = nullptr;
    IOService *fDpuVblank = nullptr;
    const OSSymbol *fDpuVblankSymbol = nullptr;
    uint32_t fVblankArg = 1;
    bool fVblankDead = false;      // this instance's miss guard retired the client: the timers from then on
    bool fVblankArmed = false;     // the client is armed at PianoDpu
    uint32_t fVblankMisses = 0;    // leash fires without a vsync in between
    uint64_t fVblankIrqTicks = 0;
    gopmodes::PresentationPace fPresentationPace;   // family work loop
    bool fTimedPresent = false, fTimedEstimate = false;
    bool timedVblankEligible() const;
    uint64_t fTimedVblankStamp = 0;   // optional ISR output, read atomically on the work loop
    uint64_t fTimedPeriod = 0, fTimedHorizon = 0;
    goptimed::VblankPhase fTimedPhase;
    uint64_t fTimedEvaluated = 0, fTimedDeferred = 0, fTimedEscapes = 0, fTimedEstimates = 0;
    bool deferTimedPresent(IOMFBSwapIORequest *);

    struct SwapInfo {   // IOMobileFramebufferLegacy::SwapInfoBlob as AppleParavirtDisplay fills it (48 bytes)
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 6;

    PE_Video fVideo;
    uint64_t fVideoPhys;
    IOMemoryMap *fScanoutMap;
    uint8_t *fScanout;
    bool fShotEnabled, fShotRegistered, fShotDiagnostics;
    bool fGpuScanoutGeometry = false;
    bool fGpuPresenterActive = false;
    gopshot::CaptureState fCapture;   // fCopyLock
    gopshot::BusyCounts fShotBusy;
    struct sysctl_oid fShotOid;
    void registerShot();
    static int shotSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int shotDecode(void *, OSObject *, OSObject *, const PianoDpuCompressed &);
    static int shotRead(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t);
    int shotCheckLocked(uint64_t epoch) const;
    gopcompose::Tables *fTables;   // the 'RGhA' and 'b3a8' conversions, made with the row buffers
    uint8_t *fRow;            // one source row ('RGhA': 8 bytes a pixel)
    uint32_t *fLine;          // one composed row, written to the scanout at once (it is write-combined)
    uint32_t *fOverlayRow;    // the cursor's part of a row
    uint64_t fRowBytes;
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
    uint64_t fFrames;
    // Each new combination of layers, and each new kind of layer (its index, size and format, or off), logged once.
    struct LayerKind {
        uint32_t layer, width, height, format;
        bool off;
    };
    static constexpr unsigned kLayerKinds = 32;
    LayerKind fKinds[kLayerKinds];
    unsigned fKindCount;
    uint32_t fMasksSeen;
    // What the last new frame copied to the panel looked like, from every 4th pixel of every 4th row of the copied (BGRA) rows, in any
    // source format: the share of non-black pixels in per mille, the mean colour and the centre pixel (0xRRGGBB).
    struct FrameStats {
        uint64_t samples, lit, raw, red, green, blue;
        uint32_t centre;
    };
    uint64_t fLastLitPerMille, fLastMean, fLastCenter;
    // The boot-time timeline (docs/boot-time.md section 10): the uptime of WindowServer's first frame and of the first frame copied
    // at least half lit (the login window), each logged once with its uptime in ms.
    uint64_t fFirstFrameMs = 0;
    bool fFirstLitLogged = false;
    // The thumbnail (boot-arg native-gop-display-thumb=SECONDS, default 30, 0 off): a coarse picture of a frame as copied, logged on the
    // first frame and then every period, so a run without a camera shows what the panel showed. kThumbCols x kThumbRows cells, each the
    // mean luminance of its samples, as one of kThumbRamp's characters.
    static constexpr unsigned kThumbCols = 80, kThumbRows = 27, kSampleStep = 4;
    uint32_t fThumbPeriod;
    uint32_t fThumbLimit, fThumbsTaken;   // boot-arg native-gop-display-thumbs=N: at most N a boot (default 3, 0: no limit)
    uint64_t fThumbNext;              // mach time the next thumbnail is due (0: on the next new frame)
    volatile bool fThumbRequested;    // a refresh copy was asked for to take it (a static screen has no new frames)
    uint32_t *fThumbLuma, *fThumbCount;
    uint64_t fTicks, fDropped, fReported;
    static constexpr size_t kFenceQueueFirst = kSwapQueueFirst + 16; // second TAILQ head, both layouts
    struct SwapState;
    SwapState *fSwapTimeline = nullptr; // retained until free, including sleeping selectors
    uint64_t fWaitReleased;
    uint64_t fCopies, fCopyNs, fCopyMaxNs, fReadNs, fConvertNs, fWriteNs, fPrepareNs;
    // The family's queue after each swap_begin_gated (a VBL tick, a submission, a deferred completion; GopCompose.h queueTick):
    // fStalled ("ticks stalled"), a swap queued while none is current, which nothing in progress will program (0 expected, as in every
    // log before 2026-11-12); fBehind (per period), a swap queued behind one that waits for its copy (native-gop-display-defer's
    // back-pressure: WindowServer swapping faster than the copies go). Until 2026-11-12 one counter was both: with the deferred
    // completions it climbed in every animation and looked like a stall (queue6's images, 114-400 a boot).
    uint64_t fSubmitted, fStalled, fBehind;
    gopsubmit::SubmitTimes fSubmitTimes;   // submit entry to matching PROGRAM
    // piano-dpu-pipeline=1 (GopSwapTickets.h): a queued swap's GPU sequence is read when the swap is first seen, not when it is
    // PROGRAMmed. The family's gate owns all of it except fPipelineUse (atomic; machdep.piano_dpu_pipeline, the live off-control).
    gopticket::Table fTickets;
    gopticket::Stats fTicketsReported;
    bool fPipeline = false;
    uint32_t fPipelineUse = 0;
    struct sysctl_oid fPipelineOid = {};
    void observeTickets();
    uint64_t fSubmitMatches, fSubmitMisses, fSubmitNs, fSubmitMaxNs;
    uint64_t fLastFrameTime, fSecondStart, fSecondFrames, fPeakFps;
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    // The kernel mappings of the last surfaces copied (WindowServer swaps a few framebuffers in turn). Since 2026-11-12 a surface's
    // memory is prepared once, when it is mapped, and completed when its map is dropped (it was prepared and completed around every
    // job: the ~300 us "prepare" of each copy, which would be most of a small damage copy's cost).
    struct SurfaceMap {
        IOSurface *surface;   // retained while mapped
        IOMemoryMap *map;
        IODirection direction;   // what prepare() took: the memory's own direction, or read-only when that was refused
        uint64_t used;
    };
    static void dropSurfaceMap(SurfaceMap &);
    static constexpr unsigned kSurfaceMaps = 8;   // the frames and the cursor's images
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    // The copies run on a thread of their own, so the command gate WindowServer swaps through is never held for a copy. The thread
    // draws the newest state asked for (GopCompose.h's slot: the jobs it had no time for are merged into the next). A swap completes
    // at once, unless the copy thread is reading a surface the swap takes off the screen (native-gop-display-defer, default 1): then
    // once that read is done, from the work loop (fJobDone). Flip mode: once the swap's own job is done.
    IOLock *fCopyLock;
    gopcompose::Slot fSlot;           // fCopyLock: the waiting job (its base and overlay retained)
    gopcompose::Busy fBusy;           // fCopyLock: the job the thread draws
    uint64_t fDoneSerial;             // fCopyLock: the last job done
    uint64_t fWaitSerial;             // fCopyLock: the job the waiting swap needs done (0: none waits)
    bool fCopyStop, fCopyThreadDone;
    uint64_t fCopiesSkipped;
    gopcompose::Pipeline fPipe;       // the work loop's: the layers (their surfaces retained), the refresh countdown
    gopcompose::PanelState fPanel;    // the copy thread's: what the panel shows
    bool fPanelNeedsFull = false;     // fCopyLock: a power edge invalidated GOP damage history
    uint32_t fDefer;                  // gopcompose::DeferMode
    uint32_t fRefreshPolicy;          // gopcompose::RefreshPolicy (native-gop-display-refresh)
    uint32_t fCursorMode;             // native-gop-display-cursor: 0 layer 1 not drawn, 1 its glyph rectangle, 2 the whole surface
    IOInterruptEventSource *fJobDone; // the copy thread -> the work loop: the job a swap waits for is done
    IOMFBSwapIORequest *fWaitingSwap; // physical DP generation confirmation only
    volatile bool fLastFlipped;       // the job the swap waited for was flipped (flip mode)
    bool fFrameCovered;               // copy thread: the last frame's copy waited for its fence and saw it retired
    bool fNeedFenced;                 // copy thread: the fence the panel's state needs (the newest swap job's), when it has one
    volatile bool fUnfinished;        // copy thread -> work loop: a swap's job was left undrawn (its fence had not passed): retry
    volatile uint64_t fAbortSerial;   // work loop -> copy thread: the refresh with this serial stops at its next row
    uint64_t fUnfinishedJobs, fRetries, fRefreshAborts;
    uint64_t fDeferred, fDeferNs, fDeferMaxNs;
    uint64_t fCursorJobs, fCursorNs, fCursorMaxNs, fCursorForced;
    uint64_t fPlaneSwaps, fPlaneMoves, fPlaneRefusals[unsigned(PianoDpuCursorResult::count)];
    uint64_t fPlaneSurfaceChanges, fPlaneSeedChanges;
    uint32_t fPlaneCacheMode;
    bool fCursorPlaneShown; // the worker's latest cursor presentation
    bool fCursorDisplayOff; // power publication also covers boots without panel sleep
    int32_t fCursorX, fCursorY;       // copy thread: where the cursor was drawn last (its layer origin)
    uint32_t fCursorLogs;
    uint32_t fGlyphW, fGlyphH;        // copy thread: the cursor surface's size last logged
    Rect fGlyphLogged;
    // The GPU's fence rule (PianoA830, docs/drivers/gpu.md): WindowServer swaps a frame when its command buffer is scheduled, not when
    // the GPU finished it, and the family's IOSurface fences do not see the A830's work. So a swap records the newest fence the GPU
    // had handed out when it was programmed, and its worker first waits until the GPU retired that fence.
    // PianoA830's registered service is found by class and asked with callPlatformFunction("native-adreno-fences"),
    // so neither kext links against the other; without it, or with boot-arg native-gop-display-gpu-fence=0, nothing waits.
    // Since 2026-11-12 a frame the GPU has not finished is never copied (50 ms before, then copied anyway: the login's white bands):
    // native-gop-display-gpu-fence-ms (default 1000, 10..10000) is only the hang guard; a job whose wait hits it is left undrawn (the
    // previous frame stays), its swap completes, and the ticks retry until the GPU retired the fence (GopCompose.h verdict).
    uint32_t fGpuFenceWaitMs;
    bool fGpuFences;
    IOService *fGpu;                  // retained once found (written once, by the swap path)
    const OSSymbol *fGpuFenceSymbol;
    // Per-surface GPU fence (NativeAdrenoSurfaceFence.h): PianoA830's "native-adreno-surface-fences-v2" answers with the fence of the work that
    // wrote the swap's surface. Counted per period next to the GPU wait.
    // Its symbol (gSurfaceFenceSymbol) and pick counters (SwapState::surfFencePick) live outside the class: 16 KiB bound.
    const OSSymbol *fGpuFenceEventSymbol = nullptr;   // gpu-gap A: the fence wait on PianoA830's completion event
    uint64_t fGpuLookupNext;          // mach time of the next lookup while none was found
    uint64_t fGpuWaits, fGpuWaitNs, fGpuWaitMaxNs, fGpuTimeouts;
    uint64_t fGpuEventWakes, fGpuSliceWakes;   // fences retired on an event or observed by a safety poll
    uint32_t fGpuFencePollMode = gopfence::Unavailable;  // atomic, sampled once per wait
    struct sysctl_oid fGpuFencePollOid = {};
    // native-gop-display-frame-info=1|2 (default 1; GopFrameInfo.h): the frame-info schema and, per new-surface flip, the
    // time of its latch as the display worker saw it (1: continuous clock, 2: absolute clock), moved by
    // machdep.native_gop_frame_info_phase_us, so that WindowServer's heartbeat timers lock to the panel instead of free-running.
    uint32_t fFrameInfoMode = gopframeinfo::kOff;   // fixed before the service registers
    int32_t fFrameInfoPhaseUs = gopframeinfo::kPhaseDefaultUs;   // atomic
    // machdep.native_gop_frame_info_send (0|1, atomic; boot arg native-gop-display-frame-info-send, default 1): 0 sends no time, the
    // heartbeat free-runs as without the arg (the same boot's off-control); GopFrameInfo.h validSend.
    uint32_t fFrameInfoSend = 1;
    bool fFrameInfoRegistered = false;
    bool fRelbufInfo = false;                     // fixed before hotplug, true once SupportRelbufInfoCb is published
    struct sysctl_oid fFrameInfoOid = {}, fFrameInfoSendOid = {};
    uint64_t fFrameInfoFlipTime = 0;                // display worker: the clock right after this job's flip latched, 0 none
    uint64_t fRelbufInfoLatch = 0;                  // display worker: the same flip, on the absolute clock without phase adjustment
    gopframeinfo::Pending fFrameInfoPending;        // work loop
    IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;   // work loop: one release-buffer callback during this swap's retirement
    gopframeinfo::Stats fFrameInfoStats;            // work loop (queries: atomic)
    uint64_t fFrameInfoLogged = 0;
    struct FencePollTiming {
        uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0;
    } fFencePollTiming[2];  // legacy and deadline statistics, under fCopyLock
    // The display power for other drivers (docs/policy.md 5.6): every power change call publishes "piano-display-power" (boolean),
    // and a change of it is messaged to the interested clients (kIOMessageServicePropertyChange, the property's name), always.
    // The backlight callout (boot-arg piano-backlight=2 only; without it nothing more runs): each call is then also handed to
    // PianoBacklight (package/PianoBacklight/PianoBacklightClient.h), found by class like the GPU.
    bool fBacklightCallout;
    bool fWakeFrameSync = false;
    IOService *fBacklight;            // retained once found
    bool fPowerPublished, fPowerPublishedOn;   // what "piano-display-power" was last messaged as
    gopcompose::PanelPower fPanelPower;        // under fCopyLock
    uint32_t fPanelSystem, fPanelAPI;          // under fCopyLock: raw states for the backlight
    bool fPanelWantsTouch, fPanelNeedsWake, fPanelBacklightOnly;
    IOService *fPanelTouch;                   // the copy thread's reference for the active touch hold
    // The VBL tick while the display is off (2026-11-12, docs/power.md "Idle wakeups by driver"): it stops once nothing is queued,
    // waiting, refreshed or retried (a submitted swap calls swap_begin_gated anyway, the display's power-on starts it again), instead of
    // 60 wakeups a second for nothing. native-gop-display-vbl=0: the tick runs always, as before.
    bool fVblDarkStop, fVblStopped;
    uint32_t fVblStops;
    // native-gop-display-vbl=2 (the default with damage copies, 2026-11-12): the tick also stops while the display is on and nothing
    // moves (GopCompose.h vblIdleStops); a submitted swap, a deferred completion and the power-on call swap_begin_gated anyway.
    bool fVblIdleStop, fVblIdle;
    uint64_t fIdleStops, fTickRuns, fReportNext, fReportStart;
    // Damage copies (native-gop-display-damage, default 1, 2026-11-12; docs/drivers/native-gop-display.md §5c): a new frame whose
    // swap carries a dirty region (kSwapDirtyRegion) and whose GPU work was fence-covered recomposes only that region and the cursor's
    // rectangles, not 27 MB. After each such frame kAuditPoints panel pixels outside the region are compared with the new frame; one
    // that differs turns damage off for the boot and composes the whole panel at once. The whole panel is composed again at least every
    // native-gop-display-damage-full seconds (default 10, 0 never) while frames come. 0: every frame whole, the tick as before
    // (native-gop-display-vbl=1): the behaviour before 2026-11-12's damage copies.
    uint32_t fDamageMode, fDamageFullS;
    bool fDamageAuditOff;
    uint32_t fAuditState, fDirtyLogs;
    uint64_t fLastFullCompose;
    uint64_t fDirtyFrames, fPeriodFrames, fDirtyFramesAll;   // new frames whose swap named a region / new frames (this period), named (boot)
    uint64_t fDamageCopies, fDamageNs, fDamageMaxNs, fDamagePixels, fDamageNothing, fDamageRefreshes;
    uint64_t fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther;
    uint64_t fAuditSamples, fAuditMismatches;
    bool fAuditFailedNow;                     // copy thread: the job's audit found a pixel the region did not name
    gopcompose::SwapSequence fSequence;       // the swaps programmed, by number: a gap makes the next frame whole
    uint64_t fSwapGaps, fShapeChanges;
    gopcompose::FrameLayout fLastShape = {};
    const IOMemoryDescriptor *fLastFrameMemory = nullptr;   // identity only, for the current layer 0
    int32_t fAuditX, fAuditY;
    uint32_t fAuditShown, fAuditWanted, fAuditBad, fAuditCount;
    void publishDisplayPower(bool on);
    void backlightCallout(bool on);
    // piano-dark-idle (2026-11-29, ../include/PianoDarkIdle.h): the panel's instance owns the display-off mode. darkIdleDark: the
    // display-power message went off; darkIdleLit: the pre-lit point (before PianoDpu's up-switch and the backlight), waits
    // pianodark::kLitWaitMs at most for the drivers' lit reports. Both no-ops on another instance or with nothing armed.
    bool fDarkIdleOwner = false;
    void darkIdleDark();
    void darkIdleLit();
    bool setPanelPower(bool on, uintptr_t system, uintptr_t api);
    void swapBrightness(const uint8_t *rec);   // 2026-11-21: the swap's nits to PianoBacklight
    int32_t fSwapNitsLast = -1;
    uint32_t fSwapNitsSent = 0;
    // Zero-copy flips (with PianoDpu serving flips; docs/drivers/dpu.md §4.1;
    // without the argument nothing of this runs): the copy thread hands a swap's surface, after the GPU fence wait, to PianoDpu's
    // "PianoDpuFlip" (package/PianoDpu/PianoDpuFlipClient.h), found by class like the GPU; refused, it copies the surface as before
    // and asks for the boot framebuffer back. The swap completes only then (native-gop-display-defer=2: on the work loop, fJobDone):
    // the surface it replaces is free once the new one latched. A flipped swap needs no refresh copies (the DPU reads the surface every
    // frame), and the VBL timer runs only while refresh copies or a stalled queue need it. The DPU has no cursor pipe yet: while a
    // cursor is on the panel every frame is composed into the boot framebuffer (and that put back), flips resume once it hides.
    bool fFlipMode;
    // native-gop-display-builtin=1 (default 1 since the 2026-12-01 args governance, =0 turns it off): the panel published as a
    // built-in display ("external" false, as a Mac's internal panel), so System Settings and CGDisplayIsBuiltin call it built-in.
    // WindowServer treats a built-in display differently (CoreBrightness's backlight service, docs/drivers/backlight.md section 5).
    bool fBuiltin;
    IOService *fDpu;                  // retained once found
    const OSSymbol *fDpuFlipSymbol;
    uint64_t fDpuLookupNext;          // mach time of the next lookup while none was found
    uint64_t fFlips, fFlipCopies;
    // The flip-mode report line: at most once a minute unless one of its non-flip counters changed (2026-11-29: every 10 s it
    // pushed the diagnostic lines out of the kernel log ring).
    uint64_t fFlipLogNext, fFlipLogged[8];
    // native-gop-display-flip-lossless=1 (default 1 since the 2026-12-01 args governance, =0 turns it off): an '&BGA' frame (WindowServer's framebuffers on 27.3) is offered to PianoDpu as
    // plain 'BGRA' at its plane 0 once the layout is verified; off, the copy path handles it.
    // The switch is also machdep.native_gop_flip_lossless (root writes 0/1, flip mode only): one boot compares copied and flipped frames.
    bool fLosslessLayoutLogged;
    uint64_t fLosslessFlips;
    // The PianoDpu presents, the cursor plane's removal and the two restores are never inlined: each keeps a request by value, and
    // since the flip trace grew the requests (two words) an inlined one pushes its caller's frame past the kext's 384-byte limit.
    bool __attribute__((noinline)) compressedFlip(IOSurface *, PianoDpuFlipRequest &, const pianodpu::flip::UbwcFrame &,
                                                  bool producerComplete, PianoDpuCursorRequest * = nullptr);
    bool __attribute__((noinline)) dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete = false,
                                          bool *cursorVisible = nullptr);
    IOMemoryDescriptor *fillFlip(IOSurface *, PianoDpuFlipRequest &, bool &lossless, pianodpu::flip::UbwcFrame &);
    bool __attribute__((noinline)) callCursor(PianoDpuCursorRequest &, bool positionOnly = false);
    bool __attribute__((noinline)) clearCursorPlane();
    void cursorRefusal(PianoDpuCursorResult, uint32_t routeReason = 0);
    static IOMemoryDescriptor *fillCursorGlyph(PianoDpuCursorRequest &, IOSurface *, const gopcompose::Overlay &);
    void recordCursor(const PianoDpuCursorRequest &, bool visible);
    void recordLatch(const PianoDpuFlipRequest &, bool frame);
    bool tracedPanel() const { return !fExternal && !fPhysical; }   // the display's ring is the panel's
    void traceFence(const Job &, const gopfence::Acquire &, uint64_t fence);
    void traceShown(uint32_t bits);
    void traceVsync();
    void invalidateCursorHoldImage();
    bool runCursorJob(const Job &, IOSurface *, IOSurface *, const gopcompose::Overlay &, const Rect &, bool, bool &, bool leasedBase = false,
                      bool *uncoveredFlip = nullptr);
    bool findFlipService();
    // The flip trace (GopFlipTrace.h): every PianoDpu present of the built-in display, and the swap's completion judged. The state is
    // at file scope (gFlipTrace: the class is at its allocation bound); these only build the records, never inlined (frame limits).
    void __attribute__((noinline)) traceRecord(gopcompose::fliptrace::Present &present, const void *base = nullptr) const;
    void __attribute__((noinline)) traceFlip(const IOSurface *surface, const PianoDpuFlipRequest &request, bool answered, bool covered) const;
    void __attribute__((noinline)) traceCursor(const PianoDpuCursorRequest &cursor, bool shown, bool armed, uint32_t holdUs) const;
    void __attribute__((noinline)) traceDirect(const PianoDpuDirectRequest &request, const PianoDpuCursorRequest *cursor, bool latched,
                                               uint32_t holdUs) const;
    void __attribute__((noinline)) traceDrop(IOMFBSwapIORequest *swap);
    void __attribute__((noinline)) traceSwap(uint32_t swapID, const gopcompose::SwapLayers &layers, const gopcompose::SlotKind *kinds);
    void __attribute__((noinline)) traceJob(const Job &job, const gopcompose::LayerChange &change);
    void __attribute__((noinline)) traceBegin(uint64_t serial);
    void __attribute__((noinline)) traceComplete(const gopcompose::fliptrace::JobInfo &info, uint64_t entry) const;
    static int flipTraceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    void registerFlipTrace();
    bool fDirectEnabled = false;
    bool fScalerEnabled = false, fScalerGeometryLogged = false; // work loop
    bool fScalerRefusalLogged = false, fScaledPixels = false;  // worker, capture reads pixels flag atomically
    bool fScaleWatching = false, fScaleOfflineAnnounced = false;  // work loop
    IOInterruptEventSource *fScaleEvent = nullptr;
    bool fScaleTerminal = false;  // atomic, worker and work loop
    enum class NativeRecovery { idle, pending, complete } fNativeRecovery = NativeRecovery::idle;  // fCopyLock
    IOMemoryMap *fScaledMap = nullptr;
    uint8_t *fScaledStage = nullptr;   // only for the lease path's producer revalidation
    size_t fScaledStageBytes = 0;
    uint8_t fDirectSlots = 0;                         // work loop, including layers the compositor omits
    uint8_t fMaxLayers = 1;                           // IOMFBNumLayers.MaxNumLayers as published (fixed before registration)
    gopcompose::LayerRoles fRoles;                    // work loop: CA's slots -> desktop/cursor (fMaxLayers == 2)
    uint8_t fDirectReadySlots = 0;
    OSObject *fDirectSurface = nullptr;               // copy worker, held through the next confirmed latch
    OSObject *fDirectLease = nullptr;                 // copy worker, for retirement even if swaps stop
    const IOMemoryDescriptor *fDirectBacking = nullptr;
    bool fDirectNeedsShadow = false;                   // includes an indeterminate first flip
    bool fDirectAwaitingBase = false;                  // worker, a retired surface cannot feed refresh copies
    bool fDirectBarrier = false, fDirectBarrierDone = false, fDirectBarrierOK = false;  // fCopyLock
    bool fDirectBarrierDark = false;                                                   // fCopyLock: the panel goes off
    uint8_t *fDirectShadowPixels = nullptr;           // worker staging, never scanned by the DPU
    uint64_t fDirectShadowSerial = 0;                 // the completed shadow for a job retrying its latch
    uint64_t fDirectLastAttempt = 0;
    uint64_t fDirectClosedThrough = 0;                // atomic, last serial of a closed display client
    uint64_t fDirectHits = 0, fDirectFallbacks = 0;
    uint64_t fDirectRefused[unsigned(gopdirect::Reason::count)] = {};
    uint64_t fDirectDpuRefused[kPianoDpuFlipResults] = {};
    struct sysctl_oid fDirectOid = {};
    void registerDirectStats();
    static int directStats(struct sysctl_oid *, void *, int, struct sysctl_req *);
    void recordDirectLeaseFailure(pianodisplay::LeaseDiagnostic, IOSurface *, IOMemoryDescriptor *,
                                  const gopdirect::Surface *);
    uint32_t __attribute__((noinline)) callDirect(PianoDpuDirectRequest &, PianoDpuCursorRequest * = nullptr,
                                                   bool *cursorVisible = nullptr);
    uint32_t callDirectFrame(PianoDpuDirectRequest &, const Job &, IOSurface *);
    bool runDirectJob(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence);
    bool runOrdinaryFallback(const Job &, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence);
    bool runVideoJob(const Job &, bool covered, bool &shown);
    bool skipChangedFrame(const Job &);
    void leaveUndrawn(const Job &);
    bool leaveDirectUndrawn(const Job &, bool covered);
    void __attribute__((noinline)) queueRetry();
    bool __attribute__((noinline)) openVideo(const Job &);
    bool runCursorPosition(const Job &);
    uint64_t cursorWaitSlice(uint64_t &deadline);
    void showWaitingCursor();
    void pollComposeCursor();
    gopdirect::ShadowResult redrawMovedCursor(const Job &, IOSurface *base, IOSurface *cursor, gopcompose::Overlay &, Rect &onPanel);
    bool planDirectShadow(const Job &, IOSurface *cursor);
    bool composeDirect(const Job &, IOSurface *base, IOSurface *cursor, bool covered, bool *shown);
    bool cursorCanOutliveBase(const Job &);
    void prepareCursorRetry(Job &);
    bool readDirectFence(pianodisplay::Fence &);
    bool directProducerReady(const Job &);
    bool directSourcesCurrent(const Job &);
    bool directLeaseCurrent();
    void __attribute__((noinline)) queueScanoutRepair(bool always = false);
    bool __attribute__((noinline)) restoreDirect(bool keepCursor = false);
    bool __attribute__((noinline)) endDirectLease();
    bool __attribute__((noinline)) keepDirect(bool keepCursor = false);
    bool __attribute__((noinline)) releasePanelSurface(bool keepCursor = false, bool dark = false);
    bool __attribute__((noinline)) copyPanelPicture();
    void __attribute__((noinline)) clearScanout();
    bool fCopyAnyPicture = false;   // copy worker: copyBootArtwork takes any frame, not the boot artwork alone
    bool fBootPixels = true;        // copy worker: the boot framebuffer can still hold the picture of the start
    bool pausePresentation(bool keepParkedOnFailure = false, bool dark = false);
    void resumePresentation();
    // The PianoDpu callouts (docs/drivers/dpu.md §4.3-4.5), each off without its boot argument (and then nothing of this runs):
    //   piano-dpu-pcc=1         swap_set_color_matrix logged (its raw bytes); ColorSync's ICC blocks handed to PianoDpu's PCC
    //                           (PianoDpuColorMatrix / PianoDpuGammaTable)
    //   piano-dpu-panel=1       each display power change handed to PianoDpu (PianoDpuPanel: the panel's light sleep)
    //   piano-dpu-refresh=auto  each frame shown handed to PianoDpu (PianoDpuSwap: its 60/120 Hz policy)
    //   piano-dpu-modes=120     the idle refresh (PianoDpu DpuIdle.h, switched on by its own argument or sysctl): every submitted swap
    //                           (PianoDpuSwap) and the display power (PianoDpuIdleDisplay: off after the backlight, on before it,
    //                           waiting for 120 Hz); PianoDpu answers Unsupported at once when its idle refresh cannot run
    // The service is found by class like the backlight's (no link dependency), retained once found, in fields of their own.
    static constexpr unsigned kColorFunctions = 16;
    uint32_t fDpuPcc;
    bool fDpuPanel, fDpuSwaps, fDpuIdle;
    IOService *fDpuSlices;            // retained once found (the flip's fDpu is the copy thread's)
    const OSSymbol *fDpuSwapSymbol, *fDpuIdleDisplaySymbol, *fDpuActivitySymbol;
    bool dpuIdleDisplay(bool on);
    uint64_t fDpuSlicesLookupNext;
    uint32_t fColorCalls, fColorChanges, fColorSeen;
    uint32_t fColorFunction[kColorFunctions];
    // The ICC blocks (piano-dpu-pcc, GopColorBlock.h): set_block 0x33 / 0x34 decoded and handed to PianoDpu's PCC, the last
    // accepted payload of each kept for get_block. [0] the 0x40-byte matrix, [1] the 0x290-byte curve; fCopyLock covers them.
    // The payloads live on the heap (the fTables pattern): in-class they push sizeof(NativeGopDisplay) past the pinned
    // kernel's KALLOC_SAFE_ALLOC_SIZE (kalloc.h's _Static_assert in KALLOC_TYPE_DEFINE) and the kext does not compile.
    struct BlockState {
        uint8_t raw[2][gopblock::kCurvePayloadLen] = {};
        bool set[2] = {};
        uint32_t calls, changes[2], hash[2];
    };
    BlockState *fBlocks = nullptr;    // IOMalloc'd under fCopyLock at the first accepted set_block, IOFree'd in stop
    // native-gop-display-color-log=1 (default 0; GopColorLog.h): set_matrix / setBrightnessCorrection logged, then answered as the
    // family answers them (kIOReturnUnsupported): B1 milestone 1 records what Night Shift really sends before anything is applied.
    bool fColorLog, fDpuNightShift;
    int fNightShiftPower = -1;        // last power state accepted by the slice worker
    uint32_t fMatrixCalls, fMatrixChanges, fMatrixHash, fCorrectionCalls, fCorrectionChanges, fCorrectionLast;
    IOService *dpuService(bool now);
    IOReturn nightShiftCall(const char *name, void *value = nullptr);
    uint32_t fCopyThreads = gopcopy::kMaxWorkers;
    bool fCopyThreadsSysctl = false;
    // Surface maps (surfaceBytes, all boot): prepared read-only because their own direction was refused; not prepared or not mapped
    // (each such frame reads black: its "cannot map" line).
    uint64_t fReadOnlyPrepares = 0, fMapFailures = 0;
    uint64_t fRefreshSkipped;
    bool gpuFence(uint32_t *fence, pianodisplay::Fence *direct = nullptr);
    bool readGpuFences(uint32_t *submitted, uint32_t *retired);
    static uint64_t surfacePage(const IOSurface *);
    uint32_t querySurfaceFence(const IOSurface *, NativeAdrenoSurfaceFenceReply &);
    uint64_t surfaceWriter(uint64_t page) const;
    bool surfaceDiscarded(const Job &);
    uint64_t pickSurfaceFence(const Job &);
    bool checkSurfaceFence(const Job &, uint32_t swapID, uint64_t picked, uint64_t &global);
    __attribute__((noinline)) gopfence::Acquire waitJobFence(const Job &, bool ordinary, uint64_t started = mach_absolute_time());
    gopfence::Acquire waitProducerFence(const Job &, bool ordinary, uint64_t started);
    gopfence::Acquire waitDirectFallback(const Job &);
    gopfence::WorkerAcquire acquireWorkerFence(const Job &, gopfence::Route);
    bool readGpuFenceSequence(uint64_t *issued, uint64_t *retired);
    bool waitGpuFence(uint64_t fence, bool *answered, uint64_t acquireStarted, bool exact = false, uint64_t limitNs = 0, bool alone = false);
    bool waitDirectLease(const Job &, uint64_t blocker, uint64_t started, bool alone);
    bool takeDirectLease(const Job &, IOService *gpu, PianoDpuDirectRequest &, pianodisplay::LeaseDiagnostic &, bool &stale);
    bool panelFenceReady();
    bool gpuRetired(uint32_t fence, bool requireAnswer = false);
    gopswapinfo::Ring<SwapInfo, kSwapInfoRing> fSwapInfo;
    bool fSwapInfoHoldEnabled = false;
    void flushSwapInfo_gated();
    // The frame on screen (fPipe's layer 0) is composed again on a few ticks after its swap (1, 2, 4, 8, 16, 30): a renderer that
    // swapped before its work was done (a GPU) is shown complete once it finishes. Only while the family keeps it on screen (it does
    // not hand a surface on a layer back to WindowServer); a frame whose fence wait saw the GPU done needs only the last.
    // D6 (docs/drivers/displayport.md, package/PianoDp/DpFake.h): the second instance, matched by the personality whose
    // NativeGopDisplayRole is "piano-dp-fake". It has no framebuffer: a RAM surface stands in (its copies and thumbnails go there,
    // nothing scans it out), none of the panel's callouts run (backlight, PianoDpu), and it starts disconnected until the plug
    // schedule connects it (connected from the start with piano-dp-fake-boot=1). Its VBL timer stops while it is disconnected.
    bool fExternal;
    bool fPhysical = false;
    unsigned fDpPitch = 96;           // published with the physical display attributes
    uint64_t fDpGeneration = 0;       // published by the work loop, read by the copy worker
    gopdp::HeadState fDpState;
    pianodpd::Head fDpMode;
    IOService *fDpPort = nullptr;     // family gate
    bool pollDpHead();   // true when nothing but a notice of the head's change or a swap needs the next look
    bool tickDp_gated(bool frame);
    static void dpHeadChanged(OSObject *, IOInterruptEventSource *, int);
    bool removeDpHead();
    bool installDpHead(const pianodpd::Head &, const pianodpd::HeadModes &);
    void setDpGeometry(const pianodpd::Head &);
    bool clearDpFrames();
    IOService *dpPort();
    void powerDp(bool on);
    IOReturn setDpMode(unsigned timingID);
    bool runDpJob(const Job &, bool retired, bool covered);
    void finishWaitingSwap(bool complete);
    void completeDisplaySwap_gated(IOMFBSwapIORequest *swap);
    IOReturn queryDpHead(pianodpd::Request &, pianodpd::HeadMode *out = nullptr);
    uint64_t dpGeneration() const { return __atomic_load_n(&fDpGeneration, __ATOMIC_ACQUIRE); }
    bool fPlugged;                    // its hot-plug state as last notified
    pianodp::FakeConfig fFake;
    uint32_t fPlugStep;               // the next step of the schedule
    IOBufferMemoryDescriptor *fRamSurface;
    IOTimerEventSource *fPlugTimer;
    const char *logTag() const {return fExternal ? "-ext" : "";}
    bool setupRamSurface();
    static void plugFired(OSObject *, IOTimerEventSource *);
    uint64_t fWakeFrameAt = 0, fWakeFrameOffAt = 0;
};

struct NativeGopDisplay::BandWork {
    NativeGopDisplay *owner;
    const gopcopy::Schedule &schedule;
    const gopcompose::RowSource *base;
    const gopcompose::RowSource *cursor;
    const gopcompose::Overlay &overlay;
    const Rect &onPanel;
    const Job &job;
    uint8_t *destination;
    size_t lineBytes;
    size_t workspaceBytes;
    size_t stride;
    bool writeCombined;
    bool stretched;
    IOLock *doneLock;
    uint32_t *pending;
};

struct NativeGopDisplay::BandWorker {
    const BandWork *work;
    uint8_t *workspace = nullptr;
    uint64_t readNs = 0, convertNs = 0, writeNs = 0;
    gopcompose::ComposeCursor *pointer = nullptr;   // the copy thread's own bands, while the pointer can move
    unsigned index;
    bool aborted = false;
};

// Per head. Work-loop records and copy-thread records never alias. The
// copy thread joins every band worker before reusing its schedule or rows.
struct NativeGopDisplay::SwapState : gopswap::SwapChainTimeline {
    uint64_t colorLast[kColorFunctions][9]{};   // leave class space for per-job cursor geometry
    gopaccount::Accounting accounting;
    gopdirect::LeaseStats leaseStats;
    gopbootcover::State bootCover; // copy worker, initialized before it starts
    bool bootCoverInterrupted = false; // a real display-off, published by the family gate
    // The boot displayed surface (docs/results-2026-11-16.md, W-257): borrowed as displayed layer 0 until the first ready,
    // non-dropped swap so WindowServer configures the display and shows the cinematic boot windows Installer Progress acquires.
    // Here, not in the class, which is at its 16 KiB limit.
    gopcompose::BootHandoff bootHandoff;
    IOSurface *bootDisplayedSurface = nullptr;
    bool bootDisplayedLayerArmed = false;
    bool bootCreateCallLogged = false;
    bool bootGetterCallLogged = false;
    unsigned submitting = 0;
    uint64_t timeouts = 0;
    gopcompose::InFlight<IOMFBSwapIORequest, gopcompose::fliptrace::JobInfo> flight;
    bool draining = false;  // fCopyLock, finish offering this ready batch before the worker takes the slot
    bool completingCursor = false;  // family gate, synchronous callback context only
    uint32_t lastCursorSwapID = 0;
    bool hasCursorSwapID = false;
    IOInterruptEventSource *dpHeadEvent = nullptr;
    bool dpHeadWatching = false;
    unsigned dpQuiet = 0;                  // frames of the physical DP head since something moved
    PianoDpuExternalRequest external;      // copy worker
    // The physical DP head query/confirm requests and the published mode list (heap, so the class stays under 16 KiB).
    pianodpd::Request dpHeadQuery, dpHeadConfirm;
    pianodpd::HeadMode dpHeadModes[pianodp::kMaxExternalTimingModes]{};
    struct DpModeTable {
      pianodpd::HeadMode list[pianodp::kMaxExternalTimingModes]{};
      uint32_t count = 0, nativeIndex = 0;
      uint16_t nativeWidth = 0, nativeHeight = 0;
    } dpModes;
    // Display holds (GopDisplayHold.h, 2026-12-14; here, not in the class, which is at its 16 KiB limit): WindowServer's frontend commits
    // a frame without waiting for its scheduling and holds the swap instead; swap_begin_gated leaves a queued swap queued while a hold
    // taken before it is outstanding (holdDefers), and the hold's end fires kick (an event source of the family work loop, registered
    // with the presenter's table) to run swap_begin_gated again. swapID: the swap the last deferral counted (each swap counted once).
    struct Hold {
        IOInterruptEventSource *kick = nullptr;
        gophold::DisplayQueue queue;
        uint32_t swapID = 0;
        uint64_t deferredSwaps = 0, deferrals = 0, expired = 0, reported = 0, cursorBypasses = 0;
        uint64_t unticketed = 0;   // piano-dpu-pipeline: queue sights of a held swap, no ticket captured (observeTickets)
    } hold;
    // Under fCopyLock. The image is only an eligibility hint. PianoDpu checks
    // its own active window before it honors a position-only request.
    gopcompose::CursorHoldImage cursorHoldImage;
    // Copy worker only. The DPU independently pins each submitted tile.
    gopcompose::CursorHoldImage tileImage{};
    OSObject *cursorTile = nullptr, *tileOwner = nullptr;
    IOMemoryDescriptor *tileBacking = nullptr;
    Job moving, removedMove;   // worker snapshots during a desktop acquire
    // Serialized by the family work loop. Each successful base completion while lit owes WindowServer two vsyncs; a later one
    // extends the same debt, since those vsyncs follow both. Dark drops the debt; cursor-only completions never take it.
    // taken counts the completions that took the debt (the known positive beside lt2's expected 0), idle those of them that found the
    // tick idle, lt2 a prior debt found already stopped.
    struct {
        uint64_t taken = 0, idle = 0, lt2 = 0;
        unsigned left = 0;
    } completionVbl;
    Job refresh, programmed, queued;
    gopcompose::ScanoutSource sources[2] = {}; // work-loop state for unchanged layers
    gopcompose::VideoInput underlay[gopcompose::kLayers];
    // The flip trace: what each job's swap handed over, by the job's serial (GopFlipTrace.h JobTable). Written under the gate when
    // the job is programmed, read by the copy thread once it took the job; traceInfo is the swap being programmed.
    gopcompose::fliptrace::JobTable trace;
    gopcompose::fliptrace::JobInfo traceInfo, traceDropped;   // traceDropped: only the dropped* fields
    gopcompose::Admission admission;
    gopcompose::SwapLayers layers, composed, composedJob;
    uint64_t refused[unsigned(PianoDpuCursorResult::count)];
    char refusals[512];

    // Flip-time per-surface fence check (NativeAdrenoSurfaceFenceCheck): written by the copy worker (checkSurfaceFence),
    // read and reset per period by swap_begin_gated. Kept in SwapState so NativeGopDisplay stays under its 16 KiB bound.
    struct SurfFenceCheck {
        uint64_t early = 0, advanced = 0, unknown = 0;
        uint64_t maxDist = 0, earlyPicked = 0, earlyWriter = 0, earlyGlobal = 0;
        uint32_t earlySwap = 0;
    } surfFenceCheck;
    // Worker picks, read and reset atomically by the work loop.
    struct SurfFencePick {
        uint64_t hits = 0, misses = 0, kept = 0, saved = 0;
    } surfFencePick;
    uint64_t acquireFlips[unsigned(gopfence::Source::count)] = {};
    uint64_t acquireWaitNs[unsigned(gopfence::Source::count)] = {};
    uint64_t acquireFallbacks = 0;

    uint64_t vsyncStamp = 0;   // the family work loop's: the vsync told last to the frame timeline

    // Only copyLoop and synchronous calls from it use this section.
    goptrace::Shown shown;
    uint64_t vsync = 0;           // the last one seen (mach_absolute_time): the grid stays known while the tick sleeps
    uint64_t fenceObservedUs = 0;
    uint64_t acquiredFence = 0, needFence = 0, drawAt = 0;
    bool needFenceExact = false;
    bool needStrictFence = false;
    gopfence::Source acquireSource = gopfence::Source::none;
    uint64_t tracedPage = 0;      // the first page of the surface on the panel, for the flip trace: no surface is kept for it
    Job current, retry, shadow;
    gopdirect::Layer layer;
    gopvideo::Image videoPixels;
    const uint8_t *videoBytes = nullptr;
    gopcompose::Plan plan, glyph;
    gopcompose::RowSource baseRows, cursorRows;
    Mapped baseMap, cursorMap;
    FrameStats stats;
    PianoDpuCursorRequest directCursor, planeCursor;
    pianodpu::flip::UbwcRequest compressed;
    uint64_t compressedShown = 0;
    // The desktop could not be shown and nothing else can stand for it: the surface was drawn again under the offer, or its tiles
    // could not be decoded for the CPU. The job and its swap wait, so the frame on the panel keeps its surface.
    bool frameHeld = false;
    // The desktop's rows for CPU readers, decoded from its tiles by the GPU client. Kept until the next desktop frame.
    struct Decoded {
        const IOSurface *source = nullptr;
        const IOMemoryDescriptor *memory = nullptr;
        uint32_t seed = 0;
        OSObject *rows = nullptr;
        uint64_t offset = 0, stride = 0;
    } decoded;
    PianoDpuDirectRequest direct;
    PianoDpuFlipRequest flip, fallbackFlip;
    gopcopy::Schedule schedule;
    BandWorker workers[gopcopy::kMaxWorkers];
    gopcompose::AuditPoints audit;

    // At the end, where they move nothing: the Jobs above are cleared with 16-byte stores, and extra bytes in front of them can leave
    // those off that alignment and enlarge copyLoop's stack frame.
    gopdirect::LeaseWaits leaseWaits;
    gopcompose::ComposeCursor composeCursor;
    // The copy thread's: composeDirect() plans each try anew and is not entered again below itself. Its band workers only read it, and
    // are over when compose() returns. Here, not on that stack.
    struct DirectShadow {
        gopcompose::Overlay overlay;
        gopcompose::Plan plan;
        Rect onPanel;
    } directShadow;
};

// PianoA830's "piano-gpu-frame" (PianoGpuFrame.h). Kept out of the class: NativeGopDisplay sits at its 16 KiB size bound
// (OSDefineMetaClassAndStructors). Interned once by the first start, shared by both heads, never released.
static const OSSymbol *gGpuFrameSymbol;
static bool gFrameTimed;     // a frame is under way whose deadline the GPU's clock follows: one at a time, also as the other display takes over
// PianoA830's "native-adreno-surface-fences-v2" (per-surface GPU fence), out of the class for the same reason; interned like the one above.
static const OSSymbol *gSurfaceFenceSymbol;
// PianoA830's "native-adreno-scanout" (the surfaces a display shows, W-220); out of the class and interned like the two above.
static const OSSymbol *gScanoutSymbol;

// PianoA830 keeps which surfaces are the display's own (NativeAdrenoScanout.h): WindowServer hands a frame over on a display hold only for
// those. Two lanes a display, the desktop and the cursor. An event before the GPU was found is lost: nothing is the display's own then.
static void scanoutEvent(IOService *gpu, bool external, unsigned role, const void *surface)
{
    const OSSymbol *symbol = __atomic_load_n(&gScanoutSymbol, __ATOMIC_ACQUIRE);
    if (gpu && symbol)
        gpu->callPlatformFunction(symbol, false, const_cast<void *>(surface), reinterpret_cast<void *>(uintptr_t(external * 2u + role)),
                                  nullptr, nullptr);
}

// The admitted job's layers: what the roles and the cursor switch left of the swap, never its raw slots. The layers hold the surfaces.
static void __attribute__((noinline)) admitScanout(IOService *gpu, bool external, const gopcompose::Job &job,
                                                   const gopcompose::LayerChange &change)
{
    if (change.base && job.base)
        scanoutEvent(gpu, external, 0, job.base);
    if (change.overlay && job.overlay && !job.cursorPositionOnly)
        scanoutEvent(gpu, external, 1, job.overlay);
}

// Another mode, or the display went off or on or away: what it showed says nothing about the next frames.
static void __attribute__((noinline)) endScanout(IOService *gpu, bool external)
{
    for (unsigned role = 0; role < 2; ++role)
        scanoutEvent(gpu, external, role, nullptr);
}

OSDefineMetaClassAndStructors(NativeGopDisplay, IOMobileFramebufferLegacy)

// machdep.native_gop_flip_lossless: the '&BGA' plane-0 flip switch at run time (seeded from native-gop-display-flip-lossless,
// registered once, in flip mode only; by hand: sudo sysctl machdep.native_gop_flip_lossless=0|1). Filled in at run time like
// PianoPolicy's: an OID's parent and handler are signed pointers on arm64e.
namespace {
volatile uint32_t gFlipLossless;
// machdep.native_gop_flip_compressed (seeded from native-gop-display-flip-compressed, default 1): 1 lets the next WindowServer draw its
// desktop as the UBWC tiles PianoDpu fetches (GopDesktopTiles.h). Default on since pad1 Batch D (2026-12-27, filmed: rows 0/300
// dark, tiles 0/301 dark, 305 frames scanned as UBWC, 0 decode errors, decoder 0000103e 00000003 00000001 -> 0000103e 00000004
// 00000001); =0 restores rows. Before PianoDpu programmed MDSS top's decoder (DpuUbwc.h) such frames showed only their
// constant-colour tiles, the rest black.
struct sysctl_oid gOidFlipLossless, gOidFlipCompressed;
bool gOidFlipLosslessRegistered;

int sysctlFlipLossless(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    __atomic_store_n(&gFlipLossless, v ? 1u : 0u, __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: flip mode: '&BGA' plane-0 flips %s (machdep.native_gop_flip_lossless=%d)\n", v ? "on" : "off", v ? 1 : 0);
    return 0;
}

int sysctlFlipCompressed(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = goptiles::desktop.wants();
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    goptiles::desktop.want(v != 0);
    IOLog("NativeGopDisplay: flip mode: the next WindowServer draws the desktop as %s, this one %s (machdep.native_gop_flip_compressed=%d)\n",
          v ? "tiles" : "rows", goptiles::desktop.active() ? "tiles" : "rows", v ? 1 : 0);
    return 0;
}
}  // namespace

SYSCTL_DECL(_machdep);

PianoTraceRing gPianoTraceDisplay = {0, 16384, 0, nullptr};

namespace {
uint32_t gCursorPlane;
IOLock *gCursorPlaneLock;
struct sysctl_oid gCursorPlaneOid;
// The cursor plane's route refusals by the check PianoDpu named (PianoDpuFlipClient.h pianoDpuRouteReason): the first eight
// distinct ones, each counted; the flip-mode line prints them after the total ("route=N,route.pipe1-qseed=N"). File scope, the
// built-in display's: the class is at the 16 KiB kalloc_type limit.
constexpr unsigned kPlaneRouteRefusals = 8;
struct RouteRefusalCount {
    uint32_t reason;   // 0: free (atomic)
    uint32_t spare;
    uint64_t count;    // atomic
};
RouteRefusalCount gPlaneRouteRefusals[kPlaneRouteRefusals] = {};

// The flip trace (GopFlipTrace.h, 2026-12-14), the built-in display's: file scope like the route refusals above. The copy thread
// records presents into the ring. The family gate uses the entry saved with each worker result. The first display allocates the ring
// before its copy thread starts, and it stays: 20 KiB of static data has no room left in the kernel collection.
gopcompose::fliptrace::Ring *gFlipTrace;
gopcompose::fliptrace::JobInfo gFlipTraceJob;
struct sysctl_oid gFlipTraceOid;
bool gFlipTraceRegistered = false;
// The panel's ring of the frame timeline (GopFrameTrace.h).
struct sysctl_oid gDisplayTraceOids[2];
bool gDisplayTraceRegistered = false;
int displayTraceControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) { return pianoTraceControl(&gPianoTraceDisplay, oid, req); }
int displayTraceRead(struct sysctl_oid *, void *, int, struct sysctl_req *req) { return pianoTraceRead(&gPianoTraceDisplay, req); }
// Full-frame presents kept off the DPU because no retired producer fence covered them. File scope: the class is at its allocation bound.
uint64_t gFlipWithheldUncovered = 0;

bool cursorPlaneEnabled()
{
    return __atomic_load_n(&gCursorPlane, __ATOMIC_ACQUIRE) != 0;
}

IOReturn sendCursor(IOService *dpu, PianoDpuCursorRequest &cursor)
{
    cursor.frame.size = sizeof cursor;
    cursor.frame.version = kPianoDpuCursorVersion;
    return dpu->callPlatformFunction(kPianoDpuFlipFunction, false, &cursor,
                                     reinterpret_cast<void *>(kPianoDpuFlipCursor), nullptr, nullptr);
}

int cursorPlaneSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int value = cursorPlaneEnabled();
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 0 && value != 1) return EINVAL;
    IOLockLock(gCursorPlaneLock);
    if (!value && cursorPlaneEnabled()) {
        auto *match = IOService::serviceMatching(kPianoDpuServiceClass);
        auto *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (dpu) {
            PianoDpuCursorRequest clear{};
            clear.op = PianoDpuCursorOp::clear;
            const auto status = sendCursor(dpu, clear);
            dpu->release();
            if (status != kIOReturnSuccess && status != kIOReturnUnsupported) {
                __atomic_store_n(&gCursorPlane, 0u, __ATOMIC_RELEASE);
                IOLockUnlock(gCursorPlaneLock);
                return EIO;
            }
        }
    }
    __atomic_store_n(&gCursorPlane, uint32_t(value), __ATOMIC_RELEASE);
    IOLockUnlock(gCursorPlaneLock);
    return 0;
}

void registerCursorPlaneSysctl()
{
    if (gCursorPlaneLock) return;
    gCursorPlaneLock = IOLockAlloc();
    if (!gCursorPlaneLock) return;
    unsigned value = 1;
    PE_parse_boot_argn(kPianoDpuCursorSwitch, &value, sizeof value);
    __atomic_store_n(&gCursorPlane, value == 1 ? 1u : 0u, __ATOMIC_RELEASE);
    auto &o = gCursorPlaneOid;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_name = kPianoDpuCursorSwitch;
    o.oid_handler = cursorPlaneSysctl;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay DMA4 cursor (1) or software composition (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
}
} // namespace

static void registerFlipLosslessSysctl()
{
    if (gOidFlipLosslessRegistered)
        return;
    gOidFlipLosslessRegistered = true;
    struct sysctl_oid &o = gOidFlipLossless;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = 0;
    o.oid_name = "native_gop_flip_lossless";
    o.oid_handler = sysctlFlipLossless;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay: '&BGA' frames flipped from plane 0 (1) or copied (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    o.oid_refcnt = 0;
    sysctl_register_oid(&o);
    struct sysctl_oid &c = gOidFlipCompressed;
    c.oid_parent = &sysctl__machdep_children;
    c.oid_number = OID_AUTO;
    c.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    c.oid_arg1 = nullptr;
    c.oid_arg2 = 0;
    c.oid_name = "native_gop_flip_compressed";
    c.oid_handler = sysctlFlipCompressed;
    c.oid_fmt = "I";
    c.oid_descr = "NativeGopDisplay: the next WindowServer's desktop in UBWC tiles (1) or rows (0)";
    c.oid_version = SYSCTL_OID_VERSION;
    c.oid_refcnt = 0;
    sysctl_register_oid(&c);
}

static int gpuFenceDeadlineSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *mode = static_cast<uint32_t *>(arg);
    int value = __atomic_load_n(mode, __ATOMIC_ACQUIRE) == gopfence::Deadline;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(mode, value == 1 ? gopfence::Deadline : gopfence::Legacy, __ATOMIC_RELEASE);
    return 0;
}

static int flagSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *use = static_cast<uint32_t *>(arg);
    int value = __atomic_load_n(use, __ATOMIC_ACQUIRE) != 0;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(use, uint32_t(value), __ATOMIC_RELEASE);
    return 0;
}

// The built-in worker's cumulative counters. Keep them outside the typed allocation.
static struct sysctl_oid gGpuFenceWatchOid;
static struct sysctl_oid gIdleVblankOid;
static uint64_t gGpuWatchWakes, gGpuWatchTimeouts, gGpuFencePollTicks;
static uint64_t gIdleVblankIrqs, gIdleVblankDisarms;

static int idleVblankSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char report[96];
    const int n = snprintf(report, sizeof report, "idle_irqs=%llu disarms=%llu",
        __atomic_load_n(&gIdleVblankIrqs, __ATOMIC_RELAXED), __atomic_load_n(&gIdleVblankDisarms, __ATOMIC_RELAXED));
    return SYSCTL_OUT(req, report, n + 1);
}

static int gpuFenceWaitSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char report[128];
    const int n = snprintf(report, sizeof report, "irq=%llu safety=%llu poll_ticks=%llu",
        __atomic_load_n(&gGpuWatchWakes, __ATOMIC_RELAXED), __atomic_load_n(&gGpuWatchTimeouts, __ATOMIC_RELAXED),
        __atomic_load_n(&gGpuFencePollTicks, __ATOMIC_RELAXED));
    return SYSCTL_OUT(req, report, n + 1);
}

static inline uint64_t ticketNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

static int frameInfoPhaseSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *phase = static_cast<int32_t *>(arg);
    int value = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gopframeinfo::validPhaseUs(value))
        return EINVAL;
    __atomic_store_n(phase, value, __ATOMIC_RELEASE);
    return 0;
}

static int frameInfoSendSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *send = static_cast<uint32_t *>(arg);
    int value = static_cast<int>(__atomic_load_n(send, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gopframeinfo::validSend(value))
        return EINVAL;
    const uint32_t before = __atomic_exchange_n(send, static_cast<uint32_t>(value), __ATOMIC_ACQ_REL);
    if (before != static_cast<uint32_t>(value))
        IOLog("NativeGopDisplay: frame info: machdep.native_gop_frame_info_send %u -> %d (%s)\n", before, value,
               value ? "each new-surface flip reports its latch" : "no time sent: the heartbeat free-runs");
    return 0;
}

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

// The ADT node under the nub (the AppleParavirtGPU nub is the provider, its provider the /arm-io node).
static IORegistryEntry *adtNode(IOService *provider)
{
    return provider ? provider->getProvider() : nullptr;
}

static bool adtNumber(IORegistryEntry *node, const char *key, uint64_t *value)
{
    OSData *data = node ? OSDynamicCast(OSData, node->getProperty(key)) : nullptr;
    if (!data || (data->getLength() != 4 && data->getLength() != 8))
        return false;
    *value = data->getLength() == 4 ? *static_cast<const uint32_t *>(data->getBytesNoCopy())
                                    : *static_cast<const uint64_t *>(data->getBytesNoCopy());
    return true;
}

// D6's boot arguments as one configuration (package/PianoDp/DpFake.h): armed only with piano-dp >= 1 and piano-dp-fake=S or
// piano-dp-fake-boot=1.
static pianodpd::Stream dpStreamFromBootArgs()
{
    return pianodpd::streamProfile([](const char *key, uint32_t fallback) {
        uint32_t value = fallback;
        return PE_parse_boot_argn(key, &value, sizeof(value)) ? value : fallback;
    });
}

static bool physicalDpFromBootArgs()
{
    return NATIVE_GOP_IOMFB_ABI == 2 && dpStreamFromBootArgs() == pianodpd::Stream::desktop;
}

static pianodp::FakeConfig fakeFromBootArgs()
{
    pianodp::FakeArgs a;
    a.dp = pianoboot::kDefaultDpLevel;
    PE_parse_boot_argn("piano-dp", &a.dp, sizeof(a.dp));
    PE_parse_boot_argn("piano-dp-fake", &a.plug, sizeof(a.plug));
    PE_parse_boot_argn("piano-dp-fake-boot", &a.boot, sizeof(a.boot));
    PE_parse_boot_argn("piano-dp-fake-unplug", &a.unplug, sizeof(a.unplug));
    PE_parse_boot_argn("piano-dp-fake-cycles", &a.cycles, sizeof(a.cycles));
    PE_parse_boot_argn("piano-dp-fake-primary", &a.primary, sizeof(a.primary));
    char mode[32] = {}, mm[32] = {};
    if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof(mode)))
        a.mode = mode;
    if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof(mm)))
        a.mm = mm;
    return pianodp::fakeConfig(a);
}

// Whether this display takes the nub: the ADT node's native-gop-display marker (configs/k27-gop-display.toml, only in the ADT made with
// make-piano-adt.py --gop-display) says yes, boot-arg native-gop-display overrides it (0: leave the nub to another display driver,
// 1: take it), and never when an /arm-io/virtio-gpu exists.
IOService *NativeGopDisplay::probe(IOService *provider, SInt32 *score)
{
    // D6's personality (NativeGopDisplayExternal) is probed on every boot: silent and refused without its arguments.
    OSString *role = OSDynamicCast(OSString, getProperty("NativeGopDisplayRole"));
    fPhysical = role && role->isEqualTo("piano-dp-physical");
    fExternal = fPhysical || (role && role->isEqualTo("piano-dp-fake"));
    if (fPhysical) {
        if (!physicalDpFromBootArgs())
            return nullptr;
        fFake.width = pianodp::kTest1080p60.horizontal.active;
        fFake.height = pianodp::kTest1080p60.vertical.active;
        fFake.hz = 60;
    } else if (fExternal) {
        fFake = fakeFromBootArgs();
        if (!fFake.armed)
            return nullptr;
    }
    IORegistryEntry *node = adtNode(provider);
    uint64_t marker = 0;
    unsigned enabled = adtNumber(node, "native-gop-display", &marker) && marker;
    PE_parse_boot_argn("native-gop-display", &enabled, sizeof(enabled));
    IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
    const char *refusal = virtio ? "a virtio-gpu is present (the VM): DroidVMDisplay's display takes the nub"
                        : !enabled ? (marker ? "off (boot-arg native-gop-display=0): DroidVMDisplay's display takes the nub"
                                             : "the nub's ADT node is not marked native-gop-display: DroidVMDisplay's display takes the nub")
                        : nullptr;
    OSSafeReleaseNULL(virtio);
    GOPLOG("probe on %s (ADT %s): %s\n", provider ? provider->getName() : "?", node ? node->getName() : "?",
          refusal ? refusal : "taking it");
    if (refusal)
        return nullptr;
    return IOMobileFramebufferLegacy::probe(provider, score);
}

// The boot framebuffer: PE_state.video (DarwinBoot's boot_args Video, the GOP). The ADT node may describe it too (framebuffer-*):
// a mismatch is logged, and the ADT's description stands in only when the platform has no console info at all.
bool NativeGopDisplay::readFramebuffer()
{
    IORegistryEntry *node = adtNode(getProvider());
    uint64_t base = 0, width = 0, height = 0, stride = 0, size = 0;
    const bool described = adtNumber(node, "framebuffer-base", &base) && adtNumber(node, "framebuffer-width", &width) &&
                           adtNumber(node, "framebuffer-height", &height) && adtNumber(node, "framebuffer-stride", &stride);
    adtNumber(node, "framebuffer-size", &size);
    memset(&fVideo, 0, sizeof(fVideo));
    if (getPlatform()->getConsoleInfo(&fVideo) == kIOReturnSuccess && fVideo.v_baseAddr) {
        fVideoPhys = fVideo.v_baseAddr & ~3UL;
        GOPLOG("boot framebuffer %#llx %lux%lu row %lu depth %lu\n", fVideoPhys, fVideo.v_width, fVideo.v_height,
              fVideo.v_rowBytes, fVideo.v_depth);
        if (described && (base != fVideoPhys || width != fVideo.v_width || height != fVideo.v_height || stride != fVideo.v_rowBytes))
            GOPLOG("the ADT describes %#llx %llux%llu row %llu instead; the boot framebuffer stands\n", base, width,
                  height, stride);
    } else if (described) {
        GOPLOG("no console info; the ADT's framebuffer %#llx %llux%llu row %llu\n", base, width, height, stride);
        fVideoPhys = base;
        fVideo.v_baseAddr = base;
        fVideo.v_width = width;
        fVideo.v_height = height;
        fVideo.v_rowBytes = stride;
        fVideo.v_depth = 32;
    } else {
        GOPLOG("no boot framebuffer (no console info, no ADT framebuffer-* description)\n");
        return false;
    }
    if (fVideo.v_depth != 32 || !fVideo.v_width || !fVideo.v_height || fVideo.v_width > 16384 || fVideo.v_height > 16384 ||
        fVideo.v_rowBytes < fVideo.v_width * 4 || fVideo.v_rowBytes > UINT64_MAX / fVideo.v_height) {
        GOPLOG("unusable framebuffer: depth %lu, %lux%lu row %lu (needs 32-bit linear)\n", fVideo.v_depth,
              fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes);
        return false;
    }
    if (size && fVideo.v_rowBytes * fVideo.v_height > size)
        GOPLOG("the framebuffer (%lu bytes) is larger than the ADT's region (%llu bytes)\n",
              fVideo.v_rowBytes * fVideo.v_height, size);
    return true;
}

// Eight vertical bars, white yellow cyan green magenta red blue black (boot-arg native-gop-display-bars=1): the channel order checks.
void NativeGopDisplay::drawBars()
{
    static const uint32_t colors[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = colors[x * 8 / fVideo.v_width];
    }
}

// ---- piano-dark-idle (2026-11-29): the owner's block and sysctls (../include/PianoDarkIdle.h; PianoPowerContract.h pianopower::DarkIdle)
namespace {
pianodark::Block gDarkIdle;              // handed to the drivers by "PianoDarkIdleBlock"; never freed (the panel's instance lives for the boot)
NativeGopDisplay *gDarkIdleService;      // the panel's instance, for the sysctl's messages
struct {
    bool enabled, holding;
    uint64_t held, flushed, dropped, dispatched;
} gSwapInfoStats;   // panel only, written under the framebuffer gate, sampled by the state sysctl
bool gSwapInfoAbiLogged;
struct sysctl_oid gDarkIdleOids[2];
bool gDarkIdleOidsRegistered;
uint32_t gDarkIdleLitLogs;
// The block's clock (the drivers' pianopower::darkIdleNowUs): uptime in microseconds.
uint64_t pianopowerNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

int darkIdleMaskSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = int(pianodark::load(gDarkIdle.mask));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!kauth_cred_issuser(kauth_cred_get()))
        return EPERM;
    if (value < 0 || value > int(pianodark::kBitsAll))
        return EINVAL;
    const uint32_t old = pianodark::load(gDarkIdle.mask);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const bool message = pianodark::ownerSetMask(gDarkIdle, uint32_t(value), ns / 1000000);
    IOLog("NativeGopDisplay: machdep.piano_dark_idle=%d (was %u): display %s, bits display %u gpu %u cpu %u pollers %u\n", value, old,
          pianodark::load(gDarkIdle.dark) ? "dark" : "lit", value & 1, (value >> 1) & 1, (value >> 2) & 1, (value >> 3) & 1);
    if (message && gDarkIdleService)
        gDarkIdleService->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
    return 0;
}

int darkIdleStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    constexpr size_t kCap = 4096;
    char *text = static_cast<char *>(IOMallocData(kCap));
    if (!text)
        return ENOMEM;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    size_t n = 0;
    if (!pianodark::valid(&gDarkIdle))
        n = size_t(snprintf(text, kCap, "mask=0 owner=absent"));
    else
        n = pianodark::stateLine(gDarkIdle, ns / 1000000, text, kCap);
    pianodark::appendf(text, kCap, n, " swapinfo_abi=%u swapinfo_hold=%u swapinfo_holding=%u swapinfo_held=%llu"
                       " swapinfo_flushed=%llu swapinfo_dropped=%llu swapinfo_dispatched=%llu",
                       unsigned(NATIVE_GOP_IOMFB_ABI), unsigned(__atomic_load_n(&gSwapInfoStats.enabled, __ATOMIC_RELAXED)),
                       unsigned(__atomic_load_n(&gSwapInfoStats.holding, __ATOMIC_RELAXED)),
                       __atomic_load_n(&gSwapInfoStats.held, __ATOMIC_RELAXED), __atomic_load_n(&gSwapInfoStats.flushed, __ATOMIC_RELAXED),
                       __atomic_load_n(&gSwapInfoStats.dropped, __ATOMIC_RELAXED),
                       __atomic_load_n(&gSwapInfoStats.dispatched, __ATOMIC_RELAXED));
    const int err = SYSCTL_OUT(req, text, n + 1);
    IOFreeData(text, kCap);
    return err;
}

void registerDarkIdleSysctls()
{
    if (gDarkIdleOidsRegistered)
        return;
    gDarkIdleOidsRegistered = true;
    struct sysctl_oid &m = gDarkIdleOids[0];
    m.oid_parent = &sysctl__machdep_children;
    m.oid_number = OID_AUTO;
    m.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    m.oid_name = "piano_dark_idle";
    m.oid_handler = darkIdleMaskSysctl;
    m.oid_fmt = "I";
    m.oid_descr = "piano-dark-idle bits (root): 1 display 10 Hz dark, 2 GPU slumber + dark DDR floor, 4 CPU floors/tick, 8 pollers/links; 0 off";
    m.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&m);
    struct sysctl_oid &s = gDarkIdleOids[1];
    s.oid_parent = &sysctl__machdep_children;
    s.oid_number = OID_AUTO;
    s.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    s.oid_name = "piano_dark_idle_state";
    s.oid_handler = darkIdleStateSysctl;
    s.oid_fmt = "A";
    s.oid_descr = "piano-dark-idle: per bit armed/active/transitions/last change, per driver its phase, counters and what it did (read only)";
    s.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&s);
}
}  // namespace

IOReturn NativeGopDisplay::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fWakeFrameSync && name && name->isEqualTo(pianowakeframe::kFunction) && p1) {
        const uint64_t drawAt = __atomic_load_n(&fWakeFrameAt, __ATOMIC_ACQUIRE);
        const uint64_t offAt = __atomic_load_n(&fWakeFrameOffAt, __ATOMIC_ACQUIRE);
        *static_cast<uint64_t *>(p1) = drawAt > offAt ? drawAt : 0;
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("PianoDarkIdleBlock")) {
        if (!fDarkIdleOwner || !p1)
            return kIOReturnUnsupported;
        *static_cast<pianodark::Block **>(p1) = &gDarkIdle;
        return kIOReturnSuccess;
    }
    return IOMobileFramebufferLegacy::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

// The display-power message went off (after the backlight is dark, or with it): the block's `dark`, and a message when a bit became
// active (the drivers take their dark branches on their own threads). Before the panel's first real display-on the off is the boot's
// "not yet taken by WindowServer" (the same PianoBacklight ignores, Ktz8866.h): piano-dark-idle stays lit around the boot screen.
void NativeGopDisplay::darkIdleDark()
{
    if (!fDarkIdleOwner)
        return;
    if (!pianodark::load(gDarkIdle.seenFirstOn)) {
        GOPLOG("display off before the first display-on: piano-dark-idle stays lit (the boot screen stays lit; "
               "machdep.piano_dark_idle_state first_on)\n");
        return;
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    if (pianodark::ownerDark(gDarkIdle, ns / 1000000))
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
}

// The pre-lit point: before PianoDpu's display-on call (its up-switch) and before the backlight. `dark` cleared, the dark slots
// recalled and messaged, then a wait of kLitWaitMs at most for every one but PianoDpu's (which follows in dpuIdleDisplay). Nothing
// dark: nothing messaged, no wait.
void NativeGopDisplay::darkIdleLit()
{
    if (!fDarkIdleOwner)
        return;
    const uint64_t t0 = pianopowerNowUs();
    uint32_t gen = 0, moved = 0;
    const uint32_t wait = pianodark::ownerLitBegin(gDarkIdle, t0, &gen, &moved);
    if (!moved)
        return;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
    uint32_t left = pianodark::ownerLitPending(gDarkIdle, wait);
    while (left && pianopowerNowUs() - t0 < uint64_t(pianodark::kLitWaitMs) * 1000) {
        IOSleep(1);
        left = pianodark::ownerLitPending(gDarkIdle, wait);
    }
    const uint64_t us = pianopowerNowUs() - t0;
    pianodark::ownerLitEnd(gDarkIdle, uint32_t(us), left);
    if (left || ++gDarkIdleLitLogs <= 8 || gDarkIdleLitLogs % 100 == 0)
        GOPLOG("display on: piano-dark-idle: drivers back at their lit state in %llu us%s (slots %#x, %s %#x; lit %u)\n",
               (unsigned long long)us, left ? ", NOT ALL within the wait" : "", wait, left ? "still dark" : "dpu follows", left ? left : moved & ~wait,
               gen);
}

// The internal panel has one IOKit provider. Keep its counters across a failed
// candidate's detach so the replacement instance and the operator see the first result.
namespace {
struct InitialModeStats {
    unsigned verified, fallback, firmware, retries, failed;
} gInitialMode;
uint64_t gRetriedPanel;
void countInitial(unsigned &counter) { __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED); }
int initialModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char text[160];
    const auto read = [](const unsigned &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); };
    const int n = snprintf(text, sizeof text, "verified=%u fallback=%u firmware=%u start_retries=%u start_failed=%u",
        read(gInitialMode.verified), read(gInitialMode.fallback), read(gInitialMode.firmware),
        read(gInitialMode.retries), read(gInitialMode.failed));
    return SYSCTL_OUT(req, text, n + 1);
}
void registerInitialModeSysctl()
{
    static struct sysctl_oid oid;
    if (oid.oid_name) return;
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "piano_dpu_initial_mode";
    oid.oid_handler = initialModeSysctl;
    oid.oid_fmt = "A";
    oid.oid_descr = "Internal panel initial mode decisions and whole-start retries";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}
}

bool NativeGopDisplay::start(IOService *provider)
{
    if (!fExternal) registerInitialModeSysctl();
    if (startOnce(provider)) {
        if (!fExternal) __atomic_store_n(&gRetriedPanel, 0ull, __ATOMIC_RELAXED);
        return true;
    }
    releaseStartupOwners();
    releaseDisplayResources();
    if (!fExternal) {
        // The family owns private registration state. XNU detaches this failed candidate
        // and processes the provider's new matching pass with a freshly allocated instance.
        const uint64_t nub = provider->getRegistryEntryID();
        if (__atomic_exchange_n(&gRetriedPanel, nub, __ATOMIC_RELAXED) != nub) {
            countInitial(gInitialMode.retries);
            GOPLOG("ERROR internal panel start failed; retrying the whole start in 250 ms\n");
            IOSleep(250);
            provider->registerService(kIOServiceAsynchronous);
        } else {
            countInitial(gInitialMode.failed);
            GOPLOG("ERROR INTERNAL PANEL OFFLINE: whole-start recovery exhausted\n");
        }
    }
    return false;
}

bool NativeGopDisplay::startOnce(IOService *provider)
{
    IORegistryEntry *node = adtNode(provider);
    GOPLOG("start on %s (ADT %s)\n", provider->getName(), node ? node->getName() : "?");
    uint64_t number = 0;
    fRefreshHz = adtNumber(node, "refresh-hz", &number) ? static_cast<uint32_t>(number) : 60;
    uint32_t contract = 0;
    PE_parse_boot_argn("native-gop-display-120", &contract, sizeof(contract));
    fRefreshContract = contract == 1 && !fExternal;   // D6's second display keeps its own timing (fFake.hz)
    if (fRefreshContract)
        fRefreshHz = 120;
    PE_parse_boot_argn("native-gop-display-hz", &fRefreshHz, sizeof(fRefreshHz));
    if (fRefreshHz < 30 || fRefreshHz > 240)
        fRefreshHz = 60;
    uint32_t modes = 120;   // governed default: the absent fallback is the M3 120 Hz profile the installed line gave; explicit 0 stays off
    PE_parse_boot_argn("piano-dpu-modes", &modes, sizeof(modes));
    fDpuModeHz = fExternal ? 0 : pianodpu::modes::bootModeHz(modes);
    uint32_t builtin = 1;   // governed default on: the token leaves the line; an explicit =0 still turns it off
    PE_parse_boot_argn("native-gop-display-builtin", &builtin, sizeof(builtin));
    fBuiltin = builtin == 1 && !fExternal;   // D6's second display stays external
    uint32_t dynamicRefresh = 0;   // the built-in panel has all its rates, whatever an older installation's boot line still says
    if (fBuiltin || !PE_parse_boot_argn("piano-dpu-dyn-refresh", &dynamicRefresh, sizeof(dynamicRefresh)))
        dynamicRefresh = fBuiltin ? 1 : 0;
    fWidthMM = adtNumber(node, "panel-width-mm", &number) ? static_cast<uint32_t>(number) : 239;
    fHeightMM = adtNumber(node, "panel-height-mm", &number) ? static_cast<uint32_t>(number) : 163;
    [&]() __attribute__((noinline)) {
        char mm[32] = {};
        if (PE_parse_boot_arg_str("native-gop-display-mm", mm, sizeof(mm))) {
            uint32_t w = 0, h = 0;
            const char *c = mm;
            while (*c >= '0' && *c <= '9')
                w = w * 10 + uint32_t(*c++ - '0');
            if (*c == 'x')
                for (++c; *c >= '0' && *c <= '9';)
                    h = h * 10 + uint32_t(*c++ - '0');
            if (w >= 50 && w <= 2000 && h >= 50 && h <= 2000) {
                fWidthMM = w;
                fHeightMM = h;
            }
        }
    }();
    if (fWidthMM < 50 || fWidthMM > 2000 || fHeightMM < 50 || fHeightMM > 2000) {
        fWidthMM = 239;
        fHeightMM = 163;
    }
    // native-gop-display-refresh: 0 none, 1 (default) all six after a frame no fence covered and only the last after one it did,
    // 2 all six after every frame (the default before 2026-11-12).
    fRefreshPolicy = gopcompose::kRefreshUncovered;
    PE_parse_boot_argn("native-gop-display-refresh", &fRefreshPolicy, sizeof(fRefreshPolicy));
    if (fRefreshPolicy > gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    // native-gop-display-defer: 0 a swap completes at once (before 2026-11-12), 1 at once unless the copy thread reads a surface it
    // takes off the screen, 2 (default) once its own job is done (flip mode's rule): a surface goes back to WindowServer only after
    // the copy of the frame that replaced it.
    fDefer = gopcompose::kDeferAlways;
    PE_parse_boot_argn("native-gop-display-defer", &fDefer, sizeof(fDefer));
    if (fDefer > gopcompose::kDeferAlways)
        fDefer = gopcompose::kDeferAlways;
    // native-gop-display-cursor: 0 layer 1 (the cursor) not drawn (before 2026-11-12), 1 (default) its glyph rectangle blended at the
    // layer's origin, 2 the whole cursor surface (should IOSurface's extents ever be wrong).
    fCursorMode = 1;
    PE_parse_boot_argn("native-gop-display-cursor", &fCursorMode, sizeof(fCursorMode));
    fGpuFenceWaitMs = 1000;
    PE_parse_boot_argn("native-gop-display-gpu-fence-ms", &fGpuFenceWaitMs, sizeof(fGpuFenceWaitMs));
    if (fGpuFenceWaitMs < 10 || fGpuFenceWaitMs > 10000)
        fGpuFenceWaitMs = 1000;
    fThumbPeriod = 30;
    PE_parse_boot_argn("native-gop-display-thumb", &fThumbPeriod, sizeof(fThumbPeriod));
    fThumbLimit = 3;   // the console ring is 7 MiB and a thumbnail is about 3 KB: a few say what the panel showed
    PE_parse_boot_argn("native-gop-display-thumbs", &fThumbLimit, sizeof(fThumbLimit));
    [&]() __attribute__((noinline)) {
        unsigned gpuFence = 1;
        PE_parse_boot_argn("native-gop-display-gpu-fence", &gpuFence, sizeof(gpuFence));
        fGpuFences = gpuFence != 0;
        uint32_t timedPresent = 2;
        if (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal)
            PE_parse_boot_argn("native-gop-display-timed-present", &timedPresent, sizeof(timedPresent));
        fTimedEstimate = timedPresent == 2;
        fTimedPresent = timedPresent == 1 || fTimedEstimate;
        fGpuFenceSymbol = OSSymbol::withCStringNoCopy("native-adreno-fences");
        if (!__atomic_load_n(&gSurfaceFenceSymbol, __ATOMIC_ACQUIRE)) {
            const OSSymbol *surfaceFence = OSSymbol::withCStringNoCopy("native-adreno-surface-fences-v2");
            const OSSymbol *expected = nullptr;
            if (surfaceFence && !__atomic_compare_exchange_n(&gSurfaceFenceSymbol, &expected, surfaceFence, false, __ATOMIC_ACQ_REL,
                                                             __ATOMIC_ACQUIRE))
                surfaceFence->release();
        }
        if (!__atomic_load_n(&gScanoutSymbol, __ATOMIC_ACQUIRE)) {
            const OSSymbol *scanout = OSSymbol::withCStringNoCopy("native-adreno-scanout");
            const OSSymbol *expected = nullptr;
            if (scanout && !__atomic_compare_exchange_n(&gScanoutSymbol, &expected, scanout, false, __ATOMIC_ACQ_REL,
                                                        __ATOMIC_ACQUIRE))
                scanout->release();
        }
        if (!__atomic_load_n(&gGpuFrameSymbol, __ATOMIC_ACQUIRE)) {
            const OSSymbol *frame = OSSymbol::withCStringNoCopy(kPianoGpuFrameFunction);
            const OSSymbol *expected = nullptr;
            if (frame && !__atomic_compare_exchange_n(&gGpuFrameSymbol, &expected, frame, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                frame->release();
        }
        // gpu-gap A (20261130-ui-perf/ANALYSIS.md): the fence wait blocks on PianoA830's completion event, the 1 ms poll as
        // the bounded timeout; the GPU answers "native-adreno-fence-event-wait" (always, since W-025 removed its switch).
        fGpuFenceEventSymbol = OSSymbol::withCStringNoCopy("native-adreno-fence-event-wait");
        fCopyThreads = gopcopy::kMaxWorkers;
        PE_parse_boot_argn("native-gop-display-copy-threads", &fCopyThreads, sizeof(fCopyThreads));
        if (fCopyThreads < 1 || fCopyThreads > gopcopy::kMaxWorkers)
            fCopyThreads = gopcopy::kMaxWorkers;
        if (!fExternal) {
            __atomic_store_n(&gCopyThreads, fCopyThreads, __ATOMIC_RELEASE);
            registerNativeGopCopyThreadsSysctl();
            fCopyThreadsSysctl = true;
        }
    }();
    if (fExternal) {   // D6: its own timing and size; nothing scans the RAM surface, so no refresh copies; none of the panel's callouts
        fRefreshHz = fFake.hz;
        fWidthMM = fFake.widthMm;
        fHeightMM = fFake.heightMm;
        fRefreshPolicy = gopcompose::kRefreshOff;
        if (!fPhysical) GOPLOG("D6 (piano-dp-fake): a second display %ux%u@%u, %ux%u mm, primary %u, %s; RAM-backed, no hardware touched%s%s\n",
               fFake.width, fFake.height, fFake.hz, fFake.widthMm, fFake.heightMm, fFake.primary,
               fFake.atBoot ? "connected from its start" : "disconnected until its plug timer", *fFake.note ? "; " : "", fFake.note);
        // Other drivers find the panel's display by class (PianoBacklight, PianoKeyboard, PianoPolicy, PianoSensors, PianoTouch);
        // with two instances that lookup may return this one. It publishes no display power, and D6's images run none of them.
        GOPLOG("D6: drivers that look NativeGopDisplay up by class may find this instance: test it without them\n");
    }
    // The display power's capability for its readers (docs/policy.md 5.6), before the service registers: each change of
    // piano-display-power is messaged, so PianoPolicy (and any other reader) needs no polling. D6's instance publishes neither.
    if (!fExternal)
        setProperty("piano-display-power-messages", true);
    if (!fExternal) {
        uint32_t swapInfoHold = 1;
        PE_parse_boot_argn("piano-gop-swapinfo-hold", &swapInfoHold, sizeof(swapInfoHold));
        fSwapInfoHoldEnabled = swapInfoHold && gopswapinfo::kHoldsABI(NATIVE_GOP_IOMFB_ABI);
        if (swapInfoHold && !fSwapInfoHoldEnabled && !__atomic_exchange_n(&gSwapInfoAbiLogged, true, __ATOMIC_RELAXED))
            GOPLOG("piano-gop-swapinfo-hold unavailable on IOMFB ABI %u\n", unsigned(NATIVE_GOP_IOMFB_ABI));
    }
    // piano-dark-idle (2026-11-29): the panel's first instance owns the mode (the block, the boot argument, the two sysctls), before the
    // service registers, so the drivers' DarkIdle finds the block at the publication.
    if (!fExternal && !gDarkIdleService) {
        uint32_t darkIdle = 15;
        PE_parse_boot_argn("piano-dark-idle", &darkIdle, sizeof(darkIdle));
        if (!pianodark::valid(&gDarkIdle)) pianodark::init(gDarkIdle, darkIdle);
        gDarkIdleService = this;
        fDarkIdleOwner = true;
        __atomic_store_n(&gSwapInfoStats.enabled, fSwapInfoHoldEnabled, __ATOMIC_RELAXED);
        __atomic_store_n(&gSwapInfoStats.holding, false, __ATOMIC_RELAXED);
        registerDarkIdleSysctls();
        GOPLOG("piano-dark-idle=%u: the display-off mode (machdep.piano_dark_idle, _state; bits 1 display, 2 GPU, 4 CPU, 8 pollers)\n",
               pianodark::load(gDarkIdle.mask));
    }
    // Damage copies (2026-11-12, §5c): native-gop-display-damage=0 brings back every frame copied whole and, unless
    // native-gop-display-vbl says otherwise, the 60 Hz tick while the display is on.
    fDamageMode = 1;
    PE_parse_boot_argn("native-gop-display-damage", &fDamageMode, sizeof(fDamageMode));
    if (fDamageMode > 1)
        fDamageMode = 1;
    if (fExternal)   // D6's RAM surface: nothing scans it, nothing to save
        fDamageMode = 0;
    fPipe.damage = fDamageMode != 0;
    fDamageFullS = 10;
    PE_parse_boot_argn("native-gop-display-damage-full", &fDamageFullS, sizeof(fDamageFullS));
    if (fDamageFullS > 3600)
        fDamageFullS = 10;
    fAuditState = 0x9e3779b9u;
    unsigned vbl = fDamageMode ? 2 : 1;
    PE_parse_boot_argn("native-gop-display-vbl", &vbl, sizeof(vbl));
    fVblDarkStop = vbl != 0 && !fExternal;
    fVblIdleStop = vbl >= 2 && !fExternal;
    unsigned backlight = pianoboot::kDefaultBacklightLevel;
    PE_parse_boot_argn("piano-backlight", &backlight, sizeof(backlight));
    fBacklightCallout = backlight >= 2 && !fExternal;
    unsigned wakeFrameSync = 1;
    PE_parse_boot_argn(pianowakeframe::kSwitch, &wakeFrameSync, sizeof(wakeFrameSync));
    fWakeFrameSync = fBacklightCallout && wakeFrameSync == 1;
    if (fWakeFrameSync)
        setProperty(pianowakeframe::kSwitch, true);
    unsigned colorLog = 0;
    PE_parse_boot_argn("native-gop-display-color-log", &colorLog, sizeof(colorLog));
    unsigned nightShift = 1;   // governed default on: the token leaves the line; an explicit =0 still turns it off
    PE_parse_boot_argn("native-gop-display-night-shift", &nightShift, sizeof(nightShift));
    fDpuNightShift = gopcolor::nightShiftEnabled(nightShift, fExternal);
    fColorLog = (colorLog == 1 && !fExternal) || fDpuNightShift;
    fDpuPcc = fDpuNightShift ? 1u : 0u;
    if (!fExternal)
        PE_parse_boot_argn("piano-dpu-pcc", &fDpuPcc, sizeof(fDpuPcc));
    if (fDpuNightShift) {
        GOPLOG("night shift: set_matrix (slot 309, location 9) and setBrightnessCorrection (slot 314) routed to PianoDpu\n");
    } else if (fColorLog)
        GOPLOG("color log: set_matrix (slot 309) and setBrightnessCorrection (slot 314) logged, then answered unsupported as the "
               "family does (native-gop-display-color-log=1; nothing applied)\n");
    unsigned dpuPanel = 1;   // PianoDpu coordinates light sleep with the dark display slot.
    PE_parse_boot_argn("piano-dpu-panel", &dpuPanel, sizeof(dpuPanel));
    fDpuPanel = dpuPanel != 0 && !fExternal;
    if (fDpuPanel) {
        unsigned touch = pianoboot::kDefaultTouchLevel;
        PE_parse_boot_argn("piano-touch", &touch, sizeof(touch));
        fPanelWantsTouch = touch != 0;
    }
    char dpuRefresh[16] = {};
    fDpuSwaps = !fExternal && PE_parse_boot_arg_str("piano-dpu-refresh", dpuRefresh, sizeof(dpuRefresh)) && !strcmp(dpuRefresh, "auto");
    if (!fExternal && !fPhysical)
        fDpuActivitySymbol = OSSymbol::withCStringNoCopy("PianoDpuActivity");
    // The dark worker remains a 120 Hz profile client. AVR runs under all lit modes.
    fDpuIdle = !fExternal && fDpuModeHz == pianodpu::modes::kInheritedModeHz;
    if (fDpuIdle)
        fDpuIdleDisplaySymbol = OSSymbol::withCStringNoCopy("PianoDpuIdleDisplay");
    if (fDpuPcc || fDpuPanel || fDpuSwaps || fDpuIdle) {
        fDpuSwapSymbol = OSSymbol::withCStringNoCopy("PianoDpuSwap");
        GOPLOG("PianoDpu callouts:%s%s%s%s\n", fDpuPcc ? " colour matrices, ColorSync's ICC blocks (piano-dpu-pcc)" : "",
              fDpuPanel ? " display power (piano-dpu-panel)" : "", fDpuSwaps ? " frames shown (piano-dpu-refresh=auto)" : "",
              fDpuIdle ? " swaps and display power for the idle refresh (piano-dpu-modes=120)" : "");
    }
    GOPLOG("parallel row copy: %u workers (native-gop-display-copy-threads), runtime sysctl machdep.native_gop_display_copy_threads (1..6)\n",
           fCopyThreads);
    // Offer internal frames to PianoDpu when its profile serves flips.
    [&]() __attribute__((noinline)) {
        unsigned dpuLevel = pianoboot::kDefaultDpuLevel, dpuFlip = 4;   // PianoDpu defaults to serving flips
        PE_parse_boot_argn("piano-dpu", &dpuLevel, sizeof(dpuLevel));
        PE_parse_boot_argn("piano-dpu-flip", &dpuFlip, sizeof(dpuFlip));
        const bool flip = dpuLevel >= 2 && dpuFlip >= 4 && !fExternal;
        unsigned directScanout = kPianoDpuDirectDefault;
        PE_parse_boot_argn("piano-dpu-direct-scanout", &directScanout, sizeof(directScanout));
        fDirectEnabled = flip && pianoDpuDirectEnabled(directScanout, fDpuSwaps, !fBuiltin && dynamicRefresh == 1);
        fPairRequested = gopmodes::wantsPair(dynamicRefresh, NATIVE_GOP_IOMFB_ABI, fExternal, fDpuModeHz, fBuiltin, fDirectEnabled);
        if (dynamicRefresh == 1 && !fExternal && !fPairRequested)
            GOPLOG("dynamic refresh requires ABI 2 and piano-dpu-modes=120\n");
        fFlipMode = flip;
        if (fFlipMode) {
            fDpuFlipSymbol = OSSymbol::withCString(kPianoDpuFlipFunction);
            fFlipMode = fDpuFlipSymbol != nullptr;
            fDirectEnabled &= fFlipMode;
            fDefer = gopcompose::kDeferAlways;
            GOPLOG("flip mode: each frame offered to PianoDpu (piano-dpu=2 piano-dpu-flip=4), "
                   "with composition fallback; a swap completes once on the panel\n");
            unsigned lossless = 1;   // governed default on: the token leaves the line; an explicit =0 still disables, the sysctl still overrides
            PE_parse_boot_argn("native-gop-display-flip-lossless", &lossless, sizeof(lossless));
            __atomic_store_n(&gFlipLossless, lossless ? 1u : 0u, __ATOMIC_RELEASE);
            unsigned compressed = 1;   // pad1 Batch D 2026-12-27: an explicit =0 restores rows, the sysctl still overrides
            PE_parse_boot_argn("native-gop-display-flip-compressed", &compressed, sizeof(compressed));
            goptiles::desktop.want(compressed != 0);
            if (lossless)
                GOPLOG("flip mode: '&BGA' plane-0 flips enabled (native-gop-display-flip-lossless=1) for linear BGRA storage\n");
            if (fFlipMode) {
                registerCursorPlaneSysctl();
                registerFlipLosslessSysctl();
                GOPLOG("flip mode: machdep.native_gop_flip_lossless=%u (root writes 0/1: copied or flipped '&BGA' frames)\n", lossless ? 1u : 0u);
            }
        }
        if (fPhysical) {
            // Its frames are WindowServer's own surfaces, flipped once their producer is done: nothing to copy again.
            fDefer = gopcompose::kDeferAlways;
            fRefreshPolicy = gopcompose::kRefreshOff;
            fThumbPeriod = 0;
            fDpuFlipSymbol = OSSymbol::withCString(kPianoDpuFlipFunction);
        }
        unsigned scaler = 1;
        PE_parse_boot_argn("piano-dpu-scaler", &scaler, sizeof(scaler));
        fScalerEnabled = fFlipMode && pianoDpuScalerEnabled(scaler);
    }();
    static const char *const deferNames[3] = {"at once (native-gop-display-defer=0)",
                                              "at once unless the copy thread reads a surface it takes off the screen",
                                              "once its frame or cursor is on the panel"};
    static const char *const refreshNames[3] = {"none", "after frames no GPU fence covered (the last only after covered ones)",
                                                "after every frame"};
    GOPLOG("composition: layer 0 the frame, layer 1 the cursor %s; a swap completes %s; refresh copies %s; a frame is copied only "
           "once the GPU retired its fence (hang guard %u ms)\n",
           fCursorMode == 0 ? "not drawn (native-gop-display-cursor=0)" : fCursorMode == 2 ? "blended, its whole surface" :
                                                                                            "blended (its glyph rectangle, straight alpha)",
           deferNames[fDefer], refreshNames[fRefreshPolicy], fGpuFenceWaitMs);
    if (fDamageMode)
        GOPLOG("damage: a fence-covered frame whose swap names its dirty region recomposes only that region and the cursor's (its "
               "refreshes what was drawn since the last whole one); %u panel pixels outside it are checked after each, one that "
               "differs turns damage off for the boot; the whole panel again every %u s while frames come%s; the VBL tick %s "
               "(native-gop-display-damage=0: every frame whole, as before)\n", gopcompose::kAuditPoints, fDamageFullS,
               fDamageFullS ? "" : " (0: never)", fVblIdleStop ? "stops while nothing moves" : "runs while the display is on");
    else if (!fExternal)
        GOPLOG("damage copies off (native-gop-display-damage=0): every frame composed whole; the VBL tick %s\n",
               fVblIdleStop ? "stops while nothing moves (native-gop-display-vbl=2)" : "runs while the display is on");
    if (fExternal) {
        if (!setupRamSurface()) {
            provider->setProperty("DisplayPortCount", 1ULL, 32);   // WindowServer then waits for the panel alone
            GOPLOG("not published: the nub reports 1 display port again\n");
            return false;
        }
    } else {
        if (!readFramebuffer())
            return false;
        uint64_t base = 0, size = 0;
        // The scaler reuses the ABL boot framebuffer. GOP and the ADT must agree on its reserved range.
        fScalerEnabled = fScalerEnabled && fVideoPhys == pianodpu::kSplash && fVideo.v_width == pianodpu::kPanelWidth &&
                          fVideo.v_height == pianodpu::kPanelHeight && fVideo.v_rowBytes == pianodpu::kSplashStride &&
                          adtNumber(node, "framebuffer-base", &base) && base == fVideoPhys &&
                          adtNumber(node, "framebuffer-size", &size) && size == pianodpu::kSplashBytes &&
                          pianoram::firmwareReserved(base, size, pianoram::managedPageNumber);
        const uint64_t visible = fVideo.v_rowBytes * fVideo.v_height;
        const uint64_t padded = (visible + PAGE_MASK) & ~uint64_t(PAGE_MASK);
        // Metal imports whole pages. Extend the mapping only within the ADT's
        // reserved framebuffer, and only when its physical base agrees with GOP.
        fGpuScanoutGeometry = padded >= visible && !(fVideoPhys & PAGE_MASK) &&
            !(fVideo.v_rowBytes & 3) && fVideo.v_rowBytes <= UINT32_MAX &&
            (padded == visible || (adtNumber(node, "framebuffer-base", &base) && base == fVideoPhys &&
                                   adtNumber(node, "framebuffer-size", &size) && size >= padded));
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
            fVideoPhys, fGpuScanoutGeometry ? padded : visible, kIODirectionInOut);
        if (memory) {
            fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            memory->release();
        }
        if (!fScanoutMap) {
            GOPLOG("cannot map the framebuffer at %#llx\n", fVideoPhys);
            return false;
        }
        fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
        GOPLOG("framebuffer mapped write-combined at %p (%lu bytes)\n", fScanout, fVideo.v_rowBytes * fVideo.v_height);
    }
    // Keep the boot picture or text console until WindowServer's first frame.
    // The existing fill and bars arguments can override the picture for diagnostics.
    const bool keepBootPicture = [&]() __attribute__((noinline)) {
        unsigned bars = 0;
        PE_parse_boot_argn("native-gop-display-bars", &bars, sizeof(bars));
        uint32_t fillRgb = 0;
        const bool fillGiven = PE_parse_boot_argn("native-gop-display-fill", &fillRgb, sizeof(fillRgb));
        int verbose = 0;
        uint32_t vcText = 0;
        PE_parse_boot_argn("-v", &verbose, sizeof(verbose));
        PE_parse_boot_argn("vc-text", &vcText, sizeof(vcText));
        const bool textConsole = !fExternal && gopcompose::textConsole(fVideo.v_display, verbose != 0, vcText);
        const gopcompose::StartPlan plan = fPhysical ? gopcompose::StartPlan{} :
            gopcompose::startPlan(bars != 0, fillGiven, fillRgb, !fExternal);
        if (fScanout && plan.kind == gopcompose::StartFill::Bars) {
            drawBars();
        } else if (fScanout && plan.kind != gopcompose::StartFill::Keep) {
            for (unsigned long y = 0; y < fVideo.v_height; y++) {
                auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
                for (unsigned long x = 0; x < fVideo.v_width; x++)
                    row[x] = plan.pixel;
            }
        }
        if (fScanout) switch (plan.kind) {
        case gopcompose::StartFill::Bars:
            GOPLOG("framebuffer shows the colour bars\n");
            break;
        case gopcompose::StartFill::Colour:
            GOPLOG("framebuffer filled with #%06x (native-gop-display-fill)%s\n", plan.pixel & 0xffffff,
                   textConsole ? "; the verbose console's text is drawn over it, around which the colour stays" : "");
            break;
        case gopcompose::StartFill::Keep:
            GOPLOG("framebuffer keeps the %s until WindowServer's first frame\n",
                   textConsole ? "boot console text" : "boot picture");
            break;
        case gopcompose::StartFill::Black:
            GOPLOG("framebuffer cleared to black\n");
            break;
        }
        return !fExternal && !fPhysical && !textConsole && plan.kind == gopcompose::StartFill::Keep;
    }();
    unsigned shot = 1;   // governed default on: absence enables the shot; an explicit 0 or any non-1 still disables
    PE_parse_boot_argn("native-gop-display-shot", &shot, sizeof shot);
    fShotEnabled = !fExternal && shot == 1;
    unsigned snapshot = 0;
    fShotDiagnostics = fShotEnabled && PE_parse_boot_argn("piano-dpu-snapshot", &snapshot, sizeof snapshot) && snapshot == 1;
    fShotRegistered = false;
    fShotBusy = {};
    if (!__atomic_load_n(&gFlipTrace, __ATOMIC_ACQUIRE)) {
        auto *ring = new gopcompose::fliptrace::Ring{};
        gopcompose::fliptrace::Ring *none = nullptr;
        if (!__atomic_compare_exchange_n(&gFlipTrace, &none, ring, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            delete ring;   // the other display was first
    }
    fSwapTimeline = gFlipTrace ? []() __attribute__((noinline)) { return new SwapState; }() : nullptr;   // not in this stack frame
    if (fSwapTimeline) {
        fSwapTimeline->bootCover.enabled = keepBootPicture;
        // Opt-in lease wait budget (ms, clamped 0..100); 0 copies at once, as before.
        uint32_t leaseWaitMs = gopdirect::kDefaultLeaseWaitMs;
        PE_parse_boot_argn("native-gop-display-lease-wait-ms", &leaseWaitMs, sizeof(leaseWaitMs));
        fSwapTimeline->leaseWaits.limitNs = uint64_t(leaseWaitMs > 100 ? 100 : leaseWaitMs) * 1000000ull;
        // 0: the pointer stands still while the CPU composes a frame that no lease could be had for.
        uint32_t composeCursor = 1;
        PE_parse_boot_argn("native-gop-display-compose-cursor", &composeCursor, sizeof(composeCursor));
        fSwapTimeline->composeCursor.enabled = composeCursor != 0;
    }
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    if (!fSwapTimeline || !fCopyLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        GOPLOG("no copy thread\n");
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        OSSafeReleaseNULL(fRamSurface);
        fScanout = nullptr;
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    thread_deallocate(copier);
    GOPLOG("copy thread started\n");
    // IOMobileFramebufferLegacy::start waits for IOSurfaceRoot, calls start_hardware, creates the default surface and registers.
    if (!IOMobileFramebufferLegacy::start(provider)) {
        GOPLOG("IOMobileFramebufferLegacy::start failed\n");
        if (fHardwareAttached) {
            getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) {
                return static_cast<NativeGopDisplay *>(owner)->stop_hardware_gated();
            }, this);
            PMstop();
        }
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    if (fShotEnabled)
        registerShot();
    uint32_t gpuCopy = 1;
    PE_parse_boot_argn("sheng-fb-gpu", &gpuCopy, sizeof(gpuCopy));
    if (gpuCopy && !fExternal && fGpuScanoutGeometry && fDefer == gopcompose::kDeferAlways &&
        gopgpu::activate(fScanoutMap, {NGP_VERSION, NGP_BGRX8888, fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes,
                                       fVideo.v_rowBytes * fVideo.v_height}, fJobDone)) {
        __atomic_store_n(&fGpuPresenterActive, true, __ATOMIC_RELEASE);
        GOPLOG("GPU scanout presenter active (machdep.native_gop_gpu_presenter)\n");
    }
    if (!fExternal && fGpuFences && fGpuFenceSymbol) {
        auto &oid = gGpuFenceWatchOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_name = "native_gop_fence_wait";
        oid.oid_handler = gpuFenceWaitSysctl;
        oid.oid_fmt = "A";
        oid.oid_descr = "NativeGopDisplay producer fence IRQ, safety expiry and fallback poll totals";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
    }
    if (!hardwarePair() && gopfence::deadlineControlAvailable(fDpuModeHz, fRefreshHz, fFlipMode, fGpuFences && fGpuFenceSymbol)) {
        auto &oid = fGpuFencePollOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fGpuFencePollMode;
        oid.oid_name = "native_gop_fence_deadline";
        oid.oid_handler = gpuFenceDeadlineSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay 120 Hz fence poll sleep (0 legacy, 1 system-critical)";
        oid.oid_version = SYSCTL_OID_VERSION;
        __atomic_store_n(&fGpuFencePollMode, gopfence::Deadline, __ATOMIC_RELEASE);
        sysctl_register_oid(&oid);
        GOPLOG("120 Hz GPU fence poll: machdep.native_gop_fence_deadline=0 (root writes 0/1)\n");
    }
    uint32_t pipeline = 1;
    PE_parse_boot_argn("piano-dpu-pipeline", &pipeline, sizeof(pipeline));
    fPipeline = gopticket::enabled(pipeline, NATIVE_GOP_IOMFB_ABI, !fExternal && !fPhysical, fFlipMode,
                                   fDefer == gopcompose::kDeferAlways, fGpuFences && fGpuFenceSymbol, fDirectEnabled, hardwarePair());
    if (fPipeline) {
        auto &oid = fPipelineOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fPipelineUse;
        oid.oid_name = "piano_dpu_pipeline";
        oid.oid_handler = flagSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay swap pipeline: a queued swap waits for the GPU sequence read when it was queued (1) or when it is programmed (0)";
        oid.oid_version = SYSCTL_OID_VERSION;
        __atomic_store_n(&fPipelineUse, 1u, __ATOMIC_RELEASE);
        sysctl_register_oid(&oid);
    }
    if (pipeline)
        GOPLOG("pipeline: piano-dpu-pipeline=%u: %s\n", pipeline, fPipeline
               ? "on, machdep.piano_dpu_pipeline=1 (root writes 0/1): a queued swap's GPU sequence is read when it is queued"
               : "not enabled (needs 1, the internal panel, flip mode, GPU fences, no direct scanout or hardware refresh pair)");
    if (fFrameInfoMode) {
        auto &oid = fFrameInfoOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fFrameInfoPhaseUs;
        oid.oid_name = "native_gop_frame_info_phase_us";
        oid.oid_handler = frameInfoPhaseSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay frame info: reported time = latch + this many microseconds (-4000..4000; > 0: one period back)";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
        auto &send = fFrameInfoSendOid;
        send.oid_parent = &sysctl__machdep_children;
        send.oid_number = OID_AUTO;
        send.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        send.oid_arg1 = &fFrameInfoSend;
        send.oid_name = "native_gop_frame_info_send";
        send.oid_handler = frameInfoSendSysctl;
        send.oid_fmt = "I";
        send.oid_descr = "NativeGopDisplay frame info: 1 each new-surface flip reports its latch time, 0 none (the heartbeat free-runs)";
        send.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&send);
        fFrameInfoRegistered = true;
    }
    if (fDirectEnabled)
        registerDirectStats();
    setProperty("frames-shown", uint64_t(0), 64);
    setProperty("pointer-updates", uint64_t(0), 64);
    setProperty("frames-shown-definition", "distinct content: DPU target latched or completed framebuffer copy; not full panel scan; the pointer apart");
    if (!fExternal && !fPhysical) {
        registerFlipTrace();   // machdep.native_gop_flip_trace: the built-in display's presents
        if (!gDisplayTraceRegistered) {
            pianoTraceRegister(gDisplayTraceOids, "piano_trace_display_on", "piano_trace_display", displayTraceControl, displayTraceRead);
            gDisplayTraceRegistered = true;
        }
        auto &oid = gIdleVblankOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_name = "native_gop_vblank_idle";
        oid.oid_handler = idleVblankSysctl;
        oid.oid_fmt = "A";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
    }
    GOPLOG("started, display %ux%u at %u Hz, %ux%u mm, %s copies, thumbnail %s%u s (at most %u, 0: no limit)\n",
          display_width(), display_height(), __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED),
          fWidthMM, fHeightMM, fRefreshPolicy ? "with refresh" : "no refresh",
          fThumbPeriod ? "every " : "off: ", fThumbPeriod, fThumbLimit);
    return true;
}

// The boot displayed surface (W-257; docs/results-2026-11-16.md). WindowServer's first boot display configuration looks for a
// mode-sized displayed surface on layer 0; the family's layer array is empty until the first swap, so without one WindowServer
// defers the configuration and shows no cinematic boot windows, and Installer Progress (StartBootWindows) logs "No boot windows
// available" and creates a new bar at 0 %. Offer a copy of the boot framebuffer as layer 0 from WindowServer's first query
// until the first ready, non-dropped swap is programmed. The family's create_default_fb_surface() returns the surface token
// from its IOSurface setup, not an IOReturn status; on this display the PurpleGfxMem carveout is absent, so self+8472 stays
// NULL. Retry after set_digital_out_mode(), then use the same root factory with an ordinary BGRA allocation.
bool NativeGopDisplay::copyBootFramebufferToSurface(IOSurface *surface)
{
    if (!surface || !fScanout || !fVideo.v_width || !fVideo.v_height)
        return false;
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    const bool lossless = format == gopcompose::kFormatBGRALossless;
    const uint32_t planes = lossless ? ioSurfacePlaneCount(surface) : 0;
    const uint64_t rowBytes = lossless && planes ? ioSurfacePlaneBytesPerRow(surface, 0) : ioSurfaceBytesPerRow(surface);
    const uint64_t offset = lossless && planes ? ioSurfacePlaneOffset(surface, 0) : ioSurfaceBaseOffset(surface);
    const uint64_t planeWidth = lossless && planes ? ioSurfacePlaneWidth(surface, 0) : width;
    const uint64_t planeHeight = lossless && planes ? ioSurfacePlaneHeight(surface, 0) : height;
    if (width != fVideo.v_width || height != fVideo.v_height || (!lossless && format != gopcompose::kFormatBGRA) ||
        (lossless && (!planes || planeWidth != width || planeHeight != height)) || rowBytes < width * 4) {
        GOPLOG("boot displayed surface rejected: id %u %llux%llu row %llu format %#x planes %u (need %lux%lu BGRA or &BGA)\n",
              ioSurfaceID(surface), width, height, rowBytes, format, planes, fVideo.v_width, fVideo.v_height);
        return false;
    }
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    IOMemoryMap *map = memory ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (!map) {
        GOPLOG("boot displayed surface id %u has no mapping\n", ioSurfaceID(surface));
        return false;
    }
    auto *destination = reinterpret_cast<uint8_t *>(map->getVirtualAddress()) + offset;
    const uint64_t copyBytes = width * 4;
    for (uint64_t y = 0; y < height; y++)
        memcpy(destination + y * rowBytes, fScanout + y * fVideo.v_rowBytes, copyBytes);
    map->release();
    return true;
}

// The Mac17,11 family creator requires its PurpleGfxMem IOSurface memory region; NativeGopDisplay has a firmware framebuffer,
// not that carveout, so use the same IOSurfaceRoot factory with an ordinary kernel-owned BGRA allocation. The returned
// reference becomes the family's default-surface reference; captureBootDisplayedSurface adds the short-lived boot reference.
IOSurface *NativeGopDisplay::createBootSurface()
{
    if (fExternal || !fScanout || !fVideo.v_width || !fVideo.v_height)
        return nullptr;
    auto *surface = createBgraSurface(fVideo.v_width, fVideo.v_height, fVideo.v_width * 4);
    if (!surface) return nullptr;
    at<IOSurface *>(this, kIOMFBDefaultSurface) = surface;
    GOPLOG("boot surface factory: id %u installed as family default %lux%lu BGRA\n", ioSurfaceID(surface), fVideo.v_width, fVideo.v_height);
    return surface;
}

IOSurface *NativeGopDisplay::createBgraSurface(uint64_t width, uint64_t height, uint64_t rowBytes)
{
    void *root = at<void *>(this, kIOMFBSurfaceRoot);
    if (!root)
        return nullptr;
    const uint64_t allocSize = rowBytes * height;
    OSDictionary *properties = OSDictionary::withCapacity(6);
    if (!properties)
        return nullptr;
    auto number = [&](const char *key, uint64_t value, unsigned bits) {
        OSNumber *n = OSNumber::withNumber(value, bits);
        const bool ok = n && properties->setObject(key, n);
        OSSafeReleaseNULL(n);
        return ok;
    };
    const bool described = number("IOSurfaceWidth", width, 32) && number("IOSurfaceHeight", height, 32) &&
        number("IOSurfaceBytesPerElement", 4, 32) && number("IOSurfaceBytesPerRow", rowBytes, 32) &&
        number("IOSurfaceAllocSize", allocSize, 64) && number("IOSurfacePixelFormat", gopcompose::kFormatBGRA, 32);
    IOSurface *surface = described ? ioSurfaceRootCreateSurface(root, nullptr, properties) : nullptr;
    properties->release();
    if (!surface) {
        GOPLOG("IOSurfaceRoot createSurface failed for %llux%llu BGRA\n", width, height);
        return nullptr;
    }
    if (ioSurfaceWidth(surface) != width || ioSurfaceHeight(surface) != height || ioSurfacePixelFormat(surface) != gopcompose::kFormatBGRA ||
        ioSurfaceBytesPerRow(surface) < rowBytes || !ioSurfaceMemory(surface)) {
        GOPLOG("surface factory: id %u returned unusable geometry %llux%llu row %llu format %#x\n", ioSurfaceID(surface),
              ioSurfaceWidth(surface), ioSurfaceHeight(surface), ioSurfaceBytesPerRow(surface), ioSurfacePixelFormat(surface));
        reinterpret_cast<OSObject *>(surface)->release();
        return nullptr;
    }
    return surface;
}

// IOMobileFramebufferLegacy::get_displayed_surface() and getCurrentSurface_gated() both read the family-owned layer array at
// kIOMFBDisplayedSurfaces. The boot surface is held by bootDisplayedSurface until the first swap, so this pointer is deliberately
// borrowed: arm it before WindowServer's first layer query and clear it before the family begins processing that first swap.
void NativeGopDisplay::armBootDisplayedLayer(IOSurface *surface)
{
    if (!fSwapTimeline || fExternal || !surface)
        return;
    auto &state = *fSwapTimeline;
    IOSurface *&displayed = at<IOSurface *>(this, kIOMFBDisplayedSurfaces);
    if (displayed && displayed != surface) {
        GOPLOG("boot displayed layer 0 not armed: family already has surface id %u\n", ioSurfaceID(displayed));
        return;
    }
    displayed = surface;
    if (!state.bootDisplayedLayerArmed) {
        state.bootDisplayedLayerArmed = true;
        GOPLOG("boot displayed layer 0 armed: surface id %u (borrowed until first swap)\n", ioSurfaceID(surface));
    }
}

IOReturn NativeGopDisplay::create_default_fb_surface()
{
    const IOReturn result = IOMobileFramebufferLegacy::create_default_fb_surface();
    if (fSwapTimeline)
        captureBootDisplayedSurface(result, "create_default_fb_surface", 0, &fSwapTimeline->bootCreateCallLogged);
    return result;
}

// The family creates its default surface during start(), but that call can run before the display mode is committed on this
// Mac17,11 path. WindowServer's first displayed-surface query is after set_digital_out_mode, so retry the family's own creator
// there and capture the mode-sized surface, then arm its borrowed layer until the first ready swap.
bool NativeGopDisplay::captureBootDisplayedSurface(IOReturn createResult, const char *method, unsigned layer, bool *logged)
{
    if (!fSwapTimeline)
        return false;
    auto &state = *fSwapTimeline;
    if (state.bootHandoff.started || state.bootDisplayedSurface)
        return false;
    IOSurface *surface = at<IOSurface *>(this, kIOMFBDefaultSurface);
    bool captured = false;
    // create_default_fb_surface returns a surface token (the family's last getSurfaceID result), so a nonzero value is expected
    // on success. The authoritative success signal is the family's default-surface slot.
    if (!fExternal && surface && copyBootFramebufferToSurface(surface)) {
        reinterpret_cast<OSObject *>(surface)->retain();
        state.bootDisplayedSurface = surface;
        armBootDisplayedLayer(surface);
        captured = true;
    }
    if (logged && !*logged) {
        if (captured)
            GOPLOG("boot surface call: method=%s layer=%u returned=surface id=%u size=%llux%llu format=%#x\n", method, layer,
                  ioSurfaceID(surface), ioSurfaceWidth(surface), ioSurfaceHeight(surface), ioSurfacePixelFormat(surface));
        else
            GOPLOG("boot surface call: method=%s layer=%u returned=none token=0x%x default=%p\n", method, layer, createResult, surface);
        *logged = true;
    }
    return captured;
}

// Any client's thread asks, and the first swap releases the boot surface on the work loop: look it up, arm it and make its port
// there, so the surface cannot go away in between.
IOReturn NativeGopDisplay::get_displayed_surface(task *target, unsigned int *port, unsigned int layer)
{
    IOReturn result = kIOReturnSuccess;
    if (layer == 0 && !fExternal && target && port && fSwapTimeline && fModeWorkLoop &&
        fModeWorkLoop->runAction([](OSObject *owner, void *task_, void *port_, void *result_, void *) {
            return static_cast<NativeGopDisplay *>(owner)->bootDisplayedSurface_gated(static_cast<task *>(task_),
                static_cast<unsigned int *>(port_), static_cast<IOReturn *>(result_)) ? kIOReturnSuccess : kIOReturnNotFound;
        }, this, target, port, &result) == kIOReturnSuccess)
        return result;
    return IOMobileFramebufferLegacy::get_displayed_surface(target, port, layer);
}

// True: layer 0 is the boot surface, *result is the answer. False: the first swap came (or there is no boot surface), the family answers.
bool NativeGopDisplay::bootDisplayedSurface_gated(task *target, unsigned int *port, IOReturn *result)
{
    auto &state = *fSwapTimeline;
    if (state.bootHandoff.started || fModeClosing)
        return false;
    if (!state.bootDisplayedSurface) {
        // WindowServer asks after set_digital_out_mode(). Retry the family's creator once in that mode-ready window; unlike the
        // start-time call, its PurpleGfxMem-backed allocation can now produce self+8472.
        IOSurface *defaultSurface = at<IOSurface *>(this, kIOMFBDefaultSurface);
        IOReturn createResult = kIOReturnSuccess;
        bool madeOwnSurface = false;
        if (!defaultSurface) {
            GOPLOG("boot surface mode retry: create_default_fb_surface after mode %ux%u\n", display_width(), display_height());
            createResult = IOMobileFramebufferLegacy::create_default_fb_surface();
            defaultSurface = at<IOSurface *>(this, kIOMFBDefaultSurface);
        }
        if (!defaultSurface) {
            defaultSurface = createBootSurface();
            madeOwnSurface = defaultSurface != nullptr;
            if (madeOwnSurface)
                createResult = static_cast<IOReturn>(ioSurfaceID(defaultSurface));
        }
        captureBootDisplayedSurface(createResult, "get_displayed_surface", 0, nullptr);
        if (madeOwnSurface && !state.bootDisplayedSurface) {
            at<IOSurface *>(this, kIOMFBDefaultSurface) = nullptr;
            reinterpret_cast<OSObject *>(defaultSurface)->release();
        }
    }
    IOSurface *surface = state.bootDisplayedSurface;
    if (!surface)
        return false;
    // start() clears the family's layer array after its early default-surface call; restore the borrowed layer on this query.
    armBootDisplayedLayer(surface);
    void *root = at<void *>(this, kIOMFBSurfaceRoot);
    *result = root ? ioSurfaceCopyPortNameForSurfaceInTask(root, target, surface, port) : kIOReturnNotReady;
    if (!state.bootGetterCallLogged) {
        GOPLOG("boot surface call: method=get_displayed_surface layer=0 returned=surface id=%u result=0x%x\n",
              ioSurfaceID(surface), *result);
        state.bootGetterCallLogged = true;
    }
    return true;
}

void NativeGopDisplay::retireBootDisplayedSurface()
{
    if (!fSwapTimeline)
        return;
    auto &state = *fSwapTimeline;
    IOSurface *surface = state.bootDisplayedSurface;
    if (state.bootDisplayedLayerArmed) {
        IOSurface *&displayed = at<IOSurface *>(this, kIOMFBDisplayedSurfaces);
        if (displayed == surface)
            displayed = nullptr;
        state.bootDisplayedLayerArmed = false;
        if (surface)
            GOPLOG("boot displayed layer 0 released before first swap (surface id %u)\n", ioSurfaceID(surface));
    }
    state.bootDisplayedSurface = nullptr;
    if (surface) {
        GOPLOG("boot displayed surface id %u retired at first swap\n", ioSurfaceID(surface));
        reinterpret_cast<OSObject *>(surface)->release();
    }
}

void NativeGopDisplay::releaseStartupOwners()
{
    if (fDarkIdleOwner) {   // piano-dark-idle: the sysctls go; the block stays (drivers keep its address, this kext stays loaded)
        if (gDarkIdleOidsRegistered) {
            sysctl_unregister_oid(&gDarkIdleOids[0]);
            sysctl_unregister_oid(&gDarkIdleOids[1]);
            gDarkIdleOidsRegistered = false;
        }
        fDarkIdleOwner = false;
        gDarkIdleService = nullptr;
    }
    if (fCopyThreadsSysctl) {
        unregisterNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = false;
    }
}

void NativeGopDisplay::stop(IOService *provider)
{
    GOPLOG("stop\n");
    if (sDisplays[fExternal] == this)
        __atomic_store_n(&sDisplays[fExternal], nullptr, __ATOMIC_RELEASE);
    if (fCopyLock) {
        IOLockLock(fCopyLock);
        fCopyStop = true;
        IOLockWakeup(fCopyLock, &fSlot, true);
        IOLockUnlock(fCopyLock);
    }
    gopgpu::deactivate(fScanoutMap);
    releaseStartupOwners();
    if (fModeWorkLoop)
        fModeWorkLoop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            static_cast<NativeGopDisplay *>(owner)->closeModes();
            return IOReturn(kIOReturnSuccess);
        }, this);
    if (fDirectOid.oid_name)
        sysctl_unregister_oid(&fDirectOid);
    if (!fExternal && !fPhysical && gFlipTraceRegistered) {   // drains a running reader (it formats from its own copy)
        sysctl_unregister_oid(&gFlipTraceOid);
        gFlipTraceRegistered = false;
    }
    if (tracedPanel() && gDisplayTraceRegistered) {
        __atomic_fetch_and(&gPianoTraceDisplay.on, ~1u, __ATOMIC_RELEASE);   // writers in flight keep their count
        sysctl_unregister_oid(&gDisplayTraceOids[1]);
        sysctl_unregister_oid(&gDisplayTraceOids[0]);
        gDisplayTraceRegistered = false;
    }
    if (fPipelineOid.oid_name) {
        sysctl_unregister_oid(&fPipelineOid);
        fPipelineOid = {};
    }
    if (fFrameInfoRegistered) {
        sysctl_unregister_oid(&fFrameInfoSendOid);
        sysctl_unregister_oid(&fFrameInfoOid);
        fFrameInfoRegistered = false;
    }
    if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
        sysctl_unregister_oid(&fGpuFencePollOid);
        __atomic_store_n(&fGpuFencePollMode, gopfence::Unavailable, __ATOMIC_RELEASE);
    }
    if (!fExternal && gGpuFenceWatchOid.oid_name) {
        sysctl_unregister_oid(&gGpuFenceWatchOid);
        gGpuFenceWatchOid = {};
    }
    if (!fExternal && !fPhysical && gIdleVblankOid.oid_name) {
        sysctl_unregister_oid(&gIdleVblankOid);
        gIdleVblankOid = {};
    }
    if (fShotRegistered) {
        sysctl_unregister_oid(&fShotOid);   // drains active handlers before the boot mapping is released
        fShotRegistered = false;
    }
    // The family's lists no longer own the detached requests. Drain the
    // worker and screenshot sysctl before returning them under the gate.
    if (fCopyLock && fModeWorkLoop) {
        IOLockLock(fCopyLock);
        while (!fCopyThreadDone)
            IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
        IOLockUnlock(fCopyLock);
        fModeWorkLoop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            static_cast<NativeGopDisplay *>(owner)->discardInFlight();
            return IOReturn(kIOReturnSuccess);
        }, this);
    }
    retireBootDisplayedSurface();
    IOMobileFramebufferLegacy::stop(provider);
    releaseDisplayResources();
}

void NativeGopDisplay::releaseDisplayResources()
{
    retireBootDisplayedSurface();
    stopCopies();
    releaseSurfaceMaps();
    if (fTables)
        IOFree(fTables, sizeof(gopcompose::Tables));
    if (fBlocks)
        IOFree(fBlocks, sizeof(BlockState));
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, fRowBytes / 2);
    if (fOverlayRow)
        IOFree(fOverlayRow, fRowBytes / 2);
    fTables = nullptr;
    fBlocks = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fOverlayRow = nullptr;
    if (fThumbLuma)
        IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
    if (fThumbCount)
        IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    fThumbLuma = fThumbCount = nullptr;
    for (const void *&surface : fPipe.layers.surface) {   // the layers' references
        if (surface)
            reinterpret_cast<const OSObject *>(surface)->release();
        surface = nullptr;
    }
    OSSafeReleaseNULL(fScanoutMap);
    OSSafeReleaseNULL(fScaledMap);
    if (fScaledStage)
        IOFreeData(fScaledStage, fScaledStageBytes);
    OSSafeReleaseNULL(fRamSurface);
    fScanout = nullptr;
    OSSafeReleaseNULL(fPlugTimer);
    OSSafeReleaseNULL(fVblankIrq);   // F3: stop_hardware_gated disarmed the client first (PianoDpu's IRQ gate drained any
                                     // in-flight trigger) and disabled and removed the source: the primary handler has no
                                     // entry to load and no work loop to signal here any more
    OSSafeReleaseNULL(fDpuVblank);
    OSSafeReleaseNULL(fDpuVblankSymbol);
    OSSafeReleaseNULL(fGpu);
    OSSafeReleaseNULL(fGpuFenceSymbol);
    OSSafeReleaseNULL(fGpuFenceEventSymbol);
    OSSafeReleaseNULL(fDpu);
    OSSafeReleaseNULL(fDpPort);
    OSSafeReleaseNULL(fDpuFlipSymbol);
    OSSafeReleaseNULL(fScaleEvent);
    OSSafeReleaseNULL(fJobDone);
    if (fSwapTimeline)
        OSSafeReleaseNULL(fSwapTimeline->hold.kick);
    OSSafeReleaseNULL(fDpuSlices);
    OSSafeReleaseNULL(fDpuSwapSymbol);
    OSSafeReleaseNULL(fDpuIdleDisplaySymbol);
    OSSafeReleaseNULL(fDpuActivitySymbol);
}

void NativeGopDisplay::free()
{
    if (fSwapTimeline) {
        OSSafeReleaseNULL(fSwapTimeline->cursorTile);
        OSSafeReleaseNULL(fSwapTimeline->tileOwner);
        OSSafeReleaseNULL(fSwapTimeline->tileBacking);
    }
    delete fSwapTimeline;
    OSSafeReleaseNULL(fModeGate);
    OSSafeReleaseNULL(fModeWorkLoop);
    OSSafeReleaseNULL(fModeIDKey);
    OSSafeReleaseNULL(fModeRefreshKey);
    OSSafeReleaseNULL(fDpuModeSymbol);
    OSSafeReleaseNULL(fDpuQuarantineSymbol);
    OSSafeReleaseNULL(fModeIDs);
    OSSafeReleaseNULL(fModeRefresh);
    IOMobileFramebufferLegacy::free();
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool NativeGopDisplay::start_hardware()
{
    if (!createDisplayAttributes())
        return false;
    {   // The verified timing is published. Set the schema before the family registers this display.
        unsigned frameInfo = 1, send = 1;
        int phaseUs = gopframeinfo::kPhaseDefaultUs;
        PE_parse_boot_argn("native-gop-display-frame-info", &frameInfo, sizeof(frameInfo));
        PE_parse_boot_argn("native-gop-display-frame-info-phase-us", &phaseUs, sizeof(phaseUs));
        PE_parse_boot_argn("native-gop-display-frame-info-send", &send, sizeof(send));
        if (!gopframeinfo::validPhaseUs(phaseUs))
            phaseUs = gopframeinfo::kPhaseDefaultUs;
        if (!gopframeinfo::validSend(send))
            send = 1;
        fFrameInfoPhaseUs = phaseUs;
        fFrameInfoSend = send;
        const bool on = gopframeinfo::enabled(frameInfo, NATIVE_GOP_IOMFB_ABI, !fExternal, fDpuModeHz, fRefreshHz, fRefreshContract,
                                              fFlipMode, fDefer == gopcompose::kDeferAlways, fPairRequested && !fBuiltin);
        fFrameInfoMode = on ? frameInfo : static_cast<unsigned>(gopframeinfo::kOff);
        if (frameInfo)
            GOPLOG("frame info: native-gop-display-frame-info=%u: %s (five classic frame-info keys; each new-surface "
                   "flip reports its latch on the %s clock, moved by machdep.native_gop_frame_info_phase_us=%d; "
                   "machdep.native_gop_frame_info_send=%u, 0: no time sent, the heartbeat free-runs)\n", frameInfo,
                   on ? "on" : "off: needs the 27.3 layout, 120 Hz panel scanout and completion at the latch",
                   frameInfo == gopframeinfo::kAbsolute ? "absolute" : "continuous", phaseUs, send);
    }
    if (fNativeModes)
        GOPLOG("M3: display attributes published (60, 90, 120 and 144 Hz native timings, 8-bit SDR sRGB)\n");
    else if (fDynamicRefresh)
        GOPLOG("M3: display attributes published (120 and 60 Hz, 8-bit SDR sRGB, %s)\n",
               hardwarePair() ? "hardware timing pair" : "software pacing over 120 Hz scanout");
    else if (fDpuModeHz)
        GOPLOG("M3: display attributes published (one %lux%lu@%u timing, 8-bit SDR sRGB)\n",
               fVideo.v_width, fVideo.v_height, fRefreshHz);
    else
        GOPLOG("display attributes published (one %lux%lu@%u timing, 8-bit SDR sRGB)\n", fVideo.v_width, fVideo.v_height, fRefreshHz);
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        GOPLOG("Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    // K11 #6: the DPU's vsync as the tick (the timer becomes the leash; native-gop-display-vblank-irq=0: the timer as before).
    {
        uint32_t vblankArg = 1;
        PE_parse_boot_argn("native-gop-display-vblank-irq", &vblankArg, sizeof vblankArg);
        fVblankArg = vblankArg && !fFirmwareMode ? 1u : 0u;
        fVblankIrq = IOInterruptEventSource::interruptEventSource(this, vblankIrqFired);
        if (!fVblankIrq || getWorkLoop()->addEventSource(fVblankIrq) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fVblankIrq);
            fVblankArg = 0;
            GOPLOG("no vblank-irq source: the software timer ticks\n");
        }
    }
    if (!fExternal || fDynamicRefresh) {
        fModeGate = IOCommandGate::commandGate(this);
        if (!fModeGate || getWorkLoop()->addEventSource(fModeGate) != kIOReturnSuccess) {
            stop_hardware_gated();
            return false;
        }
        fModeGateAttached = true;
    }
    if (fModeGateAttached || fPhysical) {
        fModeWorkLoop = getWorkLoop();
        fModeWorkLoop->retain();
    }
    // The completions of the swaps that wait for the copy thread, on the same work loop.
    fJobDone = IOInterruptEventSource::interruptEventSource(this, jobDoneAction);
    if (!fJobDone || getWorkLoop()->addEventSource(fJobDone) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fJobDone);
        fFlipMode = false;
        fDirectEnabled = false;
        fDpuPanel = false;
        fDefer = gopcompose::kDeferNever;
        if (fPhysical) {
            stop_hardware_gated();
            return false;
        }
        GOPLOG("no work-loop source for the deferred completions: every swap completes at once, flip mode off\n");
        // No flip, no DMA4 cursor: back to the one composed plane, still before the family registers us.
        if (fMaxLayers != 1 && !publishLayerLimit(1)) {
            stop_hardware_gated();
            return false;
        }
    }
    // The failure sweep needs both queues even if the optional hold kick cannot be installed.
    {
        auto &hold = fSwapTimeline->hold;
        hold.kick = IOInterruptEventSource::interruptEventSource(this, holdKickAction);
        if (!hold.kick || getWorkLoop()->addEventSource(hold.kick) != kIOReturnSuccess)
            OSSafeReleaseNULL(hold.kick);
        gophold::registerQueue(hold.queue, getWorkLoop(), this, hold.kick,
            [](OSObject *owner, const gophold::Failure &failure) {
                auto *display = static_cast<NativeGopDisplay *>(owner);
                if (display->fHardwareAttached)
                    display->dropFailedSwaps_gated(failure);
            });
    }
    if (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal) {
        unsigned relbufInfo = 1;
        PE_parse_boot_argn("gop-relbufinfo", &relbufInfo, sizeof(relbufInfo));
        if (relbufInfo == 1) {
            if (fJobDone)
                fRelbufInfo = setProperty("SupportRelbufInfoCb", 1ULL, 32);
            GOPLOG("gop-relbufinfo=1: %s\n", fRelbufInfo ? "active" :
                   "inactive (requires published capability and the completion event)");
        }
    }
    if (fExternal && !fPhysical) {   // D6: the plug schedule's timer, on the same work loop
        fPlugTimer = IOTimerEventSource::timerEventSource(this, plugFired);
        if (!fPlugTimer || getWorkLoop()->addEventSource(fPlugTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fPlugTimer);
            GOPLOG("no plug timer: the second display stays as it starts\n");
        }
    }
    fHardwareAttached = true;
    __atomic_store_n(&sDisplays[fExternal], this, __ATOMIC_RELEASE);
    fVBL->enable();
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    if (fPhysical) {
        auto *&event = fSwapTimeline->dpHeadEvent;
        event = IOInterruptEventSource::interruptEventSource(this, dpHeadChanged);
        if (!event || getWorkLoop()->addEventSource(event) != kIOReturnSuccess)
            OSSafeReleaseNULL(event);
        hotPlug_notify(0);
        fVBL->setTimeoutMS(10);
        return true;
    }
    if (fExternal) {   // D6: disconnected (or connected with piano-dp-fake-boot=1) until the schedule's first step
        fPlugged = fFake.atBoot;
        hotPlug_notify(fPlugged ? 1 : 0);
        const pianodp::PlugStep first = pianodp::plugStep(fFake, 0);
        if (fPlugTimer && first.valid)
            fPlugTimer->setTimeoutMS(first.atS * 1000);
        if (first.valid)
            GOPLOG("hardware started (VBL timer %u Hz while connected, power states registered, hot plug %u; %s in %u s)\n", fRefreshHz,
                   fPlugged ? 1u : 0u, first.connect ? "plugged" : "unplugged", first.atS);
        else
            GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug %u; no change scheduled)\n", fRefreshHz,
                   fPlugged ? 1u : 0u);
        return true;
    }
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers). Unplugged
    // (0), WindowServer kept the display disabled and composited a virtual one as the main display.
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug 1)\n", fRefreshHz);
    return true;
}

IOReturn NativeGopDisplay::stop_hardware_gated()
{
    gopgpu::deactivate(fScanoutMap);
    fHardwareAttached = false;
    fTickets.clear();
    closeModes();
    if (fPhysical)
        __atomic_store_n(&fDpGeneration, 0ull, __ATOMIC_RELEASE);
    if (fModeGateAttached) {
        fModeGateAttached = false;
        getWorkLoop()->removeEventSource(fModeGate);
    }
    if (fVblankArmed) vblankArm(false);   // K11 #6: the client goes before its source leaves the work loop
    if (fSwapTimeline && fSwapTimeline->dpHeadEvent) {
        auto *&event = fSwapTimeline->dpHeadEvent;
        if (fSwapTimeline->dpHeadWatching)
            getProvider()->callPlatformFunction(pianodpd::kHeadWatchFunction, false, event, nullptr, nullptr, nullptr);
        fSwapTimeline->dpHeadWatching = false;
        event->disable();
        getWorkLoop()->removeEventSource(event);
        OSSafeReleaseNULL(event);
    }
    if (fVblankIrq) {   // released in stop(), once an in-flight trigger has nowhere left to fire
        // Review 2026-12-02 F3: the disarm above is the drain — PianoDpu's vblankFunction takes its IRQ gate (the SPI 83
        // handler holds it across the load of the client entry and the interruptOccurred of its source), so when the call
        // returns no trigger of this source is in flight. This kext holds no lock of its own over PianoDpu's table: the
        // (dis)arm's platform function is the synchronization, sound here because this is the family's command-gate context
        // on the work loop, not interrupt context. Disabling first: an already signalled source gets no action on this work
        // loop once removed, and the release in stop() below cannot be reached by the handler any more.
        fVblankIrq->disable();
        getWorkLoop()->removeEventSource(fVblankIrq);
    }
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
        OSSafeReleaseNULL(fVBL);
    }
    if (fScaleWatching) {
        scaleRecovery(PianoDpuScaleRecovery::detach);
        fScaleWatching = false;
    }
    if (fScaleEvent)
        getWorkLoop()->removeEventSource(fScaleEvent);
    if (fJobDone)   // released in stop(), once the copy thread (which fires it) has ended
        getWorkLoop()->removeEventSource(fJobDone);
    if (fSwapTimeline) {
        auto &hold = fSwapTimeline->hold;
        gophold::unregisterQueue(hold.queue);
        if (hold.kick)
            getWorkLoop()->removeEventSource(hold.kick);   // released in stop()
    }
    if (fPlugTimer) {   // released in stop()
        fPlugTimer->cancelTimeout();
        getWorkLoop()->removeEventSource(fPlugTimer);
    }
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::last_client_close()
{
    if (auto *loop = fDirectEnabled ? getWorkLoop() : nullptr) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            auto *display = static_cast<NativeGopDisplay *>(owner);
            if (display->fHardwareAttached && display->presentationOnline()) {
                // Queued jobs still own their IOSurfaces. Drain the
                // worker and prevent those serials from leasing again.
                __atomic_store_n(&display->fDirectClosedThrough, display->fPipe.serial, __ATOMIC_RELEASE);
                if (display->pausePresentation())
                    display->resumePresentation();
            }
            return IOReturn(kIOReturnSuccess);
        }, this);
    }
    IOMobileFramebufferLegacy::last_client_close();   // empty in the family: it leaves "this" in the return register
    return kIOReturnSuccess;
}

// D6: the second display's frame store, RAM only this kext writes (its copies and thumbnails) and nothing scans out.
bool NativeGopDisplay::setupRamSurface()
{
    memset(&fVideo, 0, sizeof(fVideo));
    fVideo.v_width = fFake.width;
    fVideo.v_height = fFake.height;
    fVideo.v_rowBytes = fFake.width * 4;
    fVideo.v_depth = 32;
    fVideoPhys = 0;
    if (fPhysical)
        return true;
    const uint64_t bytes = static_cast<uint64_t>(fVideo.v_rowBytes) * fVideo.v_height;
    fRamSurface = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, 4096);
    fScanout = fRamSurface ? static_cast<uint8_t *>(fRamSurface->getBytesNoCopy()) : nullptr;
    if (!fScanout) {
        OSSafeReleaseNULL(fRamSurface);
        GOPLOG("no RAM surface of %llu bytes\n", bytes);
        return false;
    }
    if (!fPhysical) GOPLOG("RAM surface %lux%lu row %lu (%llu bytes): frames are copied there and never scanned out\n", fVideo.v_width,
           fVideo.v_height, fVideo.v_rowBytes, bytes);
    return true;
}

IOReturn NativeGopDisplay::queryDpHead(pianodpd::Request &request, pianodpd::HeadMode *out)
{
    return getProvider()->callPlatformFunction(pianodpd::kHeadFunction, false, &request, out, nullptr, nullptr);
}

void NativeGopDisplay::finishWaitingSwap(bool complete)
{
    auto *swap = fWaitingSwap;
    fWaitingSwap = nullptr;
    fPipe.swapDone(true);
    if (!swap || at<IOMFBSwapIORequest *>(this, kCurrentSwap) != swap)
        return;
    finishRequest(swap, complete);
}

void NativeGopDisplay::finishRequest(IOMFBSwapIORequest *swap, bool complete)
{
    if (complete) {
        fSwapTimeline->accounting.queue.confirmed(swap);
        swap_complete_gated();
    } else {
        // k27.3 dropSwap_gated unlinks its argument before retiring it.
        auto **first = &at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        at<IOMFBSwapIORequest *>(swap, kSwapNext) = *first;
        at<IOMFBSwapIORequest **>(swap, kSwapPrev) = first;
        auto **next = &at<IOMFBSwapIORequest *>(swap, kSwapNext);
        if (*first)
            at<IOMFBSwapIORequest **>(*first, kSwapPrev) = next;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = next;
        *first = swap;
        fSwapTimeline->accounting.queue.local(swap);
        dropSwap_gated(swap, false);
        ++fDropped;
    }
}

bool NativeGopDisplay::clearDpFrames()
{
    __atomic_store_n(&fDpGeneration, 0ull, __ATOMIC_RELEASE);
    IOLockLock(fCopyLock);
    const bool busy = fBusy.serial != 0;
    const Job pending = fSlot.job;
    const bool queued = fSlot.busy;
    fSlot = {};
    fSwapTimeline->accounting.work.discardWaiting();
    if (!busy)
        fWaitSerial = 0;
    IOLockUnlock(fCopyLock);
    if (queued)
        releaseJob(pending);
    if (busy)
        return false;
    finishWaitingSwap(false);
    discardInFlight();
    while (auto *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        fSwapTimeline->accounting.queue.local(swap);
        dropSwap_gated(swap, false);
        ++fDropped;
    }
    for (const void *surface : fPipe.layers.surface)
        if (surface)
            static_cast<const OSObject *>(surface)->release();
    releaseSurfaceMaps();
    const auto serial = fPipe.serial;
    fPipe = {};
    fPipe.serial = serial;
    fRoles = {};
    fDirectSlots = fDirectReadySlots = 0;
    fPanel = {};
    if (fSwapTimeline) {
        fSwapTimeline->lastCursorSwapID = 0;
        fSwapTimeline->hasCursorSwapID = false;
    }
    fDpState.observe({});
    endScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal);
    return true;
}

bool NativeGopDisplay::removeDpHead()
{
    if (!clearDpFrames())
        return false;
    fPlugged = false;
    __atomic_store_n(&fDpPitch, 96u, __ATOMIC_RELAXED);
    hotPlug_notify(0);
    return true;
}

void NativeGopDisplay::setDpGeometry(const pianodpd::Head &head)
{
    fDpMode = head;
    fVideo.v_width = head.mode.horizontal.active;
    fVideo.v_height = head.mode.vertical.active;
    fVideo.v_rowBytes = head.mode.horizontal.active * 4;
    fWidthMM = head.sink.widthMm;
    fHeightMM = head.sink.heightMm;
    fRefreshHz = (head.mode.refresh16_16 + 32768) >> 16;
}

bool NativeGopDisplay::installDpHead(const pianodpd::Head &head, const pianodpd::HeadModes &modes)
{
    const auto &mode = head.mode;
    setDpGeometry(head);
    if (fSwapTimeline) {
        auto &published = fSwapTimeline->dpModes;   // read up to count only
        const uint32_t n = modes.list && modes.count
            ? (modes.count < pianodp::kMaxExternalTimingModes ? modes.count : pianodp::kMaxExternalTimingModes) : 0;
        for (uint32_t i = 0; i < n; ++i) published.list[i] = modes.list[i];
        published.count = n;
        published.nativeIndex = modes.nativeIndex;
        published.nativeWidth = modes.nativeWidth;
        published.nativeHeight = modes.nativeHeight;
    }
    if (!createDisplayAttributes() || !iomfbSetDisplayRefreshProperties(this))
        return false;
    pianodpd::Request &confirmed = fSwapTimeline->dpHeadConfirm;
    confirmed = pianodpd::Request{};
    if (queryDpHead(confirmed) != kIOReturnSuccess || confirmed.head.generation != head.generation ||
        !fDpState.observe(confirmed.head).plug)
        return false;
    fPlugged = true;
    fSwapTimeline->dpQuiet = 0;
    __atomic_store_n(&fDpPitch, gopdp::dotPitch(mode.horizontal.active, head.sink.widthMm), __ATOMIC_RELAXED);
    __atomic_store_n(&fDpGeneration, head.generation, __ATOMIC_RELEASE);
    hotPlug_notify(1);
    GOPLOG("DP generation %llu connected, EDID %#x:%#x, %ux%u, INTF_0 frame %u\n",
           head.generation, head.sink.manufacturer, head.sink.product,
           mode.horizontal.active, mode.vertical.active, head.frame);
    return true;
}

void NativeGopDisplay::dpHeadChanged(OSObject *owner, IOInterruptEventSource *, int)
{
    // Reuse the work-loop timer path so a contended query or a partially
    // retired head keeps its existing retry.
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (display->fVBL) display->fVBL->setTimeoutMS(1);
}

bool NativeGopDisplay::pollDpHead()
{
    if (!fSwapTimeline)
        return false;
    auto &request = fSwapTimeline->dpHeadQuery;
    request = pianodpd::Request{};
    const IOReturn result = queryDpHead(request, fSwapTimeline->dpHeadModes);
    if (result != kIOReturnSuccess)
        return false;
    const auto &head = request.head;
    if (fPlugged && (!gopdp::publishable(head) || !dpGeneration() ||
                     (!head.dark && head.generation != dpGeneration() && !fDpState.same(head)))) {
        // A replacement is published on a later work-loop tick, after the unplug.
        const bool gone = removeDpHead();
        if (gone && fVblankArmed) vblankArm(false);
        return gone && !gopdp::publishable(head);
    }
    if (!fPlugged) {
        if (!gopdp::publishable(head) || head.dark)
            return true;
        installDpHead(head, request.modes);
        return false;
    }
    const auto change = fDpState.observe(head);
    if (change.resumed) {   // it started black: the frame of the moment goes to it
        fDpMode = head;
        IOLockLock(fCopyLock);
        __atomic_store_n(&fDpGeneration, head.generation, __ATOMIC_RELEASE);
        __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
        IOLockUnlock(fCopyLock);
        GOPLOG("DP generation %llu: the display shows again\n", head.generation);
    }
    if (change.vblank || change.resumed)
        swap_begin_gated();
    return tickDp_gated(change.vblank);
}

// The physical head's tick. While a frame is on its way it is INTF0's vsync, with fVBL as its 250 ms leash (three misses: the 4 ms
// poll). None while the head is dark, nor two frames after the last thing moved. True: no tick.
bool NativeGopDisplay::tickDp_gated(bool frame)
{
    auto &quiet = fSwapTimeline->dpQuiet;
    if (!gopcompose::vblIdleStops(true, 0, fPipe.layers.surface[0] && __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE),
                                  fWaitingSwap != nullptr, at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr))
        quiet = 0;
    else if (frame && quiet <= goptimed::VblankPhase::kIdleFrames)
        ++quiet;
    if (!fDpState.lit() || quiet > goptimed::VblankPhase::kIdleFrames) {
        if (fVblankArmed) vblankArm(false);
        return true;
    }
    if (fVblankArmed)
        return false;
    const bool armed = vblankReady() && vblankArm(true);
    fVblankMisses = 0;
    if (fVBL) fVBL->setTimeoutMS(armed ? 250 : 4);   // the leash starts with the arm: an INTF0 that never fires retires in 750 ms
    return false;
}

static void invalidateRows(const gopcompose::RowSource &, int64_t x0, int64_t x1, int64_t y0, int64_t y1);

IOService *NativeGopDisplay::dpPort()
{
    if (!fDpPort) {
        auto *match = IOService::serviceMatching("PianoDp");
        if (match) {
            fDpPort = IOService::copyMatchingService(match);
            match->release();
        }
    }
    return fDpPort;
}

// The display's own sleep: its link and clocks go down and come back with it.
void NativeGopDisplay::powerDp(bool on)
{
    pianodpd::Request request{.action = pianodpd::Action::power};
    request.on = on;
    auto *port = fPlugged ? dpPort() : nullptr;
    if (port && port->callPlatformFunction(pianodpd::kSubmitFunction, false, &request, nullptr, nullptr, nullptr) != kIOReturnSuccess)
        GOPLOG("the DP port did not take display %s\n", on ? "on" : "off");
}

// WindowServer's surface as the output fetches it, rows or tiles. Its memory comes back retained. Out of line for runDpJob's frame.
static __attribute__((noinline)) IOMemoryDescriptor *fillExternal(IOSurface *base, PianoDpuExternalRequest &r)
{
    auto *memory = ioSurfaceMemory(base);
    const auto pixels = ioSurfacePackedRgb(base, memory);
    gopdirect::fillRgbFlip(r.flip, pixels, gopdirect::bgraFetchFormat(pixels));
    r.flip.surface = base;
    r.flip.memory = memory;
    r.plane = gopdirect::compressedPlane(pixels, ioSurfaceUnlockSeed(base));
    r.compressed = r.plane.modifier != 0;
    if (memory) memory->retain();
    return memory;
}

static __attribute__((noinline)) IOMemoryDescriptor *fillExternalCursor(IOSurface *glyph, const gopcompose::Overlay &o,
                                                                        PianoDpuExternalCursor &c)
{
    auto *memory = ioSurfaceMemory(glyph);
    if (memory) memory->retain();
    const auto pixels = ioSurfacePackedRgb(glyph, memory);
    c.op = PianoDpuExternalCursorOp::show;
    c.format = gopdirect::bgraFetchFormat(pixels, false);
    c.surface = glyph;
    c.memory = memory;
    c.offset = pixels.offset;
    c.rowBytes = pixels.rowBytes;
    c.width = pixels.width;
    c.height = pixels.height;
    c.x = o.x;
    c.y = o.y;
    c.glyphX = o.glyph.x;
    c.glyphY = o.glyph.y;
    c.glyphW = o.glyph.w;
    c.glyphH = o.glyph.h;
    return memory;
}

// One job of the physical display, on the copy worker: WindowServer's surface on the output and its cursor on the output's own plane,
// or offered again at the next vsync while the frame before stays. True: the hardware latched it.
bool NativeGopDisplay::runDpJob(const Job &job, bool retired, bool covered)
{
    const uint64_t generation = dpGeneration();
    noteJobFence(job, covered);
    // The producer: the job's GPU fence and the family's ready bits. A frame offered again waits for the newest frame's fence.
    const bool owed = __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE), again = job.refresh || (owed && job.kind == Job::kCursor);
    const bool finished = job.scanoutFamilyReady && (again ? panelFenceReady() : !job.fenced || retired);
    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *glyph = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    auto &r = fSwapTimeline->external;
    r = {};
    r.flip.size = sizeof r;
    r.flip.version = kPianoDpuExternalVersion;
    r.generation = generation;
    r.producerComplete = again || !job.fenced || covered;
    // A cursor swap leaves the frame alone, unless that one is still owed.
    r.keepBase = job.kind == Job::kCursor && !owed;
    IOMemoryDescriptor *frameMemory = nullptr, *glyphMemory = nullptr;
    if (base && !r.keepBase) {
        frameMemory = fillExternal(base, r);
    }
    gopcompose::Overlay o;
    r.cursor.op = PianoDpuExternalCursorOp::hide;
    if (base && overlayOf(glyph, job.x1, job.y1, &o) &&
        !gopcompose::overlayOnPanel(o, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height)).empty()) {
        glyphMemory = fillExternalCursor(glyph, o, r.cursor);
    }
    bool shown = false, paused = !generation;   // no display: nothing is owed
    if (finished && generation && findFlipService()) {
        const IOReturn status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &r, reinterpret_cast<void *>(kPianoDpuFlipExternal),
                                                          nullptr, nullptr);
        shown = status == kIOReturnSuccess && r.flip.result == kPianoDpuFlipShown;
        paused = status == kIOReturnSuccess && r.flip.result == kPianoDpuFlipPaused;
        static unsigned refusals;
        if (!shown && !paused && refusals++ < 8)
            GOPLOG("the output refused a frame (%#x, %s): %llux%llu row %llu format %#x%s; tried again at the next vsync\n", status,
                   pianoDpuFlipResultName(r.flip.result), r.flip.width, r.flip.height, r.flip.rowBytes, r.flip.format,
                   r.keepBase ? " (its cursor)" : "");
    }
    OSSafeReleaseNULL(frameMemory);
    OSSafeReleaseNULL(glyphMemory);
    fFlips += shown;
    // A display that showed again meanwhile asks for the frame itself (pollDpHead).
    IOLockLock(fCopyLock);
    if (generation == dpGeneration())
        __atomic_store_n(&fUnfinished, !gopdp::settled(base != nullptr, shown, paused), __ATOMIC_RELEASE);
    IOLockUnlock(fCopyLock);
    return shown;
}

// D6, on the work loop: the plug schedule's next step (hot plug 1 or 0), then the timer for the one after it.
void NativeGopDisplay::plugFired(OSObject *owner, IOTimerEventSource *timer)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const pianodp::PlugStep step = pianodp::plugStep(display->fFake, display->fPlugStep);
    if (!step.valid)
        return;
    display->fPlugStep++;
    display->fPlugged = step.connect;
    display->hotPlug_notify(step.connect ? 1 : 0);
    const pianodp::PlugStep next = pianodp::plugStep(display->fFake, display->fPlugStep);
    IOLog("NativeGopDisplay-ext: hot plug %u, %u s after the start (piano-dp-fake: connection %u of %u)%s\n", step.connect ? 1u : 0u,
          step.atS, step.plugNumber, display->fFake.cycles, next.valid ? "" : "; the schedule is done");
    if (next.valid)
        timer->setTimeoutMS((next.atS - step.atS) * 1000);
    if (step.connect)
        display->swap_begin_gated();   // the VBL ticks again (they stop while disconnected)
}

// K11 #6: the tick body, shared by the leash (vblFired) and the DPU's vsync (vblankIrqFired). fromIrq skips the timer's
// stale-epoch guard: the leash is this source's staleness bound.
void NativeGopDisplay::vblankTick(bool fromIrq)
{
    if (fromIrq && (!fVblankArmed || softwarePaced()))
        return;   // a queued interrupt may outlive disarm or a mode change
    if (fromIrq) {
        ++fVblankIrqTicks;
        fVblankMisses = 0;
        traceVsync();
        if (fVblIdle && !fExternal)
            __atomic_fetch_add(&gIdleVblankIrqs, 1, __ATOMIC_RELAXED);
    }
    if (fPhysical) {
        pollDpHead();
        return;
    }
    if (!presentationOnline())
        return;
    uint64_t now = mach_absolute_time(), late = 0;
    if (!fromIrq && fDynamicRefresh && (!fVBLDue || now < fVBLDue))
        return;  // a callback from before cancel/rearm cannot consume the new epoch
    swapEdge_gated(now);
    if (fTimedPresent || cursorVblankEligible()) {
        if (fromIrq && !(fPowerPublished && !fPowerPublishedOn))
            observeVblankStamp_gated();
        else if (!fVblIdle)
            fTimedPhase.reset();
    }
    if (fVblIdle) {
        // The absolute idle deadline is already armed. IRQs never extend it.
        if (fVBLDue && now >= fVBLDue) {
            if (fSwapTimeline->completionVbl.left) {
                // A timer-only display gets one callback at the two-frame deadline. Keep the tick alive until two real family
                // vsyncs, rather than treating elapsed time as delivery; hardware normally reaches this with the debt already paid.
                fVBLDue = now + refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz));
                fVBL->wakeAtTime(fVBLDue);
                return;
            }
            if (fVblankArmed) {
                vblankArm(false, fPowerPublishedOn && fTimedEstimate && timedVblankEligible());
                if (!fExternal)
                    __atomic_fetch_add(&gIdleVblankDisarms, 1, __ATOMIC_RELAXED);
            }
            fVBL->cancelTimeout();
            fVBLDue = 0;
        }
        return;
    }
    fTickRuns++;
    if (fVBLDue && now > fVBLDue)
        absolutetime_to_nanoseconds(now - fVBLDue, &late);
    if (late > 20000000) {
        fVBLLate++;
        if (late > fVBLLateMaxNs)
            fVBLLateMaxNs = late;
    }
    swap_begin_gated();
}

void NativeGopDisplay::vblankIrqFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<NativeGopDisplay *>(owner)->vblankTick(true);
}

void NativeGopDisplay::observeVblankStamp_gated()
{
    if (!fVblankArmed || (fPowerPublished && !fPowerPublishedOn))
        return;
    const uint64_t stamp = __atomic_load_n(&fTimedVblankStamp, __ATOMIC_ACQUIRE);
    if (stamp && fTimedPhase.observe(stamp, fTimedPeriod, fTimedEstimate))
        ++fTimedEstimates;
}

bool NativeGopDisplay::timedVblankEligible() const
{
    return fTimedPresent && fFlipMode && fRefreshContract && !hardwarePair() && fDpuModeHz &&
           (fNativeModes || (fRefreshHz == pianodpu::modes::kInheritedModeHz && fDpuModeHz == fRefreshHz));
}

bool NativeGopDisplay::cursorVblankEligible() const
{
    return !fExternal && !fPhysical && fFlipMode && fCursorMode && !fDpuSwaps && fDpuModeHz && !softwarePaced() &&
           (fNativeModes || hardwarePair() || fRefreshHz == fDpuModeHz);
}

// (Dis)arm this instance's client at PianoDpu (the panel instance INTF1's bit, the DP head's INTF0's; PianoDpuVblank,
// PianoDpuFlipClient.h). False: the arm was refused while the line looked live (a handler without PianoDpu's serving
// state) — the caller retires the client for the boot. A disarm with nothing armed still reports the state.
bool NativeGopDisplay::vblankArm(bool arm, bool keepPeriod)
{
    if (!fDpuVblankSymbol) fDpuVblankSymbol = OSSymbol::withCStringNoCopy(kPianoDpuVblankFunction);
    if (!fDpuVblankSymbol) return false;
    if (!fDpuVblank) {
        OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
        IOService *found = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
        if (!found) return false;
        fDpuVblank = found;
    }
    PianoDpuVblankRequest r{};
    r.size = sizeof r;
    r.version = kPianoDpuVblankVersion;
    r.arm = arm ? 1u : 0u;
    r.mask = fPhysical ? kPianoDpuVsyncIntf0 : kPianoDpuVsyncIntf1;
    uint64_t *timestamp = nullptr;
    const bool timed = arm && timedVblankEligible();
    if (timed || (arm && (fPhysical || cursorVblankEligible()))) {
        nanoseconds_to_absolutetime(goprefresh::periodNs(fRefreshHz), &fTimedPeriod);
        timestamp = &fTimedVblankStamp;
    }
    if (timed)
        nanoseconds_to_absolutetime(1000000000ull, &fTimedHorizon);
    const IOReturn status = fDpuVblank->callPlatformFunction(fDpuVblankSymbol, false, &r, fVblankIrq, timestamp, nullptr);
    if (!arm) {
        fVblankArmed = false;
        __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
        if (keepPeriod) fTimedPhase.park();
        else fTimedPhase.reset();
        return true;
    }
    fVblankArmed = status == kIOReturnSuccess && r.outLive;
    if (fVblankArmed) {
        fVblankMisses = 0;
    } else if (!fPhysical) {   // the head can go dark under it; its poll asks again
        fTimedPhase.reset();
        fVblankDead = true;
        GOPLOG("vblank: the DPU's vsync is not live (%#x): the software timer ticks\n", status);
    }
    return fVblankArmed;
}

void NativeGopDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (display->fPhysical) {
        // K11 #6: the DP head's INTF0 vsync ticks the head poll while it is armed (fVBL is the 250 ms leash: this fire
        // is one); the leash fires count the misses (three without a vsync: the 4/50 ms polls return for the boot).
        if (display->fVblankArmed) {
            if (++display->fVblankMisses >= 3 && display->vblankArm(false)) {
                display->fVblankDead = true;
                IOLog("NativeGopDisplay%s: vblank: %u head polls without an INTF0 vsync: the 4/50 ms polls\n", display->logTag(),
                      display->fVblankMisses);
            }
        }
        auto &state = *display->fSwapTimeline;
        if (!state.dpHeadWatching && state.dpHeadEvent) {
            state.dpHeadWatching =
                display->getProvider()->callPlatformFunction(pianodpd::kHeadWatchFunction, false,
                                                             state.dpHeadEvent, display, nullptr, nullptr) == kIOReturnSuccess;
        }
        const bool resting = display->pollDpHead();
        if (display->fVBL && (!state.dpHeadWatching || !resting))
            display->fVBL->setTimeoutMS(display->fVblankArmed ? 250 : display->fPlugged ? 4 : 50);
        return;
    }
    if (display->fVblankArmed && !display->fVblIdle) {
        if (++display->fVblankMisses >= 3 && display->vblankArm(false)) {
            display->fVblankDead = true;
            IOLog("NativeGopDisplay%s: vblank: %u ticks without a DPU vsync (SPI 83): the software timer ticks\n", display->logTag(),
                  display->fVblankMisses);
        }
    }
    display->vblankTick(false);
}

// piano-dpu-pipeline=1: each request of the family's finalized queue gets the GPU's newest sequence the first time it is seen
// here, before anything is promoted (GopSwapTickets.h). The requests are compared, never retained or read after this call.
void NativeGopDisplay::observeTickets()
{
    gopticket::Seen seen[gopticket::kSlots];
    unsigned count = 0;
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
    // A swap a display hold defers gets no ticket while held (its frame's commit is not on the ring yet; GopDisplayHold.h), nor one an
    // expired hold covers (it is dropped, never programmed).
    uint64_t guard = 0;
    nanoseconds_to_absolutetime(uint64_t(fGpuFenceWaitMs ? fGpuFenceWaitMs : 1000) * 1000000ull, &guard);
    const gophold::Time now{mach_continuous_time(), mach_absolute_time()};
    for (unsigned inspected = 0; swap && inspected < gopticket::kSlots; ++inspected, swap = at<IOMFBSwapIORequest *>(swap, kSwapNext)) {
        if (cursorHoldIndependent(swap))
            continue;
        const uint32_t swapID = at<uint32_t>(swap, kSwapID);
        const bool held = gophold::check(at<uint64_t>(swap, kSwapSubmittedAt), now, guard, swapID) != gophold::Verdict::go;
        seen[count++] = {swap, swapID, at<uint32_t>(swap, kSwapLayers), at<uint32_t>(swap, kSwapFenceReady), held};
        fSwapTimeline->hold.unticketed += held;
    }
    fTickets.observe(seen, count, swap != nullptr, ticketNowUs(), [this](uint32_t *sequence) { return gpuFence(sequence, nullptr); });
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool NativeGopDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return false;
    using gopaccount::Path;
    auto &path = fSwapTimeline->accounting.queue.path;
    const auto previous = path;
    // The family can splice requests without visiting the virtual drop
    // callbacks. Save IDs only, since those requests may already be freed.
    uint32_t queued[32];
    unsigned count = 0;
    for (auto *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst); it && count < 32; it = at<IOMFBSwapIORequest *>(it, kSwapNext))
        queued[count++] = at<uint32_t>(it, kSwapID);
    path = Path::obsolete;
    const auto empty = dropObsoleteSwaps_gated();
    if (!empty) {
        // The family takes a swap for a no-op when its layers equal the ones of the last completed swap. With a swap in flight
        // that is the picture before it: a new frame drawn into that surface was dropped, and its wait then gave WindowServer
        // the surface on the panel to draw in (W-457: 17 of 17 dropped frames).
        path = Path::noop;
        if (fSwapTimeline->flight.empty())
            dropNoOpSwaps_gated();
        path = Path::marked;
        dropAbortedSwaps_gated(false);
        path = Path::dummy;
        dropDummySwaps_gated();
    }
    path = previous;
    for (unsigned i = 0; i < count; ++i) {
        if (!fSwapTimeline->isOutstanding(queued[i]))
            continue;
        auto *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        while (it && at<uint32_t>(it, kSwapID) != queued[i])
            it = at<IOMFBSwapIORequest *>(it, kSwapNext);
        if (!it)
            swapChanged_gated(queued[i]);
    }
    return !empty && at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
}

// GopDisplayHold.h: whether the queue's head waits for a display hold taken before it was submitted (its frame's command buffer not
// scheduled yet). The family stamps the queued request at submission. The hang guard
// is the GPU fence wait's (native-gop-display-gpu-fence-ms): a hold that old no longer holds the display, and the swap it covers is
// dropped here (the display keeps its last programmed image): its frame is not on the ring, so no fence read now could cover it.
void NativeGopDisplay::dropHeldSwap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *head)
{
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    fSwapTimeline->hold.expired++;
    fSwapTimeline->accounting.queue.local(swap);
    traceDrop(swap);
    // Retire like the family's obsolete swaps: abort and release the queued request without advancing last-completed.
    IOMobileFramebufferLegacy::abort_swap_gated(swap, head, static_cast<IOMFBSwapCompletionState>(8));
    reinterpret_cast<OSObject *>(swap)->release();
    swapChanged_gated(swapID);
#if NATIVE_GOP_IOMFB_ABI == 2
    // The family has released the surfaces. This drop never enters the presented swap's callback context.
    if (fRelbufInfo) {
        const uint64_t releaseTime = mach_absolute_time();
        (void)iomfbRelbufInfoDispatch(this, swapID, releaseTime, releaseTime);
    }
#endif
    fDropped++;
}

void NativeGopDisplay::dropFailedSwaps_gated(const gophold::Failure &failure)
{
    // One gate serializes the native submission timestamp and both queue heads.
    // Already programmed swaps cannot match a still-outstanding hold.
    const decltype(kSwapQueueFirst) offsets[] = {kSwapQueueFirst, kFenceQueueFirst};
    for (auto offset : offsets) {
        auto *&first = at<IOMFBSwapIORequest *>(this, offset);
        auto *head = reinterpret_cast<IOMFBSwapIORequestHeadName *>(&first);
        for (auto *swap = first; swap;) {
            auto *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
            if (failure.covers(at<uint64_t>(swap, kSwapSubmittedAt)))
                dropHeldSwap_gated(swap, head);
            swap = next;
        }
    }
}

bool __attribute__((noinline)) NativeGopDisplay::cursorHoldIndependent(IOMFBSwapIORequest *swap)
{
    if (fMaxLayers <= 1 || fExternal || fPhysical || !fFlipMode || !fCursorMode || !cursorPlaneEnabled() ||
        fModeActive || fModeClosing || (fPowerPublished && !fPowerPublishedOn) ||
        !fPipe.layers.surface[0] || fRoles.role(fRoles.baseSlot) != gopcompose::SlotKind::base ||
        fPipe.videoSlot < gopcompose::kLayers || (at<uint32_t>(swap, kSwapDropReasons) & ~8u))
        return false;
    const unsigned slot = fRoles.cursorSlot();
    const uint32_t mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1);
    if (slot == gopcompose::LayerRoles::kNoSlot || mask != (1u << slot))
        return false;
    auto *glyph = at<IOSurface *>(swap, kSwapMainSurface + 8 * slot);
    if (!fRoles.keepsCursorImage(mask, slot, glyph, fPipe.layers))
        return false;
    IOLockLock(fCopyLock);
    const auto image = fSwapTimeline->cursorHoldImage;
    // A forced/final refresh or repair in the slot can become a base job
    // when merged. Preserve its normally ordered path.
    const bool needsRefresh = fSlot.busy && fSlot.job.refresh && !gopcompose::intermediateRefresh(fSlot.job);
    IOLockUnlock(fCopyLock);
    if (image.surface != glyph || needsRefresh)
        return false;
    const uint64_t width = ioSurfaceWidth(glyph), height = ioSurfaceHeight(glyph);
    if (width > kPianoDpuCursorMaxDim || height > kPianoDpuCursorMaxDim ||
        gopcompose::slotKind(slot, ioSurfacePixelFormat(glyph), width, height, fVideo.v_width, fVideo.v_height) !=
            gopcompose::SlotKind::cursor)
        return false;
    const auto extents = fCursorMode == 1 ? ioSurfaceOriginAndExtents(glyph) : IOSurfaceOriginAndExtents{};
    gopcompose::Rect src, dst;
    memcpy(&src, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect + 16 * slot, sizeof src);
    memcpy(&dst, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect + 16 * slot, sizeof dst);
    gopcompose::Overlay placed{true, dst.x, dst.y,
        gopcompose::glyphRect(uint32_t(width), uint32_t(height), fCursorMode == 1 ? extents.words : nullptr)};
    gopcompose::placeCursor(placed, gopcompose::cursorGeometry(src, dst, uint32_t(width), uint32_t(height)));
    if (placed.glyph != image.glyph || placed.geometry != image.geometry)
        return false;
    return image.permitsMove(glyph, ioSurfaceMemory(glyph), ioSurfaceUnlockSeed(glyph), dst.x, dst.y,
                             uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
}

IOMFBSwapIORequest *NativeGopDisplay::unlinkQueuedSwap_gated(IOMFBSwapIORequest *swap)
{
    auto *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
    auto **prev = at<IOMFBSwapIORequest **>(swap, kSwapPrev);
    if (next)
        at<IOMFBSwapIORequest **>(next, kSwapPrev) = prev;
    else
        at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = prev;
    *prev = next;
    return next;
}

gophold::Verdict NativeGopDisplay::holdDefers(IOMFBSwapIORequest *swap)
{
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    const gophold::Time now{mach_continuous_time(), mach_absolute_time()};
    uint64_t guard = 0;
    nanoseconds_to_absolutetime(uint64_t(fGpuFenceWaitMs ? fGpuFenceWaitMs : 1000) * 1000000ull, &guard);
    switch (gophold::check(at<uint64_t>(swap, kSwapSubmittedAt), now, guard, swapID)) {
    case gophold::Verdict::go:
        return gophold::Verdict::go;
    case gophold::Verdict::expired:
        dropHeldSwap_gated(swap, reinterpret_cast<IOMFBSwapIORequestHeadName *>(
            &at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)));
        return gophold::Verdict::expired;
    case gophold::Verdict::wait:
        break;
    }
    auto &h = fSwapTimeline->hold;
    h.deferrals++;
    if (swapID != h.swapID) {
        h.swapID = swapID;
        h.deferredSwaps++;
    }
    return gophold::Verdict::wait;
}

void NativeGopDisplay::holdKickAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (display->fHardwareAttached && display->presentationOnline())
        display->swap_begin_gated();
}

bool NativeGopDisplay::deferTimedPresent(IOMFBSwapIORequest *swap)
{
    if (at<uint32_t>(swap, kSwapLayers) != 1 ||
        !(at<uint32_t>(swap, kSwapFenceReady) & 1u) || (at<uint32_t>(swap, kSwapDropReasons) & ~8u) ||
        !at<IOSurface *>(swap, kSwapMainSurface))
        return false;
    const uint64_t requested = at<uint64_t>(swap, kSwapInfoA);   // IOMFB ingests this stamp in continuous time
    if (!requested)
        return false;
    const uint64_t now = mach_absolute_time();
    const uint64_t continuous = mach_continuous_time();
    const bool phased = fVblankArmed && fTimedPhase.usable(now, fTimedPeriod);
    if (!phased) {
        // A target well ahead of the next edge can wait for fresh phase after
        // an idle park. Ordinary requests keep the unphased fast path.
        if (!fTimedPhase.measuredPeriod || requested <= continuous || requested - continuous <= 2 * fTimedPeriod ||
            !timedVblankEligible() || !vblankReady() || (!fVblankArmed && !vblankArm(true)))
            return false;
    }
    const uint64_t measured = phased ? fTimedPhase.measuredPeriod : 0;
    const goptimed::Clock clock{now, continuous, phased ? fTimedPhase.anchor : 0, measured ? measured : fTimedPeriod,
                                fTimedHorizon, fSubmitTimes.peek(at<uint32_t>(swap, kSwapID)), measured != 0};
    const auto decision = goptimed::decide(requested, clock);
    const auto trace = goptimed::traceFields(requested, decision, phased);
    GOP_TRACE(tracedPanel(), kPianoTraceSwapPace, at<uint32_t>(swap, kSwapID), trace.requested, trace.decision);
    ++fTimedEvaluated;
    if (decision == goptimed::Decision::LatchEscape)
        ++fTimedEscapes;
    if (!goptimed::deferred(decision))
        return false;
    ++fTimedDeferred;
    return true;   // keep the head linked; the next IRQ or watchdog tick retries it
}

NativeGopDisplay::SwapDrain __attribute__((noinline)) NativeGopDisplay::drainSwaps_gated(uint64_t pacedPeriod)
{
    SwapDrain result;
    auto &state = *fSwapTimeline;
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || state.draining || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return result;
    IOLockLock(fCopyLock);
    state.draining = true;
    IOLockUnlock(fCopyLock);
    while (!state.flight.full() && clean_queue_gated()) {
        const uint64_t now = pacedPeriod ? mach_absolute_time() : 0;
        if (pacedPeriod && (result.pacedWake = fPresentationPace.deferUntil(now)))
            break;
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        if (fPhysical && (at<uint32_t>(swap, kSwapDropReasons) & ~8u)) {
            fSwapTimeline->accounting.queue.local(swap);
            dropSwap_gated(swap, false);
            ++fDropped;
            continue;
        }
        const bool cursorPositionOnly = cursorHoldIndependent(swap);
        const gophold::Verdict held = cursorPositionOnly ? gophold::Verdict::go : holdDefers(swap);
        if (held == gophold::Verdict::expired)
            continue;   // dropped: an expired hold covers it, its frame is not on the ring
        if (held == gophold::Verdict::wait) {   // its frame is not scheduled yet: programmed (and its fence read) once the hold ends
            result.waitingForHold = true;
            break;
        }
        if (fTimedPresent && deferTimedPresent(swap)) {
            result.waitingForTime = true;
            break;
        }
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
        iomfbUpdateSwapInfoState(this, swap, 2);
        unlinkQueuedSwap_gated(swap);
        const uint32_t dropReasons = at<uint32_t>(swap, kSwapDropReasons);
        if (state.bootHandoff.beginSwap(true, dropReasons)) {
            GOPLOG("first real swap %u: retiring boot surface before family layer handoff\n", at<uint32_t>(swap, kSwapID));
            retireBootDisplayedSurface();
        }
        if ((dropReasons & ~8u) == 0) {
            if (cursorPositionOnly)
                ++state.hold.cursorBypasses;
            const uint64_t prevFrames = fFrames;
            program_hardware_gated(cursorPositionOnly);
            if (pacedPeriod && (fFrames != prevFrames || at<IOMFBSwapIORequest *>(this, kCurrentSwap) != nullptr))
                fPresentationPace.didProgram(now, pacedPeriod);
        } else {
            fSwapTimeline->accounting.queue.local(swap);
            dropSwap_gated(swap, false);
            fDropped++;
        }
    }
    IOLockLock(fCopyLock);
    state.draining = false;
    if (fSlot.busy)
        IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    return result;
}

// AppleParavirtDisplay::swap_begin_gated: the family calls it when a swap is submitted, the VBL timer every refresh.
IOReturn NativeGopDisplay::swap_begin_gated()
{
    if (!presentationOnline())
        return kIOReturnOffline;
    if (!fVBL)
        return kIOReturnNotReady;
    if (fPhysical) {
        if (!dpGeneration())
            return kIOReturnSuccess;
    } else {
        fVBL->cancelTimeout();
    }
    if ((fDpuPanel || fDirectEnabled) && fPowerPublished && !fPowerPublishedOn) {
        if (fPipeline)
            fTickets.clear();   // nothing read before the display went off is used after it
        fVblStopped = true;
        fVblIdle = true;
        if (fVblankArmed) vblankArm(false);
        fVBL->cancelTimeout();
        fVBLDue = 0;
        fSwapTimeline->completionVbl.left = 0;   // no client waits for a drawable edge on a dark display
        return kIOReturnSuccess;
    }
    if (fPipeline)
        observeTickets();
    const uint64_t pacedPeriod = softwarePaced() ? refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz)) : 0;
    const uint64_t frames = fFrames;
    const auto [pacedWake, waitingForTime, waitingForHold] = drainSwaps_gated(pacedPeriod);
    if (!swapActive_gated() && fSwapTimeline->outstandingCount)
        swapChanged_gated();
    // The refresh countdown of the frame on screen (none while a swap waits for the copy thread; the copy thread skips the ones a
    // fence-covered frame does not need, GopCompose.h refreshNeeded).
    auto &refresh = fSwapTimeline->refresh;
    refresh = {};
    if (fFrames == frames && fRefreshPolicy && fPipe.refreshJob(&refresh))
        queueRefresh(refresh);
    // A swap's job left undrawn (its GPU fence had not passed): the whole panel again from the current state, once the GPU is done.
    if (__atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE))
        queueRetry();
    // A thumbnail that is due while no new frame comes: one refresh of the frame on screen takes it.
    if (fThumbPeriod && fThumbNext && !fThumbRequested && mach_absolute_time() >= fThumbNext && fPipe.forcedRefreshJob(&refresh)) {
        fThumbRequested = true;
        queueRefresh(refresh);
    }
    switch (gopcompose::queueTick(at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr,
                                  (fPipe.pending || at<IOMFBSwapIORequest *>(this, kCurrentSwap) != nullptr))) {
    case gopcompose::QueueTick::Behind:
        fBehind++;
        break;
    case gopcompose::QueueTick::Stalled:
        if (!waitingForTime && !waitingForHold)
            fStalled++;
        break;
    case gopcompose::QueueTick::Idle:
        break;
    }
    // About every 10 s while swaps arrive (by the clock since 2026-11-12: the tick stops while nothing moves, so counting its calls no
    // longer measures time; a period that spans such a stop is longer, and its length is logged).
    fTicks++;
    const uint64_t reportNow = mach_absolute_time();
    uint64_t tenSeconds = 0;
    nanoseconds_to_absolutetime(10000000000ull, &tenSeconds);
    if (!fReportNext) {
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
    }
    if (reportNow >= fReportNext && fSubmitted + fFrames + fDropped + fStalled != fReported) {
        fReported = fSubmitted + fFrames + fDropped + fStalled;
        uint64_t periodNs = 0;
        absolutetime_to_nanoseconds(reportNow - fReportStart, &periodNs);
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
        GOPLOG("period %llu ms: %llu VBL ticks, %llu times the tick stopped while nothing moved%s; completion_vbl=%llu "
               "completion_idle=%llu completion_lt2_ticks=%llu\n", periodNs / 1000000, fTickRuns,
               fIdleStops, fVblIdleStop || fFlipMode ? "" : " (native-gop-display-vbl < 2: it runs while the display is on)",
               fSwapTimeline->completionVbl.taken, fSwapTimeline->completionVbl.idle, fSwapTimeline->completionVbl.lt2);
        if (fTimedPresent) {
            const bool phase = fTimedPhase.usable(reportNow, fTimedPeriod);
            uint64_t measuredNs = 0;
            if (phase && fTimedPhase.measuredPeriod)
                absolutetime_to_nanoseconds(fTimedPhase.measuredPeriod, &measuredNs);
            GOPLOG("timed-present: mode=%u phase=%u evaluated=%llu deferred=%llu escapes=%llu estimates=%llu period_ns=%llu (since start)\n",
                   fTimedEstimate ? 2u : 1u, unsigned(phase), fTimedEvaluated, fTimedDeferred, fTimedEscapes, fTimedEstimates, measuredNs);
        }
        fTickRuns = fIdleStops = 0;
        fSwapTimeline->completionVbl.taken = fSwapTimeline->completionVbl.idle = fSwapTimeline->completionVbl.lt2 = 0;
        if (fDamageMode) {
            const uint64_t damageFrames = fDamageCopies + fDamageNothing + fWholeNoRegion + fWholeUncovered + fWholePeriodic + fWholeOther;
            GOPLOG("damage: %llu of %llu frames from their dirty regions, mean %llu.%llu%% of the panel, %llu us mean, %llu us max "
                  "(%llu with nothing of the frame to draw, %llu refreshes of what was drawn); whole: %llu without a region, %llu not "
                  "fence-covered, %llu periodic, %llu other (first, after a flip or an undrawn frame, damage off); %llu of %llu new "
                  "frames named a region; audit %llu points, %llu differed%s\n",
                  fDamageCopies, damageFrames,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) / 10 : 0,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) % 10 : 0,
                  fDamageCopies ? fDamageNs / fDamageCopies / 1000 : 0, fDamageMaxNs / 1000, fDamageNothing, fDamageRefreshes,
                  fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther, fDirtyFrames, fPeriodFrames,
                  fAuditSamples, fAuditMismatches, fDamageAuditOff ? " (damage off for this boot)" : "");
            fDamageCopies = fDamageNs = fDamageMaxNs = fDamagePixels = fDamageNothing = fDamageRefreshes = 0;
            fWholeNoRegion = fWholeUncovered = fWholePeriodic = fWholeOther = fDirtyFrames = fPeriodFrames = 0;
            fAuditSamples = fAuditMismatches = 0;
        }
        GOPLOG("%llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu.%llu%% "
              "non-black mean #%06llx centre #%06llx; %llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, "
              "%llu waits released (%llu timed out; %llu waits for a dropped swap: %llu to a later latch, %llu to an idle queue, "
              "%llu timed out)\n",
              fSubmitted, fFrames, fDropped, fStalled, at<IOMFBSwapIORequest *>(this, kCurrentSwap), fLastLitPerMille / 10,
              fLastLitPerMille % 10, fLastMean, fLastCenter,
              fCopies, fCopies ? fCopyNs / fCopies / 1000 : 0, fCopies ? fPrepareNs / fCopies / 1000 : 0,
              fCopies ? fReadNs / fCopies / 1000 : 0, fCopies ? fConvertNs / fCopies / 1000 : 0, fCopies ? fWriteNs / fCopies / 1000 : 0,
              fCopyMaxNs / 1000, fWaitReleased, fSwapTimeline->timeouts, fSwapTimeline->droppedWaits.waits,
              fSwapTimeline->droppedWaits.latched, fSwapTimeline->droppedWaits.idle, fSwapTimeline->droppedWaits.timedOut);
        // Cumulative v2 partition. Keep the original line and qualification ABI unchanged.
        [&]() __attribute__((noinline)) {
            const auto &a = fSwapTimeline->accounting;
            const auto &q = a.queue;
            const auto &d = q.family;
            IOLockLock(fCopyLock);
            const auto w = a.work.done;
            const auto pending = a.pending();
            IOLockUnlock(fCopyLock);
            GOPLOG("swap-v2 submitted=%llu base=%llu cursor=%llu fold=%llu other=%llu pending=%llu\n",
                   fSubmitted, w.base + q.dpBase, w.cursor, w.folded, w.other, pending);
            GOPLOG("swap-v2 driver=%llu family=%llu replaced=%llu undrawn=%llu discard=%llu untracked=%llu\n",
                   q.driver, d.total(), w.replaced, w.undrawn, w.discarded, q.untracked);
            GOPLOG("swap-v2 clean obsolete=%llu noop=%llu marked=%llu dummy=%llu clear=%llu other_drop=%llu\n",
                   d.obsolete, d.noop, d.marked, d.dummy, d.clear, d.other);
            GOPLOG("swap-v2 cancel=%llu abort=%llu expiry=%llu reject=%llu cancel_calls=%llu overlap=%llu\n",
                   d.cancel, d.abort, d.expiry, d.reject, q.cancels.requests(), q.cancels.overlap());
            const auto &f = fFrameInfoStats;
            const auto &t = a.delivery;
            GOPLOG("swap-v2 packets=%llu send_err=%llu no_port=%llu first_ok_packet=%llu last_err_us=%llu after_3s=%llu\n",
                   f.packets, f.sendErrors, f.noPort, t.firstOK, t.lastErrorUs, t.late);
        }();
        uint64_t reportNs=0;
        absolutetime_to_nanoseconds(reportNow, &reportNs);
        [&]() __attribute__((noinline)) {
            const PianoGpuQualificationDisplay evidence={reportNs/1000,periodNs/1000,fSubmitted,fFrames,fDropped,fCopies,
                fCopies?fCopyNs/fCopies/1000:0,fCopyMaxNs/1000,fCopies?fPrepareNs/fCopies/1000:0,
                fCopies?fReadNs/fCopies/1000:0,fCopies?fConvertNs/fCopies/1000:0,fCopies?fWriteNs/fCopies/1000:0};
            qualificationDisplay(&evidence);
        }();
        if (fCopiesSkipped)
            GOPLOG("%llu copies skipped for newer ones\n", fCopiesSkipped);
        GOPLOG("at most %llu frames in a second\n", fPeakFps);
        [&]() __attribute__((noinline)) {
            unsigned held = 0;
            const gophold::Stats holds = gophold::snapshot(&held);
            auto &h = fSwapTimeline->hold;
            if (holds.taken + holds.expired + h.expired + h.cursorBypasses == h.reported)
                return;   // nothing new since the last line
            h.reported = holds.taken + holds.expired + h.expired + h.cursorBypasses;
            GOPLOG("display holds: %llu taken, %llu ended, %llu refused, %llu strays, %llu dropped, %llu expired, %u out; %llu swaps waited "
                   "(%llu checks), %llu dropped on expired holds, %llu held sights unticketed, %llu cursor hold bypasses%s\n",
                   holds.taken, holds.ended, holds.refused,
                   holds.strays, holds.dropped, holds.expired, held, h.deferredSwaps, h.deferrals, h.expired, h.unticketed,
                   h.cursorBypasses, h.kick ? "" : " (no kick: ticks only)");
        }();
        [&]() __attribute__((noinline)) {
            const bool cursorPlane = cursorPlaneEnabled();
            const uint64_t planeSwaps = __atomic_load_n(&fPlaneSwaps, __ATOMIC_RELAXED);
            const uint64_t planeMoves = __atomic_load_n(&fPlaneMoves, __ATOMIC_RELAXED);
            auto &refused = fSwapTimeline->refused;
            uint64_t totalRefused = 0;
            for (unsigned i = 1; i < unsigned(PianoDpuCursorResult::count); ++i) {
                refused[i] = __atomic_load_n(&fPlaneRefusals[i], __ATOMIC_RELAXED);
                totalRefused += refused[i];
            }
            const uint64_t flipNow[] = {fFlipCopies, fCursorForced, fReadOnlyPrepares, fMapFailures, planeSwaps, planeMoves,
                                        uint64_t(cursorPlane), totalRefused};
            const bool flipChanged = memcmp(flipNow, fFlipLogged, sizeof flipNow) != 0;
            if (fFlipMode && (flipChanged || reportNow >= fFlipLogNext)) {
                auto &refusals = fSwapTimeline->refusals;
                size_t used = 0;
                refusals[0] = 0;
                for (unsigned i = 1; i < unsigned(PianoDpuCursorResult::count) && used < sizeof refusals; ++i) {
                    if (!refused[i]) continue;
                    used += size_t(snprintf(refusals + used, sizeof refusals - used, "%s%s=%llu", used ? "," : "",
                                            kPianoDpuCursorResults[i], static_cast<unsigned long long>(refused[i])));
                }
                // The route refusals by their check: "route.pipe1-qseed=N" after the total "route=N" (PianoDpu's cursorRoute names it).
                for (const RouteRefusalCount &slot : gPlaneRouteRefusals) {
                    if (used >= sizeof refusals) break;
                    const uint32_t reason = __atomic_load_n(&slot.reason, __ATOMIC_ACQUIRE);
                    if (!reason) continue;
                    char name[32];
                    pianoDpuRouteReasonName(reason, name, sizeof name);
                    used += size_t(snprintf(refusals + used, sizeof refusals - used, "%sroute.%s=%llu", used ? "," : "", name,
                                            static_cast<unsigned long long>(__atomic_load_n(&slot.count, __ATOMIC_RELAXED))));
                }
                [&]() __attribute__((noinline)) {
                    GOPLOG("flip mode: %llu swaps flipped (no copy, no refresh copies; %llu '&BGA', %llu of them UBWC), %llu copied (PianoDpu refused "
                          "them, is not serving, or a cursor was on the panel: %llu); surface maps: %llu prepared read-only, %llu failed; "
                          "cursor_plane=%s plane_swaps=%llu plane_moves=%llu plane_surface_changes=%llu plane_seed_changes=%llu "
                          "plane_cache_mode=%#x refusals=%s\n",
                          fFlips, fLosslessFlips, fSwapTimeline->compressedShown, fFlipCopies, fCursorForced, fReadOnlyPrepares, fMapFailures, cursorPlane ? "on" : "off",
                          static_cast<unsigned long long>(planeSwaps), static_cast<unsigned long long>(planeMoves),
                          static_cast<unsigned long long>(__atomic_load_n(&fPlaneSurfaceChanges, __ATOMIC_RELAXED)),
                          static_cast<unsigned long long>(__atomic_load_n(&fPlaneSeedChanges, __ATOMIC_RELAXED)),
                          __atomic_load_n(&fPlaneCacheMode, __ATOMIC_RELAXED), used ? refusals : "none");
                }();
                memcpy(fFlipLogged, flipNow, sizeof flipNow);
                fFlipLogNext = reportNow + 6 * tenSeconds;
            }
        }();
        [&]() __attribute__((noinline)) {
            // The flip trace's period (GopFlipTrace.h): the presents by kind and the suspicious events, the built-in display's.
            if (fExternal || fPhysical)
                return;
            using C = gopcompose::fliptrace::Count;
            uint64_t c[unsigned(C::count)];
            gFlipTrace->take(c);
            if (!c[unsigned(C::presents)])
                return;
            GOPLOG("flip trace: %llu presents (%llu base, %llu cursor-only, %llu both, %llu back to the boot framebuffer, %llu hides; "
                   "%llu not shown), %llu swap completions; suspicious: %llu a surface the swap replaced still scanned at its "
                   "completion, %llu a second base latched in one frame, %llu a cursor flush that took the mixer, %llu a layer set "
                   "change, %llu a surface written while it was on the panel (machdep.native_gop_flip_trace)\n",
                   c[unsigned(C::presents)], c[unsigned(C::base)], c[unsigned(C::cursorOnly)], c[unsigned(C::both)], c[unsigned(C::boot)],
                   c[unsigned(C::hide)], c[unsigned(C::refused)], c[unsigned(C::completions)], c[unsigned(C::retScanned)],
                   c[unsigned(C::sameFrame)], c[unsigned(C::cursorMixer)], c[unsigned(C::layersChanged)], c[unsigned(C::written)]);
            if (c[unsigned(C::cursorMerged)] || c[unsigned(C::cursorHeld)])
                GOPLOG("flip trace cursor: merged=%llu held=%llu hold_us_lt250=%llu lt1000=%llu lt4000=%llu lt8000=%llu ge8000=%llu\n",
                       c[unsigned(C::cursorMerged)], c[unsigned(C::cursorHeld)], c[unsigned(C::heldBelow250)],
                       c[unsigned(C::heldBelow1000)], c[unsigned(C::heldBelow4000)], c[unsigned(C::heldBelow8000)],
                       c[unsigned(C::heldAtLeast8000)]);
        }();
        if (fCursorJobs)
            GOPLOG("cursor: %llu updates of its old and new rectangles, mean %llu us max %llu us, last at (%d, %d)\n", fCursorJobs,
                  fCursorNs / fCursorJobs / 1000, fCursorMaxNs / 1000, fCursorX, fCursorY);
        if (fDeferred || fBehind)
            GOPLOG("%llu swaps completed once the copy thread was done (native-gop-display-defer=%u), mean %llu us max %llu us after "
                  "they were programmed; %llu times a newer swap was queued behind the one waiting (not stalls)\n", fDeferred, fDefer,
                  fDeferred ? fDeferNs / fDeferred / 1000 : 0, fDeferMaxNs / 1000, fBehind);
        [&]() __attribute__((noinline)) {
            if (fPipeline) {
                const gopticket::Stats &s = fTickets.stats, &p = fTicketsReported;
                const uint64_t used = s.used - p.used;
                GOPLOG("pipeline: use=%u tickets %llu (ready mask set %llu clear %llu, layers main-only %llu other %llu); PROGRAM took "
                       "%llu (%llu queued before it, mean lead %llu us; %llu excluded later GPU work, %llu sequences); no ticket %llu, "
                       "switch off %llu, stale %llu, ahead %llu, no answer %llu; pruned %llu cleared %llu failed %llu overflow %llu\n",
                       __atomic_load_n(&fPipelineUse, __ATOMIC_ACQUIRE), s.captured - p.captured, s.readySet - p.readySet,
                       s.readyClear - p.readyClear, s.mainOnly - p.mainOnly, s.otherLayers - p.otherLayers, used,
                       s.overlapped - p.overlapped, used ? (s.leadUs - p.leadUs) / used : 0, s.early - p.early, s.excluded - p.excluded,
                       s.program - p.program, s.off - p.off, s.stale - p.stale, s.ahead - p.ahead, s.noAnswer - p.noAnswer,
                       s.pruned - p.pruned, s.cleared - p.cleared, s.failed - p.failed, s.overflow - p.overflow);
                fTicketsReported = s;
            }
        }();
        if (fRefreshSkipped)
            GOPLOG("%llu refresh copies not needed (their frame's fence wait saw the GPU done)\n", fRefreshSkipped);
        if (fUnfinishedJobs || fRetries || fRefreshAborts)
            GOPLOG("%llu jobs left undrawn (the GPU had not finished their frame within %u ms, or a layer changed or was not ready), %llu tick "
                  "retries, %llu refresh copies cut short by a swap\n", fUnfinishedJobs, fGpuFenceWaitMs, fRetries, fRefreshAborts);
        fUnfinishedJobs = fRetries = fRefreshAborts = 0;
        fCursorJobs = fCursorNs = fCursorMaxNs = fDeferred = fDeferNs = fDeferMaxNs = fBehind = 0;
        if (fSubmitMatches || fSubmitMisses)
            GOPLOG("%llu swaps from submit to programmed mean %llu us max %llu us, %llu unmatched PROGRAMs\n",
                  fSubmitMatches, fSubmitMatches ? fSubmitNs / fSubmitMatches / 1000 : 0,
                  fSubmitMaxNs / 1000, fSubmitMisses);
        GOPLOG("scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
              fWakeLate, fWakeMaxNs / 1000000, fVBLLate, fVBLLateMaxNs / 1000000);
        if (fGpuWaits)
            GOPLOG("%llu copies waited for the GPU's fence, mean %llu us max %llu us, %llu gave up after %u ms; event %llu "
                  "slice %llu (completed fence waits by IRQ wake or safety poll)\n", fGpuWaits,
                  fGpuWaitNs / fGpuWaits / 1000, fGpuWaitMaxNs / 1000, fGpuTimeouts, fGpuFenceWaitMs, fGpuEventWakes,
                  fGpuSliceWakes);
        [&]() __attribute__((noinline)) {
            uint64_t checkEarly = 0, checkAdvanced = 0, checkUnknown = 0;
            uint64_t checkMaxDist = 0, earlyPicked = 0, earlyWriter = 0, earlyGlobal = 0;
            uint32_t earlySwap = 0;
            SwapState::SurfFencePick picks;
            if (fSwapTimeline) {
                auto &p = fSwapTimeline->surfFencePick;
                picks.hits = __atomic_exchange_n(&p.hits, 0, __ATOMIC_RELAXED);
                picks.misses = __atomic_exchange_n(&p.misses, 0, __ATOMIC_RELAXED);
                picks.kept = __atomic_exchange_n(&p.kept, 0, __ATOMIC_RELAXED);
                picks.saved = __atomic_exchange_n(&p.saved, 0, __ATOMIC_RELAXED);
                auto &c = fSwapTimeline->surfFenceCheck;
                const uint64_t earlySeen = __atomic_load_n(&c.early, __ATOMIC_ACQUIRE);
                if (earlySeen) {
                    earlySwap = __atomic_load_n(&c.earlySwap, __ATOMIC_RELAXED);
                    earlyPicked = __atomic_load_n(&c.earlyPicked, __ATOMIC_RELAXED);
                    earlyWriter = __atomic_load_n(&c.earlyWriter, __ATOMIC_RELAXED);
                    earlyGlobal = __atomic_load_n(&c.earlyGlobal, __ATOMIC_RELAXED);
                }
                checkEarly = __atomic_exchange_n(&c.early, 0, __ATOMIC_ACQ_REL);
                checkMaxDist = checkEarly ? __atomic_exchange_n(&c.maxDist, 0, __ATOMIC_RELAXED) : 0;
                checkAdvanced = __atomic_exchange_n(&c.advanced, 0, __ATOMIC_RELAXED);
                checkUnknown = __atomic_exchange_n(&c.unknown, 0, __ATOMIC_RELAXED);
                if (checkEarly && !earlySeen) {
                    earlySwap = __atomic_load_n(&c.earlySwap, __ATOMIC_RELAXED);
                    earlyPicked = __atomic_load_n(&c.earlyPicked, __ATOMIC_RELAXED);
                    earlyWriter = __atomic_load_n(&c.earlyWriter, __ATOMIC_RELAXED);
                    earlyGlobal = __atomic_load_n(&c.earlyGlobal, __ATOMIC_RELAXED);
                }
            }
            if (picks.hits || picks.misses || picks.kept || checkEarly || checkAdvanced || checkUnknown) {
                GOPLOG("surface fence: %llu picks used the surface's fence (mean %llu fences earlier than the ring's newest), %llu "
                       "surfaces the GPU never saw written, %llu kept the PROGRAM fence (GPU not answering or no surface page); check: early %llu (max distance %llu) advanced %llu unknown %llu\n",
                       static_cast<unsigned long long>(picks.hits),
                       static_cast<unsigned long long>(picks.hits ? picks.saved / picks.hits : 0),
                       static_cast<unsigned long long>(picks.misses),
                       static_cast<unsigned long long>(picks.kept),
                       static_cast<unsigned long long>(checkEarly), checkMaxDist,
                       static_cast<unsigned long long>(checkAdvanced),
                       static_cast<unsigned long long>(checkUnknown));
                if (checkEarly)
                    GOPLOG("surface fence EARLY prevented: swap %u picked %llu later writer %llu global-at-program %llu\n",
                           earlySwap, earlyPicked, earlyWriter, earlyGlobal);
            }
        }();
        [&]() __attribute__((noinline)) {
            if (fExternal) return;
            const auto &s = *fSwapTimeline;
            const auto read = [](const uint64_t *c, gopfence::Source source) {
                return __atomic_load_n(&c[unsigned(source)], __ATOMIC_RELAXED);
            };
            using S = gopfence::Source;
            GOPLOG("fence acquire since start: flips surface/global/none %llu/%llu/%llu, wait us %llu/%llu/%llu, global fallbacks %llu\n",
                   read(s.acquireFlips, S::surface), read(s.acquireFlips, S::global), read(s.acquireFlips, S::none),
                   read(s.acquireWaitNs, S::surface) / 1000, read(s.acquireWaitNs, S::global) / 1000,
                   read(s.acquireWaitNs, S::none) / 1000, __atomic_load_n(&s.acquireFallbacks, __ATOMIC_RELAXED));
        }();
        if (fFrameInfoMode) {
            const auto &f = fFrameInfoStats;
            if (f.stamped + f.unstamped + f.packets != fFrameInfoLogged) {
                fFrameInfoLogged = f.stamped + f.unstamped + f.packets;
                GOPLOG(GOP_FRAME_INFO_STATS_FORMAT, fFrameInfoMode,
                       __atomic_load_n(&fFrameInfoPhaseUs, __ATOMIC_ACQUIRE), __atomic_load_n(&fFrameInfoSend, __ATOMIC_ACQUIRE),
                       __atomic_load_n(&fFrameInfoStats.queries, __ATOMIC_RELAXED), f.masks, f.badMasks, f.stamped, f.unstamped,
                       f.held, f.packets, f.sendErrors, f.notAdvancing, f.noPort);
            }
        }
        if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
            FencePollTiming samples[2];
            IOLockLock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                samples[arm] = fFencePollTiming[arm];
                fFencePollTiming[arm] = {};
            }
            IOLockUnlock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                const auto &s = samples[arm];
                if (s.waits)
                    GOPLOG("GPU fence poll %s: %llu waits, %llu sleeps, %llu us total sleep, %llu sleeps over 2 ms\n",
                           arm ? "deadline" : "legacy", s.waits, s.sleeps, s.sleepNs / 1000, s.lateSleeps);
            }
        }
        fRefreshSkipped = 0;
        fGpuWaits = fGpuWaitNs = fGpuWaitMaxNs = fGpuTimeouts = 0;
        fGpuEventWakes = fGpuSliceWakes = 0;
        fSubmitMatches = fSubmitMisses = fSubmitNs = fSubmitMaxNs = 0;
        fPeakFps = 0;
        fWakeLate = fWakeMaxNs = fVBLLate = fVBLLateMaxNs = 0;
        fCopies = fCopyNs = fCopyMaxNs = fPrepareNs = fReadNs = fConvertNs = fWriteNs = 0;
    }
    if (fPhysical) {
        tickDp_gated(false);
        return kIOReturnSuccess;
    }
    // D6: no tick while the second display is disconnected and nothing is queued (a submitted swap calls this anyway).
    if (fExternal && !fPlugged && !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        if (fVblankArmed) vblankArm(false);   // K11 #6: the stops disarm the vsync client with the tick
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    // No queue tick while nothing needs one. Completion and new swaps call this directly.
    bool vsyncClients = false;
#if NATIVE_GOP_IOMFB_ABI == 2
    vsyncClients = !fExternal && at<void *>(this, kVsyncClients) != nullptr;
#endif
    const bool timedHeld = waitingForTime || waitingForHold;
    if (fFrames != frames || at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) || fPipe.pending || fPipe.refreshLeft ||
        __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) || vsyncClients || timedHeld)
        noteDpuActivity();
    if (!vsyncClients && !timedHeld && gopcompose::vblIdleStops(fFlipMode || fVblIdleStop, fPipe.refreshLeft, __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE),
                                 fPipe.pending, at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr)) {
        if (!fVblIdle) {
            fIdleStops++;
            // Keep two frames for the gaps between closely spaced swaps.
            const uint64_t idlePeriod = fTimedPeriod ? fTimedPeriod : refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz));
            fVBLDue = mach_absolute_time() + idlePeriod * goptimed::VblankPhase::kIdleFrames;
        }
        fVblIdle = true;
        const bool keepPeriod = fTimedEstimate && timedVblankEligible();
        const bool completionGrace = fSwapTimeline->completionVbl.left != 0;
        if (!fExternal && !(fPowerPublished && !fPowerPublishedOn) &&
            (completionGrace || (fVblankArmed && (keepPeriod || cursorVblankEligible())))) {
            if (fVBLDue > mach_absolute_time())
                return fVBL->wakeAtTime(fVBLDue);
            if (fVblankArmed) {
                vblankArm(false, keepPeriod);
                __atomic_fetch_add(&gIdleVblankDisarms, 1, __ATOMIC_RELAXED);
            }
        }
        if (fVblankArmed) vblankArm(false);
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    if (fVblIdle)
        fVBLDue = 0;   // the idle deadline is not part of the active refresh grid
    fVblIdle = false;
    // The display off: no tick while nothing needs one (the panel is dark; a submitted swap calls this anyway, the power-on restarts it).
    if (gopcompose::vblStops(fVblDarkStop, fPowerPublished && !fPowerPublishedOn, fPipe.refreshLeft,
                             __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE), fPipe.pending,
                             at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr)) {
        if (!fVblStopped && (++fVblStops <= 4 || fVblStops % 64 == 0))
            GOPLOG("display off: the VBL tick stopped, nothing queued or to refresh (stop %u; native-gop-display-vbl=0 keeps it)\n", fVblStops);
        fVblStopped = true;
        if (fVblankArmed) vblankArm(false);   // K11 #6: dark means no vsync kicks either
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    fVblStopped = false;
    uint64_t period;
    nanoseconds_to_absolutetime(1000000000ULL / fRefreshHz, &period);
    // K11 #6: the DPU's vsync (SPI 83) ticks while its interrupt is live: the client armed, fVBL the leash only (2.5
    // frames without a vsync: one miss; three: the software timer returns). The tick runs at the true frame start now,
    // so the refresh grid keeps its phase through fVBLDue.
    if (vblankReady()) {
        if (!fVblankArmed) vblankArm(true);
        if (fVblankArmed) {
            fVBLDue = fRefreshContract ? goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period)
                                       : mach_absolute_time() + period;
            return fVBL->setTimeoutUS(2500000 / fRefreshHz);
        }
    } else if (fVblankArmed)
        vblankArm(false);
    if (fRefreshContract) {   // GopRefresh.h nextDeadline: on a grid one period apart; a submission mid-period keeps the phase
        fVBLDue = pacedWake ? pacedWake : goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period);
        return fVBL->wakeAtTime(fVBLDue);
    }
    fVBLDue = mach_absolute_time() + period;
    return fVBL->setTimeoutUS(1000000 / fRefreshHz);
}

// The family work loop serializes all three queues, including transfers
// between the fence and ready lists. A lockless empty snapshot can retire
// a surface between unlink and enqueue.
bool NativeGopDisplay::swapActive_gated() const
{
    auto *self = const_cast<NativeGopDisplay *>(this);
    return fSwapTimeline->submitting || !fSwapTimeline->flight.empty() || at<IOMFBSwapIORequest *>(self, kCurrentSwap) ||
           at<IOMFBSwapIORequest *>(self, kSwapQueueFirst) || at<IOMFBSwapIORequest *>(self, kFenceQueueFirst);
}

void NativeGopDisplay::swapChanged_gated(uint32_t aborted)
{
    if (!fModeGateAttached || fModeClosing || fExternal)
        return;
    if (aborted)
        fSwapTimeline->onAbortSwap(aborted);
    if (!swapActive_gated() && fSwapTimeline->outstandingCount)
        fSwapTimeline->reconcileIdleQueue();
    fModeGate->commandWakeup(&fSwapTimeline, false);
}

IOReturn NativeGopDisplay::swap_cancel(GopCancelID id)
{
    return fSwapTimeline->accounting.queue.cancels.observe(current_thread(),
        [&] { return IOMobileFramebufferLegacy::swap_cancel(id); });
}

IOReturn NativeGopDisplay::swap_cancel_all(GopCancelCutoff cutoff)
{
    return fSwapTimeline->accounting.queue.cancels.observe(current_thread(),
        [&] { return IOMobileFramebufferLegacy::swap_cancel_all(cutoff); });
}

// The family calls the bool completion directly here, bypassing slot 416.
IOReturn NativeGopDisplay::dropSwap_gated(IOMFBSwapIORequest *swap, bool complete)
{
    fSwapTimeline->accounting.queue.drop(swap);
    traceDrop(swap);
    const uint32_t id = swap ? at<uint32_t>(swap, kSwapID) : 0;
    const auto status = IOMobileFramebufferLegacy::dropSwap_gated(swap, complete);
    swapChanged_gated(id);
    return status;
}

// The family's function has no status: its return register holds the owning client's pointer (rea-1222/REA-audit-family-returns-1224.md N2),
// and every path that returns has marked the swap aborted and released its surfaces. The caller releases the swap afterwards.
IOReturn NativeGopDisplay::abort_swap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *head,
                                            IOMFBSwapCompletionState state)
{
    const uint32_t id = swap ? at<uint32_t>(swap, kSwapID) : 0;
    fSwapTimeline->accounting.queue.aborted(swap, unsigned(state), current_thread());
    traceDrop(swap);
    IOMobileFramebufferLegacy::abort_swap_gated(swap, head, state);
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) != swap)
        swapChanged_gated(id);
    return kIOReturnSuccess;
}

// kIOReturnSuccess: the family retired the current swap (it releases it and clears kCurrentSwap). Its own return register is the leftover
// of a void trace call, 0x318001ea on a normal completion (rea-1222/REA-swap-complete-return-1224.md), and it records the finished ID in
// kLastCompletedSwap only for drop reasons 0 and 15, while this driver also programs a swap with bit 3 alone.
IOReturn NativeGopDisplay::swap_complete_gated()
{
    IOMFBSwapIORequest *cur = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const uint32_t curID = cur ? at<uint32_t>(cur, kSwapID) : 0;
    IOMobileFramebufferLegacy::swap_complete_gated();
    if (!cur || at<IOMFBSwapIORequest *>(this, kCurrentSwap) == cur)
        return kIOReturnNotReady;
    if (fSwapTimeline->completingCursor)
        fSwapTimeline->noteFinished(curID);
    else
        fSwapTimeline->noteComplete(curID);
    swapChanged_gated();
    return kIOReturnSuccess;
}

void NativeGopDisplay::swapEdge_gated(uint64_t now)
{
    if (!fModeGateAttached || fModeClosing || fExternal)
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    fSwapTimeline->noteVblank(0, ns);
    if (fSwapTimeline->completionVbl.left)
        --fSwapTimeline->completionVbl.left;   // one family vsync delivered after the latest completion
    swapChanged_gated();
}

IOReturn NativeGopDisplay::waitForSwap_gated(uint32_t id, uint32_t options, uint64_t deadline)
{
    const uint64_t entry = fSwapTimeline->vblankCount;
    auto &dropped = fSwapTimeline->droppedWaits;
    const bool droppedTarget = fSwapTimeline->isAborted(id);
    dropped.waits += droppedTarget;
    for (;;) {
        if (!fModeGateAttached || fModeClosing || !presentationOnline() ||
            ((at<uint8_t>(this, kHardwareStarted) & 1u) && !at<uint32_t>(this, kHardwarePowered)))
            return kIOReturnOffline;
        const bool active = swapActive_gated();
        auto d = fSwapTimeline->evaluate(id, options, 0, entry, active);
        // A full ID table can evict a live request while a screenshot
        // pins the FIFO and more submissions queue. The gate still owns
        // the request lists, so an eviction never proves retirement.
        if (id && active && fSwapTimeline->evicted && d.verdict == gopswap::WaitVerdict::CompleteNow) {
            auto *current = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
            bool live = (current && at<uint32_t>(current, kSwapID) == id) || fSwapTimeline->flight.contains(id);
            const decltype(kSwapQueueFirst) heads[] = {kSwapQueueFirst, kFenceQueueFirst};
            for (auto head : heads)
                for (auto *it = at<IOMFBSwapIORequest *>(this, head); it && !live; it = at<IOMFBSwapIORequest *>(it, kSwapNext))
                    live = at<uint32_t>(it, kSwapID) == id;
            if (live)
                d.verdict = options & gopswap::kSwapWaitNonBlocking ? gopswap::WaitVerdict::NonBlockingBusy
                                                                    : gopswap::WaitVerdict::BlockForRetirement;
        }
        if (d.verdict == gopswap::WaitVerdict::CompleteNow) {
            if (droppedTarget) {
                const auto &tl = *fSwapTimeline;
                if (tl.hasCompleted && gopswap::seqAtLeast(tl.completedSwapID, id))
                    ++dropped.latched;
                else
                    ++dropped.idle;
            }
            ++fWaitReleased;
            return kIOReturnSuccess;
        }
        if (d.verdict == gopswap::WaitVerdict::NonBlockingBusy)
            return kIOReturnBusy;
        const uint64_t now = mach_absolute_time();
        if (deadline && now >= deadline) {
            ++fSwapTimeline->timeouts;
            dropped.timedOut += droppedTarget;
            return kIOReturnTimeout;
        }
        // An idle panel normally has no tick. Arm a single edge on demand.
        if (!id && fVblIdle && !fVBLDue && fVBL && !fVblStopped) {
            fVBLDue = now + refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz));
            fVBL->wakeAtTime(fVBLDue);
        }
        // Atomically release the gate so completion, cancel and stop can run.
        // Every wake uses the original deadline, even a spurious VBlank.
        const auto slept = deadline ? fModeGate->commandSleep(&fSwapTimeline, deadline, THREAD_ABORTSAFE)
                                    : fModeGate->commandSleep(&fSwapTimeline, THREAD_ABORTSAFE);
        if (slept == THREAD_INTERRUPTED)
            return kIOReturnAborted;
    }
}

IOReturn NativeGopDisplay::swap_wait(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    const IOReturn result = waitForSwap(client, swapID, options, timeout);
    GOP_TRACE(tracedPanel(), kPianoTraceSwapWait, swapID, uint32_t(result),
              (__atomic_load_n(&fSwapTimeline->completedSwapID, __ATOMIC_RELAXED) & 0xffffffu) | options << 24);
    return result;
}

IOReturn NativeGopDisplay::swap_start(unsigned int *swapID, IOUserClient *client)
{
    const IOReturn result = IOMobileFramebufferLegacy::swap_start(swapID, client);
    GOP_TRACE(tracedPanel(), kPianoTraceSwapStart, swapID ? *swapID : 0u, uint32_t(result),
              __atomic_load_n(&fSwapTimeline->completedSwapID, __ATOMIC_RELAXED));
    return result;
}

IOReturn NativeGopDisplay::waitForSwap(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    if (!presentationOnline())
        return kIOReturnOffline;
    const bool power = gopswap::isPowerWaitOption(options);
    if (!power && !(options & gopswap::kSwapWaitNonBlocking)) noteDpuActivity();
    if (power || fExternal || !fModeGate)
        return IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);
    uint64_t deadline = 0;
    if (timeout) {
        nanoseconds_to_absolutetime(gopswap::SwapChainTimeline::computeWaitBudgetNs(timeout), &deadline);
        deadline += mach_absolute_time();
    }
    return fModeGate->runAction([](OSObject *owner, void *target, void *flags, void *until, void *) {
        return static_cast<NativeGopDisplay *>(owner)->waitForSwap_gated(*static_cast<unsigned *>(target),
            *static_cast<unsigned *>(flags), *static_cast<uint64_t *>(until));
    }, &swapID, &options, &deadline);
}

// Diagnostic: record entry before the family can program the swap synchronously.
// This interval includes queueing, so it is not an IOSurface fence duration.
IOReturn NativeGopDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    if (fPhysical) {
        uint64_t generation = dpGeneration();
        if (!generation || !fModeWorkLoop)
            return kIOReturnOffline;
        // The generation must still match when the family actually queues the swap.
        return fModeWorkLoop->runAction([](OSObject *owner, void *record, void *user, void *result, void *epoch) {
            auto *display = static_cast<NativeGopDisplay *>(owner);
            if (!display->presentationOnline() || display->dpGeneration() != *static_cast<const uint64_t *>(epoch))
                return IOReturn(kIOReturnOffline);
            if (record)
                display->fSubmitTimes.record(gopsubmit::diagnosticID(static_cast<IOMFBSwapRec *>(record), NATIVE_GOP_IOMFB_ABI),
                                             mach_absolute_time());
            return display->IOMobileFramebufferLegacy::swap_submit(static_cast<IOMFBSwapRec *>(record),
                static_cast<IOUserClient *>(user), static_cast<unsigned int *>(result));
        }, this, rec, client, out, &generation);
    }
    if (!presentationOnline())
        return kIOReturnOffline;
    noteDpuActivity();
    uint32_t id = rec ? gopsubmit::diagnosticID(rec, NATIVE_GOP_IOMFB_ABI) : 0;
    if (rec)
        fSubmitTimes.record(id, mach_absolute_time());
    // The holds taken by now are the ones this swap waits for (GopDisplayHold.h).
    if (rec)
        GOP_TRACE(tracedPanel(), kPianoTraceSwapSubmit, id, gophold::newest(), 0);
    if (rec && fBacklightCallout)
        swapBrightness(reinterpret_cast<const uint8_t *>(rec));
    if (fExternal || !fModeGate)
        return getWorkLoop()->runAction([](OSObject *owner, void *record, void *user, void *result, void *) {
            auto *display = static_cast<NativeGopDisplay *>(owner);
            return display->IOMobileFramebufferLegacy::swap_submit(static_cast<IOMFBSwapRec *>(record),
                static_cast<IOUserClient *>(user), static_cast<unsigned int *>(result));
        }, this, rec, client, out);
    return fModeGate->runAction([](OSObject *owner, void *record, void *user, void *result, void *value) {
        auto *d = static_cast<NativeGopDisplay *>(owner);
        if (d->fModeClosing || !d->presentationOnline())
            return IOReturn(kIOReturnOffline);
        const auto submitted = *static_cast<uint32_t *>(value);
        auto &tl = *d->fSwapTimeline;
        const uint32_t prev = tl.submittedSwapID;
        const bool had = tl.hasSubmitted;
        ++d->fSwapTimeline->submitting;
        tl.noteSubmit(submitted);
        auto *reply = static_cast<unsigned int *>(result);
        const auto status = d->IOMobileFramebufferLegacy::swap_submit(static_cast<IOMFBSwapRec *>(record),
            static_cast<IOUserClient *>(user), reply);
        --d->fSwapTimeline->submitting;
        if (status != kIOReturnSuccess)
            tl.rollbackSubmit(submitted, prev, had);
        else if (reply && *reply && *reply != submitted) {
            tl.rollbackSubmit(submitted, prev, had);
            tl.noteSubmit(*reply);
        }
        d->swapChanged_gated();
        // The first frame after a rate change: WindowServer draws the next one, into the surface still on the panel, once this
        // returns. The latch ends the wait (the sleep opens the gate); a GPU that hangs ends it at the fence wait's guard, once.
        if (status == kIOReturnSuccess && submitted && tl.rateChanged) {
            uint64_t deadline = 0;
            nanoseconds_to_absolutetime(uint64_t(d->fGpuFenceWaitMs ? d->fGpuFenceWaitMs : 1000) * 1000000ull, &deadline);
            if (d->waitForSwap_gated(reply && *reply ? *reply : submitted, gopswap::kSwapWaitCompleted,
                                     mach_absolute_time() + deadline) == kIOReturnTimeout)
                tl.rateChanged = false;
        }
        return status;
    }, rec, client, out, &id);
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification. The copy worker orders the opt-in physical
// transition around the jobs it presents, outside this gate.
IOReturn NativeGopDisplay::do_power_state_change_gated()
{
#if NATIVE_GOP_IOMFB_ABI == 2
    static_assert(gopswapinfo::kSwapInfoHeld(2) + 6 == sizeof(IOMobileFramebufferLegacy));
    // Pin the first driver field and the hold ring past the generated base.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    static_assert(__builtin_offsetof(NativeGopDisplay, fRefreshHz) >= sizeof(IOMobileFramebufferLegacy));
    static_assert(__builtin_offsetof(NativeGopDisplay, fSwapInfo) >= sizeof(IOMobileFramebufferLegacy));
#pragma clang diagnostic pop
#endif
    if (!presentationOnline())
        return kIOReturnSuccess;
    bool on = at<uint32_t>(this, kSystemPowerState) && at<uint32_t>(this, kAPIPowerState);
    if (!on && fDisplayOn && fSwapTimeline)
        __atomic_store_n(&fSwapTimeline->bootCoverInterrupted, true, __ATOMIC_RELEASE);
    if (!on && fSwapTimeline)
        fSwapTimeline->rateChanged = false;   // the panel lets go of the frame, and a swap may wait for the next wake
    if (!on || on != fDisplayOn) {
        __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
        fTimedPhase.reset();
    }
    if (fPipeline && !on)
        fTickets.clear();
    if (!fExternal) {
        IOLockLock(fCopyLock);
        if (fCapture.setPower(on))
            fPanelNeedsFull = true;
        IOLockUnlock(fCopyLock);
    }
    if (fDpuNightShift && fNightShiftPower != int(on)) {
        const IOReturn status = nightShiftCall("PianoDpuNightShiftPower", reinterpret_cast<void *>(uintptr_t(on)));
        if (status == kIOReturnSuccess)
            fNightShiftPower = int(on);
        else
            GOPLOG("display %s: Night Shift power notification failed (%#x)\n", on ? "on" : "off", status);
    }
    if (fDirectEnabled && !on && !pausePresentation(false, true))
        return kIOReturnIOError;
    if (fDpuPanel || fDirectEnabled) {
        if (!on) {
            publishDisplayPower(false);
            if (fBacklightCallout)
                backlightCallout(false);
        }
        IOLockLock(fCopyLock);
        fPanelSystem = at<uint32_t>(this, kSystemPowerState);
        fPanelAPI = at<uint32_t>(this, kAPIPowerState);
        if (fPanelPower.request(on))
            IOLockWakeup(fCopyLock, &fSlot, true);
        const bool publishOn = on && fPanelPower.canPresent();
        IOLockUnlock(fCopyLock);
        if (fDirectEnabled && !on)
            resumePresentation();
        if (!on)
            dpuIdleDisplay(false);
        if (publishOn) {
            darkIdleLit();   // piano-dark-idle: the drivers back at their lit state first (the GPU's DDR vote before 120 Hz)
            dpuIdleDisplay(true);
            publishDisplayPower(true);
            if (fBacklightCallout)
                backlightCallout(true);
        }
    } else {
        if (on) {
            darkIdleLit();          // piano-dark-idle: the drivers back at their lit state first (the GPU's DDR vote before 120 Hz)
            dpuIdleDisplay(true);   // the panel back at 120 Hz before anything lights the backlight
        }
        if (!fExternal)
            publishDisplayPower(on);
        if (fBacklightCallout)
            backlightCallout(on);
        if (!on)
            dpuIdleDisplay(false);  // after the backlight is dark
    }
    if (fModeGateAttached)
        fModeGate->commandWakeup(&fPanelPower, false);
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    if (fPhysical)
        powerDp(on);
    __atomic_store_n(&fDisplayOn, on, __ATOMIC_RELEASE);
    at<uint32_t>(this, kHardwarePowered) = on;
    if (on && fDarkIdleOwner)
        pianodark::ownerFirstOn(gDarkIdle);   // piano-dark-idle: the display is WindowServer's now; every later off is real
    const bool holdChanged = gopswapinfo::setHeld<NATIVE_GOP_IOMFB_ABI>(this, fSwapInfoHoldEnabled, !on);
    if (holdChanged)
        __atomic_store_n(&gSwapInfoStats.holding, !on, __ATOMIC_RELAXED);
    GOPLOG("display %s\n", on ? "on" : "off");
    powerstate_notify(true, on);
    // Send the wake backlog before restarting an idle tick. There may be no
    // pending swap to drive a notification after a long sleep.
    if (on && holdChanged)
        flushSwapInfo_gated();
    if (on && !fDpuPanel && !fDirectEnabled && fVblIdle)
        swap_begin_gated();
    return kIOReturnSuccess;
}

// The PianoDpu slice service, looked up at once (now) or at most once a second (the swap
// path), retained once found.
IOService *NativeGopDisplay::dpuService(bool now)
{
    IOService *found = __atomic_load_n(&fDpuSlices, __ATOMIC_ACQUIRE);
    if (found)
        return found;
    if (!now) {
        const uint64_t t = mach_absolute_time();
        if (t < fDpuSlicesLookupNext)
            return nullptr;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuSlicesLookupNext = t + second;
    }
    OSDictionary *match = IOService::serviceMatching("PianoDpu");
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!dpu)
        return nullptr;
    if (!__atomic_compare_exchange_n(&fDpuSlices, &found, dpu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   // another caller was first
        dpu->release();
        return found;
    }
    GOPLOG("PianoDpu service found: %s\n", dpu->getName());
    return dpu;
}

// PianoDpu's idle refresh (DpuIdle.h): the display power. On returns once the panel runs the published 120 Hz again (PianoDpu
// bounds the wait: 150 ms; from a 10 Hz dark rate, or behind a transaction still in flight, up to ~0.7 s), so the backlight
// never lights a stretched frame; off only records it (the dark rate follows). Every
// change is sent, whatever PianoDpu's state: it answers Unsupported at once when its idle refresh cannot run on this boot.
// False: the display must stay dark (holdPanel).
bool NativeGopDisplay::dpuIdleDisplay(bool on)
{
    if (!fDpuIdle || !fDpuIdleDisplaySymbol)
        return true;
    IOService *dpu = dpuService(on);
    if (!dpu)
        return true;
    const IOReturn status = dpu->callPlatformFunction(fDpuIdleDisplaySymbol, false, reinterpret_cast<void *>(uintptr_t(on)), nullptr,
                                                      nullptr, nullptr);
    if (status == kIOReturnTimeout)
        GOPLOG("display on: PianoDpu's idle refresh was not back at 120 Hz within its wait; the backlight goes on anyway\n");
    return status != kIOReturnNotReady;
}

// Every call: "piano-display-power" (PianoPolicy, PianoBacklight, PianoKeyboard read it), and on a change of it a property-change
// message to the interested clients. Their handlers run here, inside the framebuffer's gated power change: they only record it.
void NativeGopDisplay::publishDisplayPower(bool on)
{
    if (fWakeFrameSync && !on)
        __atomic_store_n(&fWakeFrameOffAt, mach_absolute_time(), __ATOMIC_RELEASE);
    setProperty("piano-display-power", on);
    if (fPowerPublished && on == fPowerPublishedOn)
        return;
    endScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal);
    if (!on) {
        // Dark is a hard tick boundary, not an idle-state-dependent one. Drop
        // the grace debt: no client is waiting for a drawable edge while dark.
        if (fVblankArmed) vblankArm(false);
        fVBL->cancelTimeout();
        fVBLDue = 0;
        fVblIdle = true;
        fVblStopped = true;
        fSwapTimeline->completionVbl.left = 0;
    } else if (fVblStopped) {
        // Lit again: idle, not stopped. No tick starts here; the next swap, or a client that waits for a vblank, starts one.
        fVblStopped = false;
        fVblIdle = true;
    }
    if (!on) {
        __atomic_store_n(&fCursorDisplayOff, true, __ATOMIC_RELEASE);
        invalidateCursorHoldImage();
    }
    if (fFlipMode && !fExternal) {
        if (auto *dpu = dpuService(false)) {
            PianoDpuCursorRequest cursor{};
            cursor.op = on ? PianoDpuCursorOp::displayOn : PianoDpuCursorOp::displayOff;
            if (sendCursor(dpu, cursor) == kIOReturnOffline)
                markScaleTerminal();
        }
    }
    if (on) __atomic_store_n(&fCursorDisplayOff, false, __ATOMIC_RELEASE);
    fPowerPublished = true;
    fPowerPublishedOn = on;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-display-power"));
    if (!on)
        darkIdleDark();   // piano-dark-idle: the drivers' dark branches follow this message
}

// piano-backlight=2: every call, with both power states as they are (PianoBacklight logs their raw values, so an intermediate state
// WindowServer might use for dimming shows up), only records a request there: nothing waits for the backlight's I2C.
// The double as signed 16.16 with integer operations only (kernel code; the same as PianoBacklight's nitsFixedFromDouble, whose
// host test covers it): 0 for a negative, zero, NaN or infinite value, saturated at INT32_MAX.
static inline int32_t swapNitsFixed(uint64_t bits)
{
    const uint32_t exponent = uint32_t(bits >> 52) & 0x7ffu;
    if ((bits >> 63) || exponent == 0 || exponent == 0x7ffu)
        return 0;
    const uint64_t mantissa = (bits & ((uint64_t(1) << 52) - 1)) | (uint64_t(1) << 52);
    const int shift = int(exponent) - 1075 + 16;
    if (shift >= 0)
        return shift > 10 ? INT32_MAX : (mantissa << shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa << shift);
    return shift <= -64 ? 0 : (mantissa >> -shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa >> -shift);
}

// 2026-11-21: a swap that carries WindowServer's brightness (CoreBrightness's slider, keys and ramps) hands the nits, as 16.16,
// to PianoBacklight, which clamps, tells the user's moves from the ramps and applies them (BRIGHTNESS-SLIDER.md).
void NativeGopDisplay::swapBrightness(const uint8_t *rec)
{
    if (!kRecBrightnessKnown || !(rec[kRecBrightnessSet] & 1))
        return;
    uint64_t bits = 0;
    memcpy(&bits, rec + kRecBrightnessNits, sizeof bits);
    const int32_t fixed = swapNitsFixed(bits);
    if (fixed == fSwapNitsLast)
        return;
    fSwapNitsLast = fixed;
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching(pianobacklight::kServiceClass);
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight)
            return;
        fBacklight = backlight;
    }
    const IOReturn r = fBacklight->callPlatformFunction("PianoBacklightNits", false, reinterpret_cast<void *>(uintptr_t(uint32_t(fixed))),
                                                        nullptr, nullptr, nullptr);
    if (++fSwapNitsSent <= 8 || fSwapNitsSent % 64 == 0)
        GOPLOG("PianoSwapBrightnessV1 swap brightness 16.16 %d to PianoBacklight: %#x (%u sent)\n", fixed, r, fSwapNitsSent);
}

void NativeGopDisplay::backlightCallout(bool on)
{
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching(pianobacklight::kServiceClass);
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight) {
            GOPLOG("display %s: no PianoBacklight service yet (it reads piano-display-power when it starts)\n",
                  on ? "on" : "off");
            return;
        }
        fBacklight = backlight;
    }
    const uintptr_t system = at<uint32_t>(this, kSystemPowerState), api = at<uint32_t>(this, kAPIPowerState);
    fBacklight->callPlatformFunction("PianoBacklightDisplay", false, reinterpret_cast<void *>(uintptr_t(on)),
                                     reinterpret_cast<void *>(system), reinterpret_cast<void *>(api), nullptr);
}

// The copy worker drains the in-flight job before it gets here. On wake the
// work loop publishes display power and allows the backlight to light again.
// False: PianoDpu could not verify the scan-out on both links and keeps the flips
// paused. The display then stays dark and the touch parked, as Linux neither lights the
// backlight nor resumes the panel's touch after a failed enable (drm_panel.c, drm_panel_prepare / _enable).
bool NativeGopDisplay::setPanelPower(bool on, uintptr_t system, uintptr_t api)
{
    void *const enable = reinterpret_cast<void *>(uintptr_t(on));
    if (on) {
        if (fPanelNeedsWake) {
            IOService *dpu = dpuService(true);
            const IOReturn result = dpu ? dpu->callPlatformFunction("PianoDpuPanel", false, enable, nullptr, nullptr, nullptr)
                                        : kIOReturnNotReady;
            if (result == kIOReturnOffline) {
                GOPLOG("panel wake: no verified scan-out on both links; the display goes offline\n");
                return false;
            }
            if (result != kIOReturnSuccess) {
                GOPLOG("panel wake failed (%#x), keeping touch parked and both lamps off\n", result);
                return true;   // still wanted: the next power-on asks again
            }
            fPanelNeedsWake = false;
        }
        if (fPanelTouch)
            fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, enable, nullptr, nullptr, nullptr);
        OSSafeReleaseNULL(fPanelTouch);
        return true;
    }

    if (fPanelBacklightOnly)
        return true;   // the display gate has already queued the backlight blank
    IOService *dpu = dpuService(true);
    IOService *backlight = pianobacklight::service();
    if (!dpu || !backlight || !fBacklightCallout || backlight->callPlatformFunction(
            pianobacklight::kFunctionDisplay, false, nullptr, reinterpret_cast<void *>(system), reinterpret_cast<void *>(api),
            this) != kIOReturnSuccess) {
        GOPLOG("panel sleep refused: DPU service or confirmed backlight blank unavailable\n");
        return true;
    }
    // PianoDpu's display-off gate (machdep.piano_dpu_panel bit 0 with piano-dark-idle bit 0): not wanted now, the backlight-only
    // display off stands and the touch keeps scanning (an older PianoDpu without the query answers unsupported: go on as before).
    if (dpu->callPlatformFunction("PianoDpuPanelWanted", false, nullptr, nullptr, nullptr, nullptr) == kIOReturnNotReady)
        return true;
    if (fPanelWantsTouch) {
        if (!fPanelTouch) {
            OSDictionary *match = IOService::serviceMatching(pianotouch::kServiceClass);
            fPanelTouch = match ? IOService::copyMatchingService(match) : nullptr;
            OSSafeReleaseNULL(match);
        }
        if (!fPanelTouch || fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, nullptr, nullptr, nullptr,
                                                            nullptr) != kIOReturnSuccess) {
            GOPLOG("panel sleep refused: touch SPI did not park\n");
            return true;
        }
    }
    const IOReturn result = dpu->callPlatformFunction("PianoDpuPanel", false, nullptr, nullptr, nullptr, nullptr);
    // A refusal after DCS started, or by a quarantined scan-out, still needs the wake call to learn whether the panel may light.
    fPanelNeedsWake |= result == kIOReturnSuccess || result == kIOReturnIOError || result == kIOReturnOffline;
    if (result != kIOReturnSuccess && result != kIOReturnNotReady)
        GOPLOG("panel sleep refused by PianoDpu (%#x)\n", result);
    return true;
}

// AppleParavirtDisplay::program_hardware_gated (its slot 473): show the swap, then complete it. Every layer the swap hands over goes into
// the composition (GopCompose.h, since 2026-11-12): layer 0 the frame at (0, 0), layer 1 WindowServer's cursor at its origin (it swaps
// the cursor as a layer of its own, also alone: 'swap layers 0x2: 1: 128x128'), layers 2 and 3 only logged (no position is known for
// them; none was seen with a surface). The swap completes at once, unless the copy thread is reading a surface it takes off the screen
// (native-gop-display-defer=1) or, in flip mode, until its own job is done: then jobDoneAction completes it.
void NativeGopDisplay::program_hardware_gated(bool cursorPositionOnly)
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    const uint64_t submitted = fSubmitTimes.take(swapID);
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        fSubmitMatches++;
        fSubmitNs += waited;
        if (waited > fSubmitMaxNs)
            fSubmitMaxNs = waited;
    } else {
        fSubmitMisses++;
    }
    auto &layers = fSwapTimeline->layers;
    layers = {};
    layers.mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1);
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++)
        layers.surface[layer] = (layers.mask >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
    if (layers.mask & 2) {   // unaligned words
        memcpy(&layers.x1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1X, sizeof(layers.x1));
        memcpy(&layers.y1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1Y, sizeof(layers.y1));
    }
    // MaxNumLayers=2 (the cursor's own layer) lets CA detach: whatever slot it uses, layer 0 stays the desktop and layer 1
    // the cursor (GopLayerRoles.h). One layer: the slots are the roles, as before.
    const bool roleMapped = fMaxLayers > 1;
    gopcompose::SlotKind kinds[kSwapLayerCount] = {};
    if (roleMapped)
        for (unsigned i = 0; i < kSwapLayerCount; i++) {
            if (!(layers.mask >> i & 1))
                continue;
            memcpy(&layers.destination[i], reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect + 16 * i,
                   sizeof(layers.destination[i]));
            layers.geometryMask |= 1u << i;
            if (cursorPositionOnly) {
                kinds[i] = gopcompose::SlotKind::cursor;   // the sole changed slot; never reinterpret it as another buffer
                continue;
            }
            if (const auto *surface = static_cast<const IOSurface *>(layers.surface[i])) {
                const uint32_t format = ioSurfacePixelFormat(surface);
                kinds[i] = gopcompose::slotKind(i, format, ioSurfaceWidth(surface), ioSurfaceHeight(surface), fVideo.v_width,
                                                fVideo.v_height, !fExternal, layers.destination[i]);
            }
        }
    bool cursorSwap = layers.surface[1] != nullptr;
    if (roleMapped) {
        cursorSwap = false;
        for (unsigned i = 0; i < kSwapLayerCount; ++i)
            cursorSwap |= kinds[i] == gopcompose::SlotKind::cursor && layers.surface[i];
    }
    if (!fScaleWatching && fFlipMode && fCursorMode && cursorSwap && cursorPlaneEnabled())
        watchPresentation(); // receive DMA4 handoff and retirement notifications
    fSequence.next(swapID);
    if ((layers.mask & 1) && layers.surface[0] && (!roleMapped || kinds[0] == gopcompose::SlotKind::base)) {   // a new desktop frame
        uint32_t dirty[4];
        memcpy(dirty, reinterpret_cast<const uint8_t *>(swap) + kSwapDirtyRegion, sizeof(dirty));
        [&]() __attribute__((noinline)) {
            const bool valid = at<uint8_t>(swap, kSwapDirtyValid) & 1;
            layers.dirty = gopcompose::dirtyRegion(valid, dirty, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
            fPeriodFrames++;
            if (layers.dirty.known) {
                fDirtyFrames++;
                fDirtyFramesAll++;
            }
            // Another size, format or row length than the frame before (a display mode change): its region is about another picture.
            IOSurface *frame = static_cast<IOSurface *>(const_cast<void *>(layers.surface[0]));
            const uint32_t format = ioSurfacePixelFormat(frame), planes = ioSurfacePlaneCount(frame);
            const bool plane0 = planes && (gopcompose::baseFormat(format) || format == gopcompose::kFormatBGRALossless);
            const gopcompose::FrameLayout shape{ioSurfaceWidth(frame), ioSurfaceHeight(frame),
                plane0 ? ioSurfacePlaneBytesPerRow(frame, 0) : ioSurfaceBytesPerRow(frame),
                plane0 ? ioSurfacePlaneOffset(frame, 0) : ioSurfaceBaseOffset(frame), format, planes};
            const IOMemoryDescriptor *memory = ioSurfaceMemory(frame);
            const bool reallocated = frame == fPipe.layers.surface[0] && memory != fLastFrameMemory;
            if ((shape != fLastShape || reallocated) && fFrames && layers.dirty.known) {
                layers.dirty.known = false;
                if (++fShapeChanges <= 4)
                    GOPLOG("damage: swap %u's frame is a %llux%llu surface of another shape than the last one: composed whole\n", swapID,
                           ioSurfaceWidth(frame), ioSurfaceHeight(frame));
            }
            fLastShape = shape;
            fLastFrameMemory = memory;
            if (!fExternal && !fPhysical && (shape.width != pianodpu::kPanelWidth || shape.height != pianodpu::kPanelHeight)) {
                gopdirect::Rect src, dst;
                const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
                memcpy(&src, bytes + kSwapLayerSourceRect, sizeof src);
                memcpy(&dst, bytes + kSwapLayerDestRect, sizeof dst);
                const auto size = gopdirect::scaledBase(src, dst, shape.width, shape.height);
                if (size.scaled() && (!fScalerEnabled || watchPresentation())) {
                    layers.scaledWidth = size.width;
                    layers.scaledHeight = size.height;
                }
                if (!size.scaled() && !fScalerGeometryLogged) {
                    fScalerGeometryLogged = true;
                    GOPLOG("a frame of another size than the panel is not all of a desktop: drawn at its own size\n");
                }
            }
            // A swap that never reached this driver since the last frame (dropped, aborted, cancelled) took its change along: whole.
            if (fSequence.takeGap() && layers.dirty.known && fFrames) {
                layers.dirty.known = false;
                if (++fSwapGaps <= 4 || fSwapGaps % 100 == 0)
                    GOPLOG("damage: swap %u does not follow the last one programmed (%llu such gaps): its frame is composed whole\n", swapID,
                           fSwapGaps);
            }
            // The first regions, with the layer's own rectangles beside them (what WindowServer means by them is read from these lines).
            if (fDamageMode && (valid || fDirtyLogs < 2) && fDirtyLogs < 12) {
                [&]() __attribute__((noinline)) {
                    fDirtyLogs++;
                    uint32_t source[4], dest[4];
                    memcpy(source, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect, sizeof(source));
                    memcpy(dest, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect, sizeof(dest));
                    GOPLOG("dirty region of swap %u: valid %u words %u %u %u %u -> %s %d,%d %dx%d; layer 0 source %u,%u %ux%u dest %u,%u %ux%u\n",
                           swapID, valid ? 1u : 0u, dirty[0], dirty[1], dirty[2], dirty[3],
                           layers.dirty.known ? (layers.dirty.rect.empty() ? "nothing changed:" : "rect") : "none (the frame is composed whole):",
                           layers.dirty.rect.x, layers.dirty.rect.y, layers.dirty.rect.w, layers.dirty.rect.h, source[0], source[1], source[2],
                           source[3], dest[0], dest[1], dest[2], dest[3]);
                }();
            }
            if (fDamageMode && fFrames == 99 && !fDirtyFramesAll)
                GOPLOG("damage: none of WindowServer's first 100 frames named a dirty region: every frame is composed whole\n");
        }();
    }
    noteLayers(layers, swapID);
    traceSwap(swapID, layers, kinds);
    auto &composed = fSwapTimeline->composed;
    auto &composedJob = fSwapTimeline->composedJob;
    composed = composedJob = layers;
    uint32_t readySlots = at<uint32_t>(swap, kSwapFenceReady);
    const unsigned prevCursorSlot = roleMapped ? fRoles.cursorSlot() : 1u;
    bool detachedOther = false;   // role-mapped: a slot the compositor cannot show holds a surface
    if (roleMapped) {
        const unsigned baseSlot = fRoles.baseSlot;
        fRoles.resolveInto(composed, layers, kinds, &fPipe.layers, readySlots);
        composedJob = composed;   // retain pending/high-slot references before the scanout view drops their mask bits
        if (fRoles.baseSlot != baseSlot)   // rare (a detach layout change): every change is logged
            GOPLOG("swap %u: the desktop moved from slot %u to slot %u; composed as layer 0\n", swapID, baseSlot,
                   unsigned(fRoles.baseSlot));
        // Direct scanout sees the roles too (layer 0 the desktop, layer 1 the cursor): its slot masks, ready bits and sources
        // must name the surfaces the job composes, or every detached layout is refused and dropped (review agy, Diff B P0).
        readySlots = fRoles.readyRoles();
        composed.mask &= 3u;
        for (unsigned i = 0; i < kSwapLayerCount; ++i)
            detachedOther |= fRoles.role(i) == gopcompose::SlotKind::other;
    }
    const unsigned cursorSlot = roleMapped ? fRoles.cursorSlot() : 1u;
    if (!fExternal && (composedJob.mask & 2) && composedJob.surface[1] && cursorSlot < kSwapLayerCount) {
        Rect src, dst;
        const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
        memcpy(&src, bytes + kSwapLayerSourceRect + 16 * cursorSlot, sizeof src);
        memcpy(&dst, bytes + kSwapLayerDestRect + 16 * cursorSlot, sizeof dst);
        const auto *surface = static_cast<const IOSurface *>(composedJob.surface[1]);
        composedJob.cursor = gopcompose::cursorGeometry(src, dst, uint32_t(ioSurfaceWidth(surface)), uint32_t(ioSurfaceHeight(surface)));
    }
    bool onlyCursorBits = layers.mask != 0;
    for (unsigned i = 0; i < kSwapLayerCount; ++i) {
        if (!(layers.mask >> i & 1u))
            continue;
        const bool bitIsCursor = roleMapped
            ? ((layers.surface[i] != nullptr && kinds[i] == gopcompose::SlotKind::cursor) ||
               (layers.surface[i] == nullptr && i == prevCursorSlot))
            : (i == 1u);
        if (!bitIsCursor) {
            onlyCursorBits = false;
            break;
        }
    }
    const bool isCursorOnlySwap = onlyCursorBits && (composedJob.mask & 1u) == 0 && (composedJob.mask & 2u) != 0;
    gopcompose::dropStaleCursorMove(composedJob, composed, fPipe.layers, swapID,
                                    fSwapTimeline->lastCursorSwapID, fSwapTimeline->hasCursorSwapID);
    fSwapTimeline->accounting.cursorOnly = isCursorOnlySwap && fCursorMode;
    if (isCursorOnlySwap)
        fSwapTimeline->markCursorSwap(swapID);
    noteIdleSwap(isCursorOnlySwap);
    const gopcompose::SwapLayers &scanoutView = composed;   // == layers on the one-layer contract
    uint8_t rawChanges = 0;
    if ((fDirectEnabled || fPhysical) && !cursorPositionOnly) {
        rawChanges = gopcompose::trackDirectSlots(scanoutView, readySlots, roleMapped, fDirectSlots, fDirectReadySlots);
    }
    if (!fCursorMode) {   // native-gop-display-cursor=0: layer 1 is neither drawn nor held
        composedJob.mask &= ~2u;
        composedJob.surface[1] = nullptr;
    }
    prepareProgrammed(swap, rawChanges, detachedOther, cursorPositionOnly);
}

// Activity before a swap is shown does not charge the GPU a composed frame.
void NativeGopDisplay::noteDpuActivity()
{
    if (fDpuActivitySymbol)
        if (IOService *dpu = __atomic_load_n(&fDpuSlices, __ATOMIC_ACQUIRE))
            dpu->callPlatformFunction(fDpuActivitySymbol, false, nullptr, nullptr, nullptr, nullptr);
}

void NativeGopDisplay::noteIdleSwap(bool cursorOnly)
{
    if (fDpuIdle && !fDpuSwaps && fDpuSwapSymbol) {
        if (IOService *dpu = dpuService(false))
            dpu->callPlatformFunction(fDpuSwapSymbol, false,
                cursorOnly ? reinterpret_cast<void *>(kPianoDpuSwapCursorOnly) : nullptr, nullptr, nullptr, nullptr);
    }
}

void NativeGopDisplay::prepareProgrammed(IOMFBSwapIORequest *swap, uint8_t rawChanges, bool detachedOther, bool cursorPositionOnly)
{
    const bool roleMapped = fMaxLayers > 1;
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    auto &composedJob = fSwapTimeline->composedJob;
    const auto &scanoutView = fSwapTimeline->composed;
    uint32_t fence = 0;
    pianodisplay::Fence producer;
    bool fenced = !cursorPositionOnly && gpuFence(&fence, fDirectEnabled ? &producer : nullptr);
    if (!fenced && fDirectEnabled && !cursorPositionOnly) {
        producer = {};
        fenced = gpuFence(&fence);   // A lease still requires its own producer snapshot.
    }
    // Snapshot the same raw slot and readiness as the job. A later swap
    // may replace it while this job waits for a producer or for panel wake.
    const auto videoSlot = roleMapped && !fExternal ? fRoles.videoSlot() : gopcompose::LayerRoles::kNoSlot;
    bool videoEdge = fPipe.videoSlot != videoSlot;
    for (unsigned i = gopcompose::kFirstPassThroughSlot; i < gopcompose::kLayers; ++i) {
        auto &input = fSwapTimeline->underlay[i];
        if (fRoles.role(i) != gopcompose::SlotKind::video) {
            input = {};
            continue;
        }
        if (composedJob.mask & (1u << i)) {
            const auto *surface = static_cast<const IOSurface *>(composedJob.surface[i]);
            input.surface = surface;
            input.memory = surface ? ioSurfaceMemory(surface) : nullptr;
            input.seed = surface ? ioSurfaceUnlockSeed(surface) : 0;
            const auto *data = reinterpret_cast<const uint8_t *>(swap);
            memcpy(&input.source, data + kSwapLayerSourceRect + 16 * i, sizeof(Rect));
            memcpy(&input.destination, data + kSwapLayerDestRect + 16 * i, sizeof(Rect));
        }
        const bool ready = (uint8_t(fRoles.kind[i]) & gopcompose::LayerRoles::kReady) != 0;
        if (ready && !input.ready && input.surface) {
            // The family can signal a retained decoder slot without sending
            // its IOSurface or crop again. Snapshot the completed revision.
            input.seed = ioSurfaceUnlockSeed(static_cast<const IOSurface *>(input.surface));
            if (i == videoSlot) videoEdge = true;
        }
        input.ready = ready;
    }
    gopcompose::LayerChange change;
    auto &job = fSwapTimeline->programmed;
    job = fPipe.swapJob(composedJob, fenced, fence, fFlipMode, &change, videoSlot, videoEdge);
    job.cursorPositionOnly = cursorPositionOnly && job.kind == Job::kCursor;
    job.surfaceAcquire = gopfence::surfaceEligible(fFlipMode, fGpuFences, fenced, fExternal, detachedOther,
        videoSlot != gopcompose::LayerRoles::kNoSlot, videoEdge, (composedJob.mask & 1u) && job.base,
        job.overlay && job.overlayChanged);
    if (job.surfaceAcquire) {
        uint64_t issued = 0;
        if (readGpuFenceSequence(&issued, nullptr)) {
            job.fenceSequence = issued;
            job.fence = fence = uint32_t(issued);
        }
    }
    // Ordinary acquires fall back to the PROGRAM watermark. The next queue
    // observation prunes their unused tickets when they leave the queue.
    if (fPipeline && !cursorPositionOnly && !job.surfaceAcquire) {
        const auto selection = fTickets.select(swap, swapID, ticketNowUs(),
            fFlipMode && __atomic_load_n(&fPipelineUse, __ATOMIC_ACQUIRE) != 0, fenced, fence);
        if (job.kind != Job::kNone) {
            job.fenced = selection.fenced;
            job.fence = selection.fence;
        }
        fenced = selection.fenced;
        fence = selection.fence;
    }
    if (fPhysical)
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots & 3u) == 0;
    if (fDirectEnabled) {
        if (job.kind == Job::kNone && rawChanges) {
            // Ignored slots can still invalidate the currently scanned frame.
            job.kind = Job::kFull;
            job.fenced = fenced;
            job.fence = fence;
            job.flip = true;
            job.serial = ++fPipe.serial;
            fPipe.snapshot(job);
        }
        job.scanoutActive = fDirectSlots;
        job.scanoutChanged = rawChanges;
        for (unsigned i = 0; i < 2; ++i) {
            if (rawChanges & (1u << i)) {
                const auto *surface = static_cast<const IOSurface *>(scanoutView.surface[i]);
                fSwapTimeline->sources[i] = surface ? gopcompose::ScanoutSource{producer, ioSurfaceMemory(surface), ioSurfaceUnlockSeed(surface)}
                                            : gopcompose::ScanoutSource{};
            }
            job.scanout[i] = fSwapTimeline->sources[i];
        }
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots) == 0;
        // The swap's rectangles are slot 0's: a desktop from another slot, or one under a detached video, is never handed off.
        if ((rawChanges & 1u) && job.base && !fRoles.baseSlot && !detachedOther) {
            gopdirect::Rect src, dst;
            const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
            memcpy(&src, bytes + kSwapLayerSourceRect, sizeof src);
            memcpy(&dst, bytes + kSwapLayerDestRect, sizeof dst);
            // A desktop of another size was found to be all of its surface on all of the panel (scaledBase, program_hardware_gated).
            job.scanoutFullscreen = job.scaledWidth || (gopdirect::fullPanel(src) && gopdirect::fullPanel(dst));
        }
    }
    if (job.video) {
        job.underlay = fSwapTimeline->underlay[videoSlot];
        if (composedJob.mask & (1u << videoSlot)) job.kind = Job::kFull;
        job.cursorPositionOnly = false;
    }
    traceJob(job, change);
    GOP_TRACE(tracedPanel(), kPianoTraceSwapProgram, at<uint32_t>(swap, kSwapID), job.fenced ? job.fence : 0, uint32_t(job.serial));
    admitProgrammed(swap, change);
}

void NativeGopDisplay::admitProgrammed(IOMFBSwapIORequest *swap, const gopcompose::LayerChange &change)
{
    const auto &job = fSwapTimeline->programmed;
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    for (const void *taken : change.taken)   // the layers' own references
        if (taken)
            reinterpret_cast<const OSObject *>(taken)->retain();
    if (change.base) {
        if (!fFrames++) {   // WindowServer's first frame: the verbose boot console stops drawing over the framebuffer
            if (!fExternal) {
                // Pausing the console leaves its progress meter drawing into the boot framebuffer.
                vc_progress_set(FALSE, 0);
                PE_initialize_console(nullptr, kPEDisableScreen);
            }
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            fFirstFrameMs = ns / 1000000ull;
            GOPLOG("first frame (swap %u)%s (at %llu ms)\n", swapID,
                   fExternal ? ": WindowServer draws on the second display" : "; boot console released from the screen", fFirstFrameMs);
        }
        uint64_t now = mach_absolute_time(), second = 0;
        fLastFrameTime = now;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
        if (fDpuSwaps && fDpuSwapSymbol) {   // PianoDpu's refresh policy: a frame is shown
            IOService *dpu = dpuService(false);
            if (dpu)
                dpu->callPlatformFunction(fDpuSwapSymbol, false, nullptr, nullptr, nullptr, nullptr);
        }
    }
    // The job and the completion rule in one step under the lock: the copy thread cannot take a job that reads a surface this swap
    // releases between the check and the offer (the offer merges such a job into this one, which reads only what stays on screen).
    retainJob(job);
    IOLockLock(fCopyLock);
    auto &admission = fSwapTimeline->admission;
    gopcompose::admitSwapInto(admission, fSlot, fBusy, job, change, fDefer);
    auto &flight = fSwapTimeline->flight;
    const bool wait = fPhysical ? admission.waitSerial > fDoneSerial : flight.mustWait(admission.waitSerial, fDoneSerial);
    fSwapTimeline->accounting.admit(swap, change, admission.hadJob, fPhysical && wait);
    if (wait) {
        if (fPhysical) {
            fWaitSerial = admission.waitSerial;
        } else {
            flight.push(swap, swapID, admission.waitSerial, mach_absolute_time(), fSwapTimeline->accounting.cursorOnly,
                        fSwapTimeline->trace.get(job.serial), fDoneSerial, job.kind == Job::kCursor && !job.ordered);
            fWaitSerial = flight.front().serial;
        }
    }
    if (wait && admission.abortBusy)   // the refresh in the way stops at its next row
        __atomic_store_n(&fAbortSerial, fBusy.serial, __ATOMIC_RELEASE);
    if (admission.hadJob) {
        if (admission.offer == gopcompose::Offer::Taken)
            fCopyRequestTime = mach_absolute_time();
        if (!fSwapTimeline->draining)
            IOLockWakeup(fCopyLock, &fSlot, true);
    }
    IOLockUnlock(fCopyLock);
    if (admission.hadJob && admission.offer == gopcompose::Offer::Merged) {
        if (!admission.displaced.refresh)
            fCopiesSkipped++;   // a swap's job the copy thread had no time for: this newer state replaces it
        releaseJob(admission.displaced);
    }
    admitScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal, job, change);
    for (const void *released : change.released)   // still held by any job that reads them
        if (released)
            reinterpret_cast<const OSObject *>(released)->release();
    if (wait) {
        fPipe.pending = true;
        fPipe.waitSerial = admission.waitSerial;
        if (fPhysical)
            fWaitingSwap = swap;
        else
            at<IOMFBSwapIORequest *>(this, kCurrentSwap) = nullptr;
        return;
    }
    traceComplete(fSwapTimeline->trace.get(job.serial), gopcompose::fliptrace::kNoEntry);   // completed at once: judged now
    fSwapTimeline->completingCursor = fSwapTimeline->accounting.cursorOnly;
    completeDisplaySwap_gated(swap);
    fSwapTimeline->completingCursor = false;
}

// PianoDpu's "PianoDpuFlip" (the copy thread only): surface on the panel, or with nullptr the boot framebuffer back. True once the
// hardware latched it. PianoDpu's service is looked up once a second until found (it registers only with piano-dpu=2).
bool NativeGopDisplay::findFlipService()
{
    if (!fDpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fDpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
        IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!dpu)
            return false;
        fDpu = dpu;
        GOPLOG("flips through %s: a 'BGRA' swap is shown by the DPU itself, the others are copied\n", dpu->getName());
    }
    return true;
}

IOMemoryDescriptor *NativeGopDisplay::fillFlip(IOSurface *surface, PianoDpuFlipRequest &request, bool &lossless,
                                               pianodpu::flip::UbwcFrame &plane)
{
    lossless = false;
    plane = {};
    if (!surface)
        return nullptr;
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    const auto pixels = ioSurfacePackedRgb(surface, memory);
    const auto format = gopdirect::bgraFetchFormat(pixels, __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0);
    gopdirect::fillRgbFlip(request, pixels, format);
    request.surface = surface;
    if (!format) {
        request.result = kPianoDpuFlipFormat;
        return nullptr;
    }
    if (!memory) {
        request.result = kPianoDpuFlipMemory;
        return nullptr;
    }
    memory->retain();
    request.memory = memory;
    request.copyUs = fCopies ? static_cast<uint32_t>(fCopyNs / fCopies / 1000) : 0;
    lossless = pixels.fourcc == gopcompose::kFormatBGRALossless;
    plane = gopdirect::compressedPlane(pixels, ioSurfaceUnlockSeed(surface));
    if (lossless && !fLosslessLayoutLogged) {
        fLosslessLayoutLogged = true;
        GOPLOG("flip '&BGA': plane 0 pixels at %llu row %llu, %s\n", request.offset, request.rowBytes,
               plane.modifier ? "UBWC tiles" : "verified linear BGRA");
    }
    return memory;
}

// Same task-scoped lookup as NativeAdrenoSurfaceSync. COMPLETE holds the
// creator's reference until the presenter takes this one. No id cache.
IOSurface *lookupProductSurface(IOService *, uint32_t, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
static OSObject *lookupProduct(uint32_t id)
{
    auto *match = IOService::nameMatching("IOSurfaceRoot");
    auto *root = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    auto *surface = root ? lookupProductSurface(root, id, current_task()) : nullptr;
    OSSafeReleaseNULL(root);
    return reinterpret_cast<OSObject *>(surface);
}

// The desktop as Direct drew it: the pipes decode the swap's own surface. The DPU refuses it if it is drawn again meanwhile.
bool __attribute__((noinline)) NativeGopDisplay::compressedFlip(IOSurface *base, PianoDpuFlipRequest &frame,
    const pianodpu::flip::UbwcFrame &plane, bool producerComplete, PianoDpuCursorRequest *cursor)
{
    using namespace pianodpu::flip;
    auto &u = fSwapTimeline->compressed;
    u = {frame, plane, producerComplete};
    u.flip.version = kUbwcVersion;
    u.flip.size = sizeof u;
    GOP_TRACE(tracedPanel(), kPianoTraceFlipRequest, fSwapTimeline->shown.content(), 0, 0);
    const IOReturn status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &u, reinterpret_cast<void *>(kPianoDpuFlipUbwc),
                                                       cursor, reinterpret_cast<void *>(fSwapTimeline->fenceObservedUs));
    if (status == kIOReturnOffline)
        markScaleTerminal();
    frame.result = u.flip.result;
    frame.workUs = u.flip.workUs;
    frame.latchUs = u.flip.latchUs;
    frame.flushMask = u.flip.flushMask;
    frame.latchFrame = u.flip.latchFrame;
    frame.latchTimeAbs = u.flip.latchTimeAbs;
    frame.latchSeq = u.flip.latchSeq;
    const bool shown = status == kIOReturnSuccess && frame.result == kPianoDpuFlipShown;
    if (frame.result == kPianoDpuFlipStale)
        fSwapTimeline->frameHeld = true;
    if (cursor)
        traceCursor(*cursor, shown, false, 0);
    else
        traceFlip(base, u.flip, status == kIOReturnSuccess, producerComplete);
    if (shown && !fSwapTimeline->compressedShown++)
        GOPLOG("UBWC5 shown: IOSurface %#x itself, pitch %llu flags %llu, offsets %llu/%llu\n", ioSurfaceID(base), frame.rowBytes,
               plane.metaStride, frame.offset, plane.metaOffset);
    return shown;
}

bool __attribute__((noinline)) NativeGopDisplay::dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete,
                                                        bool *cursorVisible)
{
    if (!findFlipService())
        return false;
    *request = {};
    request->size = sizeof(*request);
    request->version = kPianoDpuFlipVersion;
    bool lossless = false;
    pianodpu::flip::UbwcFrame plane;
    IOMemoryDescriptor *memory = fillFlip(surface, *request, lossless, plane);
    if (surface && !memory) {
        static unsigned badLayout;
        if (badLayout++ < 8)
            GOPLOG("flip refused (%s): %llux%llu row %llu IOSurface format %#x planes %u\n", pianoDpuFlipResultName(request->result),
                   request->width, request->height, request->rowBytes, ioSurfacePixelFormat(surface), request->planes);
        traceFlip(surface, *request, false, producerComplete);
        return false;
    }
    bool answered;
    if (plane.modifier) {
        answered = compressedFlip(surface, *request, plane, producerComplete) || request->result != kPianoDpuFlipShown;
    } else {
        void *handoff = producerComplete ? reinterpret_cast<void *>(kPianoDpuFlipProducerComplete) : nullptr;
        const uintptr_t info = surface ? (producerComplete ? fSwapTimeline->fenceObservedUs : 0) :
                                        (cursorVisible ? kPianoDpuFlipKeepCursor : 0);
        GOP_TRACE(tracedPanel(), kPianoTraceFlipRequest, fSwapTimeline->shown.content(), 0, 0);
        const IOReturn result = fDpu->callPlatformFunction(fDpuFlipSymbol, false, request, handoff, cursorVisible,
                                                          reinterpret_cast<void *>(info));
        if (result == kIOReturnOffline)
            markScaleTerminal();
        answered = result == kIOReturnSuccess;
        traceFlip(surface, *request, answered, producerComplete);
    }
    OSSafeReleaseNULL(memory);
    if (!answered)
        return false;
    static unsigned refusals;
    if (surface && request->result != kPianoDpuFlipShown && refusals++ < 8)
        GOPLOG("flip refused (%s): %llux%llu row %llu format %#x%s; copied\n", pianoDpuFlipResultName(request->result),
              request->width, request->height, request->rowBytes, request->format,
              plane.modifier ? " (UBWC)" : lossless ? " (from '&BGA' plane 0)" : "");
    if (lossless && request->result == kPianoDpuFlipShown)
        fLosslessFlips++;
    return request->result == kPianoDpuFlipShown;
}

bool __attribute__((noinline)) NativeGopDisplay::callCursor(PianoDpuCursorRequest &cursor, bool positionOnly)
{
    if (!findFlipService()) return false;
    cursor.frame.size = sizeof cursor;
    cursor.frame.version = positionOnly ? kPianoDpuCursorMoveVersion : kPianoDpuCursorVersion;
    const uintptr_t selector = positionOnly ? kPianoDpuFlipCursorMove : kPianoDpuFlipCursor;
    GOP_TRACE(tracedPanel(), kPianoTraceFlipRequest, fSwapTimeline->shown.content(), 0, 0);
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &cursor,
                                                  reinterpret_cast<void *>(selector), nullptr, nullptr);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    const bool shown = status == kIOReturnSuccess && cursor.result == PianoDpuCursorResult::shown;
    traceCursor(cursor, shown, false, 0);
    return shown;
}

bool __attribute__((noinline)) NativeGopDisplay::clearCursorPlane()
{
    if (!fCursorPlaneShown) return true;
    PianoDpuCursorRequest cursor{};
    cursor.op = PianoDpuCursorOp::clear;
    if (!callCursor(cursor)) return false;
    fCursorPlaneShown = false;
    invalidateCursorHoldImage();
    return true;
}

// A refusal of the cursor plane. A route refusal names its check in routeReason (PianoDpu's cursorRoute): the total still
// counts it as one route, and the check gets its own slot, the first free of the eight, claimed once and counted from then on
// (the copy thread and the swap threads both refuse, under no common lock).
void NativeGopDisplay::cursorRefusal(PianoDpuCursorResult result, uint32_t routeReason)
{
    const auto index = unsigned(result);
    if (index && index < unsigned(PianoDpuCursorResult::count))
        __atomic_add_fetch(&fPlaneRefusals[index], 1u, __ATOMIC_RELAXED);
    if (result != PianoDpuCursorResult::route || !routeReason) return;
    for (RouteRefusalCount &slot : gPlaneRouteRefusals) {
        uint32_t seen = __atomic_load_n(&slot.reason, __ATOMIC_ACQUIRE);
        // The check's own slot counts; a free one is claimed for it (another thread's claim loses the compare).
        if (seen != routeReason && (seen || !__atomic_compare_exchange_n(&slot.reason, &seen, routeReason, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)))
            continue;
        __atomic_add_fetch(&slot.count, 1u, __ATOMIC_RELAXED);
        return;
    }
}

uint32_t __attribute__((noinline)) NativeGopDisplay::callDirect(PianoDpuDirectRequest &request, PianoDpuCursorRequest *cursor,
                                                                bool *cursorVisible)
{
    request.flip.size = sizeof request;
    request.flip.version = kPianoDpuDirectVersion;
    if (!findFlipService())
        return kPianoDpuFlipOff;
    const uintptr_t info = request.flip.surface ? fSwapTimeline->fenceObservedUs : (cursorVisible ? kPianoDpuFlipKeepCursor : 0);
    void *cursorArg = cursorVisible ? static_cast<void *>(cursorVisible) : static_cast<void *>(cursor);
    GOP_TRACE(tracedPanel(), kPianoTraceFlipRequest, fSwapTimeline->shown.content(), 0, 0);
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &request,
        reinterpret_cast<void *>(kPianoDpuFlipDirect), cursorArg, reinterpret_cast<void *>(info));
    if (status == kIOReturnOffline)
        markScaleTerminal();
    const uint32_t result = status == kIOReturnSuccess || status == kIOReturnOffline ? request.flip.result : kPianoDpuFlipOff;
    traceDirect(request, cursor, result == kPianoDpuFlipShown, 0);
    return result;
}

// --------------------------------------------------------------------------------------------------------- the flip trace
// GopFlipTrace.h: the built-in display's last presents, one entry per PianoDpu call that could latch (a frame offered, the boot
// framebuffer asked back, a cursor update, a hide, a direct present). The copy thread is the one writer; the family's gate writes
// the waiting swap's info and the work loop judges its completion. Nothing here changes what is presented.
namespace {
// The cursor op of a cursor request as the copy thread sees it after the call: the plane's state before it is fCursorPlaneShown.
uint8_t traceCursorOp(const PianoDpuCursorRequest &cursor, bool planeShown)
{
    uint8_t op = 0;
    if (cursor.op == PianoDpuCursorOp::clear || !cursor.glyph.surface)
        op |= gopcompose::fliptrace::kOpHide;
    else if (cursor.glyph.surface && !planeShown)
        op |= gopcompose::fliptrace::kOpShow;
    if (cursor.moved)
        op |= gopcompose::fliptrace::kOpMove;
    if (cursor.imageChanged || cursor.newSurface || cursor.newSeed)
        op |= gopcompose::fliptrace::kOpImage;
    return op;
}
uint32_t traceID(const void *surface)
{
    return surface ? ioSurfaceID(static_cast<const IOSurface *>(surface)) : 0;
}
}  // namespace

// base: the surface offered. A base that latched has replaced the one before it: the last look at that one's writer, before its swap
// completes and WindowServer gets it back.
void __attribute__((noinline)) NativeGopDisplay::traceRecord(gopcompose::fliptrace::Present &present, const void *base) const
{
    if (fExternal || fPhysical)
        return;   // the built-in display's ring
    GOP_TRACE(true, kPianoTraceFlipDone, fSwapTimeline->shown.content(),
              present.result | (present.latched && !present.cursorArmed ? 1u << 16 : 0u), present.latchUs);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    auto &shownPage = fSwapTimeline->tracedPage;
    const uint64_t page = base ? surfacePage(static_cast<const IOSurface *>(base)) : 0;
    if (present.latched && (base || present.kind == gopcompose::fliptrace::Kind::boot)) {
        gFlipTrace->replaced(shownPage ? surfaceWriter(shownPage) : 0);
        shownPage = page;
    }
    present.wrote = page ? surfaceWriter(page) : 0;
    gFlipTrace->record(present, gFlipTraceJob, ns);
}

// A frame offered to the DPU (surface) or the boot framebuffer asked back: dpuFlip's request after PianoDpu answered it, or the
// refusal before the call (a layout PianoDpu does not take: answered false, the request's own result).
void __attribute__((noinline)) NativeGopDisplay::traceFlip(const IOSurface *surface, const PianoDpuFlipRequest &request, bool answered,
                                                          bool covered) const
{
    if (fExternal || fPhysical)
        return;
    using namespace gopcompose::fliptrace;
    Present present;
    present.kind = surface ? Kind::base : Kind::boot;
    present.baseID = traceID(surface);
    present.flushMask = request.flushMask;
    present.latchFrame = request.latchFrame;
    present.latchUs = request.latchUs;
    present.result = uint8_t(request.result < kPianoDpuFlipResults ? request.result : 0);
    present.latched = answered && request.result == kPianoDpuFlipShown;
    present.frameCovered = covered;
    present.fence = surface ? fSwapTimeline->acquiredFence : 0;
    traceRecord(present, surface);
}

// A cursor request as PianoDpu answered it: the cursor alone, its frame with it (flipFrame), or the plane's removal.
void __attribute__((noinline)) NativeGopDisplay::traceCursor(const PianoDpuCursorRequest &cursor, bool shown, bool armed,
                                                             uint32_t holdUs) const
{
    if (fExternal || fPhysical)
        return;
    using namespace gopcompose::fliptrace;
    Present present;
    present.kind = cursor.op == PianoDpuCursorOp::clear ? Kind::hide : cursor.flipFrame ? Kind::both : Kind::cursorOnly;
    present.baseID = cursor.flipFrame ? traceID(cursor.frame.surface) : 0;
    present.flushMask = cursor.frame.flushMask;
    present.latchFrame = cursor.frame.latchFrame;
    present.latchUs = cursor.frame.latchUs;
    present.cursorOp = traceCursorOp(cursor, fCursorPlaneShown);
    present.result = uint8_t(cursor.frame.result < kPianoDpuFlipResults ? cursor.frame.result : 0);
    present.cursorResult = uint8_t(cursor.result);
    present.latched = shown;
    present.frameCovered = cursor.producerComplete;
    present.cursorArmed = armed;
    present.cursorHoldUs = holdUs;
    present.fence = cursor.flipFrame ? fSwapTimeline->acquiredFence : 0;
    traceRecord(present, cursor.flipFrame ? cursor.frame.surface : nullptr);
}

// A direct request (the base from its leased producer, the cursor with it, or the shadow back): callDirect's after the call.
void __attribute__((noinline)) NativeGopDisplay::traceDirect(const PianoDpuDirectRequest &request, const PianoDpuCursorRequest *cursor,
                                                             bool latched, uint32_t holdUs) const
{
    if (fExternal || fPhysical)
        return;
    using namespace gopcompose::fliptrace;
    Present present;
    present.kind = !request.flip.surface ? Kind::boot : cursor ? Kind::both : Kind::base;
    present.baseID = traceID(request.flip.surface);
    present.flushMask = request.flip.flushMask;
    present.latchFrame = request.flip.latchFrame;
    present.latchUs = request.flip.latchUs;
    present.result = uint8_t(request.flip.result < kPianoDpuFlipResults ? request.flip.result : 0);
    if (cursor) {
        present.cursorOp = traceCursorOp(*cursor, fCursorPlaneShown);
        present.cursorResult = uint8_t(cursor->result);
    }
    present.latched = latched;
    present.cursorHoldUs = holdUs;
    // callDirectFrame is reached only after directProducerReady and a lease certifying completion of this exact surface revision.
    present.frameCovered = request.flip.surface != nullptr;
    present.fence = request.flip.surface ? request.producer.issued : 0;
    traceRecord(present, request.flip.surface);
}

// A swap that ends without a picture (dropped by the family or by this driver, cancelled): the next swap's line names it.
void __attribute__((noinline)) NativeGopDisplay::traceDrop(IOMFBSwapIORequest *swap)
{
    if (!swap || fExternal || fPhysical)
        return;
    gopcompose::fliptrace::JobInfo &info = fSwapTimeline->traceDropped;
    info.droppedID = at<uint32_t>(swap, kSwapID);
    info.droppedBase = (at<uint8_t>(swap, kSwapLayers) & 1) ? traceID(at<IOSurface *>(swap, kSwapMainSurface)) : 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &info.droppedNs);
}

// The swap as WindowServer handed it over (program_hardware_gated, the family's gate): kept in the heap timeline until its job is
// known (traceJob), then in the jobs' table by the job's serial.
void __attribute__((noinline)) NativeGopDisplay::traceSwap(uint32_t swapID, const gopcompose::SwapLayers &layers, const gopcompose::SlotKind *kinds)
{
    using namespace gopcompose;
    fliptrace::JobInfo &info = fSwapTimeline->traceInfo;
    info = fSwapTimeline->traceDropped;
    fSwapTimeline->traceDropped = {};
    info.swapID = swapID;
    info.layers = uint8_t(layers.mask);
    info.ownID = (layers.mask & 1) ? traceID(layers.surface[0]) : 0;
    const bool roleMapped = fMaxLayers > 1;
    for (unsigned i = 0; i < kSwapLayerCount; i++) {
        if (!(layers.mask >> i & 1) || !layers.surface[i])
            continue;
        // One layer: the slots are the roles themselves (layer 0 the desktop, layer 1 the cursor, GopLayerRoles.h).
        const unsigned kind = roleMapped ? unsigned(kinds[i]) & 7u : i == 0 ? unsigned(SlotKind::base) : i == 1 ? unsigned(SlotKind::cursor) : unsigned(SlotKind::other);
        info.slotKinds |= uint16_t(kind << (3 * i));
    }
}

// The job a swap needs is known (prepareProgrammed): with the surface it takes off the screen, the jobs' table has the trace's info.
void __attribute__((noinline)) NativeGopDisplay::traceJob(const Job &job, const gopcompose::LayerChange &change)
{
    if (fExternal || fPhysical || job.kind == Job::kNone || !job.serial)
        return;
    gopcompose::fliptrace::JobInfo info = fSwapTimeline->traceInfo;
    info.replacedID = traceID(change.released[0]);
    fSwapTimeline->trace.put(job.serial, info);
}

// The copy thread takes a job (copyLoop): its presents name the swap whose info the jobs' table keeps for its serial.
void __attribute__((noinline)) NativeGopDisplay::traceBegin(uint64_t serial)
{
    gFlipTraceJob = fExternal || fPhysical ? gopcompose::fliptrace::JobInfo{} : fSwapTimeline->trace.get(serial);
}

// A swap completed: a surface it handed back (the one it replaced) or its own frame is the one the DPU scans (the copy thread's
// presents; their latches). entry: the sequence of the job's last present, for the flags (kNoEntry: the swap completed at once).
void __attribute__((noinline)) NativeGopDisplay::traceComplete(const gopcompose::fliptrace::JobInfo &info, uint64_t entry) const
{
    if (fExternal || fPhysical || !info.swapID)
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    gFlipTrace->complete(info, entry, ns);
}

int NativeGopDisplay::flipTraceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    using namespace gopcompose::fliptrace;
    if (req->newptr)
        return EPERM;
    if (!kauth_cred_issuser(kauth_cred_get()))
        return EPERM;   // root only
    constexpr size_t kCopyBytes = size_t(kCapacity) * sizeof(Entry);
    auto *text = static_cast<char *>(IOMallocData(kTextBytes + kCopyBytes));
    if (!text)
        return ENOMEM;
    auto *copy = reinterpret_cast<Entry *>(text + kTextBytes);
    // One read of the ring into the copy, under no lock (the writer never waits for a reader); the text is formatted from the copy.
    uint64_t first = 0;
    const uint32_t n = gFlipTrace->snapshot(copy, kCapacity, &first);
    uint64_t counts[unsigned(Count::count)];
    gFlipTrace->peek(counts);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const size_t used = formatAll(text, kTextBytes, copy, n, first, __atomic_load_n(&gFlipTrace->total, __ATOMIC_ACQUIRE), ns, counts);
    const int err = SYSCTL_OUT(req, text, used + 1);
    IOFreeData(text, kTextBytes + kCopyBytes);
    return err;
}

// machdep.native_gop_flip_trace (root, read only): the panel's ring as text, once per boot (the first start of the built-in display).
void NativeGopDisplay::registerFlipTrace()
{
    if (gFlipTraceRegistered)
        return;
    using namespace gopcompose::fliptrace;
    struct sysctl_oid &o = gFlipTraceOid;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_name = "native_gop_flip_trace";
    o.oid_handler = flipTraceSysctl;
    o.oid_fmt = "A";
    o.oid_descr = "NativeGopDisplay: the last 256 presents to PianoDpu and the period's suspicious events (root, read only)";
    o.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
    gFlipTraceRegistered = true;
    GOPLOG("flip trace: machdep.native_gop_flip_trace registered (%u presents of %u bytes each, root, read only)\n", unsigned(kCapacity),
           unsigned(sizeof(Entry)));
}

uint32_t NativeGopDisplay::callDirectFrame(PianoDpuDirectRequest &request, const Job &job, IOSurface *glyph)
{
    if (!glyph) {
        const auto result = callDirect(request);
        if (result == kPianoDpuFlipShown) fCursorPlaneShown = false;
        return result;
    }
    gopcompose::Overlay overlay;
    if (!overlayOf(glyph, job.x1, job.y1, &overlay, job.cursor))
        return kPianoDpuFlipCursorRefused;

    auto &cursor = fSwapTimeline->directCursor;
    cursor = {};
    cursor.imageChanged = job.overlayChanged && !job.cursorPositionOnly;
    auto *memory = fillCursorGlyph(cursor, glyph, overlay);
    uint32_t result = kPianoDpuFlipCursorRefused;
    if (memory && memory == job.scanout[1].memory && cursor.glyphSeed == job.scanout[1].seed &&
        (!overlay.geometry.transformed() || scaleCursor(cursor, glyph, overlay, job.cursorPositionOnly))) {
        IOLockLock(gCursorPlaneLock);
        if (cursorPlaneEnabled() && !__atomic_load_n(&fCursorDisplayOff, __ATOMIC_ACQUIRE))
            result = callDirect(request, &cursor);
        IOLockUnlock(gCursorPlaneLock);
    }
    OSSafeReleaseNULL(memory);
    if (result == kPianoDpuFlipShown)
        recordCursor(cursor, !gopcompose::overlayOnPanel(overlay, fVideo.v_width, fVideo.v_height).empty());
    else if (result == kPianoDpuFlipCursorRefused)
        cursorRefusal(cursor.result, cursor.routeReason);
    return result;
}

bool __attribute__((noinline)) NativeGopDisplay::restoreDirect(bool keepCursor)
{
    if (!fDirectNeedsShadow)
        return true;
    // Present the boot framebuffer. The caller has just completed a picture
    // there or cleared it (keepDirect, releasePanelSurface): nothing else
    // draws it while direct frames are on the panel.
    PianoDpuDirectRequest request{};
    bool cursorVisible = false;
    if (callDirect(request, nullptr, keepCursor ? &cursorVisible : nullptr) != kPianoDpuFlipShown)
        return false;
    fDirectNeedsShadow = false;
    fCursorPlaneShown = cursorVisible;
    if (!cursorVisible)
        invalidateCursorHoldImage();
    for (auto &entry : fSurfaceMaps) {
        if (entry.surface && reinterpret_cast<OSObject *>(entry.surface) == fDirectSurface)
            dropSurfaceMap(entry);
    }
    OSSafeReleaseNULL(fDirectSurface);
    OSSafeReleaseNULL(fDirectLease);
    fDirectBacking = nullptr;
    fDirectAwaitingBase = true;
    fPanel = {};  // a subsequent partial copy needs a fresh shadow composition
    return true;
}

// PianoDpu ends the producer's lease and goes on scanning the frame. Its window retains and wires the surface until a later flush
// has replaced it. Nothing is flushed, so there is no present to trace.
bool __attribute__((noinline)) NativeGopDisplay::endDirectLease()
{
    if (!findFlipService())
        return false;
    PianoDpuDirectRequest request{};
    request.flip.size = sizeof request;
    request.flip.version = kPianoDpuDirectVersion;
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &request, reinterpret_cast<void *>(kPianoDpuFlipDirect),
                                                   nullptr, reinterpret_cast<void *>(kPianoDpuFlipKeepFrame));
    if (status == kIOReturnOffline)
        markScaleTerminal();
    return status == kIOReturnSuccess && request.flip.result == kPianoDpuFlipShown;
}

// The producer gets its lease back and its frame stays on the panel until the next one is ready, as any flipped surface does
// (fPanel.flipped). A flush without an answer leaves it unknown which window the pipes read: no picture is known to be whole, so
// the panel goes black then. False: the panel still needs the lease.
bool __attribute__((noinline)) NativeGopDisplay::keepDirect(bool keepCursor)
{
    if (!fDirectNeedsShadow)
        return true;
    if (!endDirectLease()) {
        clearScanout();
        return restoreDirect(keepCursor);
    }
    fDirectNeedsShadow = false;
    for (auto &entry : fSurfaceMaps) {
        if (entry.surface && reinterpret_cast<OSObject *>(entry.surface) == fDirectSurface)
            dropSurfaceMap(entry);
    }
    // fDirectSurface stays: runDirectJob knows by it a swap that draws this very surface again.
    OSSafeReleaseNULL(fDirectLease);
    fDirectAwaitingBase = false;
    fPanel = {};
    fPanel.flipped = true;
    return true;
}

// A swap completes without its picture, so the surface on the panel goes back to its producer, which may draw it again. Its picture
// is copied to the boot framebuffer while PianoDpu's window still holds it (after the lease: a decoder cannot import leased tiles).
// Black when it cannot be read, or when the panel goes off (dark): a wake must not show the desktop of before.
bool __attribute__((noinline)) NativeGopDisplay::releasePanelSurface(bool keepCursor, bool dark)
{
    const bool direct = fDirectNeedsShadow;
    if (direct && dark) {
        clearScanout();
        return restoreDirect(keepCursor);
    }
    if (!keepDirect(keepCursor))
        return false;
    if (!fPanel.flipped) {
        // A copy or a composition is on the panel: black too, and the next frame draws all of it. WindowServer switches the display
        // off once before its first frame: the picture of the start stays then (6 s without the logo otherwise, tablet 1, 2026-12-31).
        if (dark && (fPanel.current || !fBootPixels)) {
            clearScanout();
            fPanel.current = false;
        }
        return true;
    }
    if (dark || !copyPanelPicture())
        clearScanout();
    if (!keepCursor && !clearCursorPlane())
        return false;
    bool cursorVisible = false;
    if (!dpuFlip(nullptr, &fSwapTimeline->fallbackFlip, false, keepCursor ? &cursorVisible : nullptr))
        return false;
    if (keepCursor && !cursorVisible) {
        fCursorPlaneShown = false;
        invalidateCursorHoldImage();
    }
    fPanel = {};
    fDirectAwaitingBase |= direct;
    return true;
}

// The frame on the panel, as rows in the boot framebuffer. True too when the boot framebuffer itself is on the panel.
bool __attribute__((noinline)) NativeGopDisplay::copyPanelPicture()
{
    if (!findFlipService())
        return false;
    PianoDpuScanoutRequest read{copyBootArtwork, this, ENXIO, decodeBootArtwork};
    fCopyAnyPicture = true;
    const auto status = fDpu->callPlatformFunction(kPianoDpuScanoutFunction, false, &read, nullptr, nullptr, nullptr);
    fCopyAnyPicture = false;
    if (status == kIOReturnSuccess && !read.error)
        return true;
    static unsigned failures;
    if (++failures <= 8 || failures % 100 == 0)
        GOPLOG("the last frame could not be copied (%#x, error %d): the panel is black until the next one (%u so far)\n", status,
               int(read.error), failures);
    return false;
}

void __attribute__((noinline)) NativeGopDisplay::clearScanout()
{
    memset(fScanout, 0, size_t(fVideo.v_rowBytes) * fVideo.v_height);
    __asm__ volatile("dsb sy" ::: "memory");
}

bool NativeGopDisplay::directLeaseCurrent()
{
    auto *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    return fDirectLease && fDirectLastAttempt > __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE) &&
        gpu && gpu->callPlatformFunction("native-adreno-display-lease-current", false, fDirectLease,
                                          nullptr, nullptr, nullptr) == kIOReturnSuccess;
}

uint32_t NativeGopDisplay::callScaler(pianodpu::overlay::BaseSize size, uint32_t stride, uintptr_t kind)
{
    PianoDpuFlipRequest request{};
    request.size = sizeof request;
    request.version = kPianoDpuScaleVersion;
    request.result = kPianoDpuFlipOff;
    request.width = size.width;
    request.height = size.height;
    request.rowBytes = stride;
    if (!findFlipService())
        return kPianoDpuFlipOff;
    const bool present = kind == kPianoDpuScalePresent;
    if (present)
        GOP_TRACE(tracedPanel(), kPianoTraceFlipRequest, fSwapTimeline->shown.content(), 0, 0);
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &request, reinterpret_cast<void *>(kind), nullptr, nullptr);
    if (present)
        GOP_TRACE(tracedPanel(), kPianoTraceFlipDone, fSwapTimeline->shown.content(),
                  request.result | (status == kIOReturnSuccess && request.result == kPianoDpuFlipShown ? 1u << 16 : 0u), request.latchUs);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    if (status == kIOReturnUnsupported)
        return kPianoDpuFlipOff;
    return request.result;
}

IOReturn NativeGopDisplay::scaleRecovery(PianoDpuScaleRecovery op)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(kPianoDpuScaleRecoveryFunction, false,
                                            reinterpret_cast<void *>(uintptr_t(op)), fScaleEvent, nullptr, nullptr)
               : kIOReturnUnsupported;
}

bool NativeGopDisplay::watchPresentation()
{
    if (!fJobDone)
        return false;
    if (!fScaleEvent) {
        fScaleEvent = IOInterruptEventSource::interruptEventSource(this, scalerEvent);
        if (!fScaleEvent || getWorkLoop()->addEventSource(fScaleEvent) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fScaleEvent);
            return false;
        }
    }
    if (!fScaleWatching)
        fScaleWatching = scaleRecovery(PianoDpuScaleRecovery::attach) == kIOReturnSuccess;
    return fScaleWatching;
}

void NativeGopDisplay::scalerEvent(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const auto status = display->scaleRecovery(PianoDpuScaleRecovery::status);
    if (status == kIOReturnOffline)
        display->markScaleTerminal();
    else if (status == kIOReturnNotReady && display->presentationOnline())
        display->queueRefresh(display->fPipe.nativeRecoveryJob(), true);
}

void NativeGopDisplay::markScaleTerminal()
{
    __atomic_store_n(&fScaleTerminal, true, __ATOMIC_RELEASE);
    if (fJobDone)
        fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::finishScaleQuarantine()
{
    if (fScaleOfflineAnnounced) {
        discardInFlight();   // the last screenshot reader may have left
        return;
    }
    if (presentationOnline()) {
        __atomic_store_n(&fPresentation, uint8_t(gopmodes::Presentation::quarantined), __ATOMIC_RELEASE);
        fVBLDue = 0;
        fVBL->cancelTimeout();
        if (fVblankArmed)
            vblankArm(false);
        if (fModeGateAttached)
            fModeGate->commandWakeup(&fPanelPower, false);
        publishDisplayPower(false);
        if (fBacklightCallout)
            backlightCallout(false);
    }
    IOLockLock(fCopyLock);
    const Job pending = fSlot.job;
    fSlot = {};
    fSwapTimeline->accounting.work.discardWaiting();
    const bool busy = fBusy.serial != 0;
    if (!busy)
        fWaitSerial = 0;
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    releaseJob(pending);
    if (busy)
        return;  // the worker posts another event after it stops reading the swap's surfaces

    finishWaitingSwap(false);
    discardInFlight();
    while (auto *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        fSwapTimeline->accounting.queue.local(swap);
        dropSwap_gated(swap, false);
        ++fDropped;
    }
    fScaleOfflineAnnounced = true;
    hotPlug_notify(0);
    GOPLOG("presentation offline after unconfirmed DPU scanout\n");
}

bool __attribute__((noinline)) NativeGopDisplay::restoreScaled()
{
    if (!fScaledPixels)
        return true;
    PianoDpuFlipRequest request{};
    if (!dpuFlip(nullptr, &request))
        return false;
    __atomic_store_n(&fScaledPixels, false, __ATOMIC_RELEASE);
    return true;
}

NativeGopDisplay::ScaledResult NativeGopDisplay::runScaledJob(const Job &job)
{
    const pianodpu::overlay::BaseSize size{job.scaledWidth, job.scaledHeight};
    if (!size.scaled() || !fScalerEnabled) return ScaledResult::fallback;
    const auto fallback = [&](const char *reason) {
        if (!fScalerRefusalLogged) {
            fScalerRefusalLogged = true;
            GOPLOG("RGB scaler presentation refused (%s); using legacy presentation\n", reason);
        }
        return ScaledResult::fallback;
    };
    if (!keepDirect()) return ScaledResult::retry;
    const uint32_t stride = pianodpu::overlay::scaledStride(size);
    const uint32_t prepared = callScaler(size, stride, kPianoDpuScalePrepare);
    if (prepared == kPianoDpuFlipPaused || prepared == kPianoDpuFlipIndeterminate)
        return ScaledResult::retry;
    if (prepared == kPianoDpuFlipPlan)
        return ScaledResult::fallback;  // PianoDpu already records its first validation failure.
    if (prepared != kPianoDpuFlipShown)
        return fallback(pianoDpuFlipResultName(prepared));

    const size_t bytes = size_t(stride) * size.height;
    auto *map = fScanoutMap;
    if (bytes > map->getLength()) {
        if (!fScaledMap) {
            auto *memory = IOMemoryDescriptor::withPhysicalAddress(fVideoPhys, pianodpu::kSplashBytes, kIODirectionInOut);
            if (memory) {
                fScaledMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
                memory->release();
            }
        }
        map = fScaledMap;
    }
    if (!map || bytes > map->getLength() || !map->getVirtualAddress())
        return fallback("splash mapping");

    bool cursorShown = false;
    // The copy's plan and rectangles have their own frame.
    const bool copied = [this, &job, &cursorShown](const ScaledCopy &copy) __attribute__((noinline)) {
        auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
        auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
        const auto &size = copy.size;
        gopcompose::Overlay overlay;
        overlayOf(cursor, job.x1, job.y1, &overlay);
        gopcompose::cursorOnDesktop(overlay, job.cursor, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height), size.width, size.height);
        const auto onSource = gopcompose::overlayOnPanel(overlay, size.width, size.height);
        const auto plan = gopcompose::fullCopyPlan(gopcompose::panelRect(size.width, size.height));
        cursorShown = !onSource.empty();
        bool complete = false;
        return !compose(plan, job, base, cursor, overlay, onSource, &complete, &copy) && complete;
    }({size, stride, reinterpret_cast<uint8_t *>(map->getVirtualAddress())});
    if (!copied)
        return fallback("source copy");
    const uint32_t shown = callScaler(size, stride, kPianoDpuScalePresent);
    if (shown == kPianoDpuFlipPaused || shown == kPianoDpuFlipIndeterminate)
        return ScaledResult::retry;
    if (shown != kPianoDpuFlipShown)
        return fallback(pianoDpuFlipResultName(shown));
    fPanel = {}; // a later panel-sized copy must establish its own damage history
    OSSafeReleaseNULL(fDirectSurface);   // kept until this flush (keepDirect): its next frame may be leased again
    fDirectBacking = nullptr;
    if (cursorShown) {
        fCursorX = job.x1;
        fCursorY = job.y1;
    }
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    return ScaledResult::shown;
}

// Wait for the worker to park, including any direct-to-shadow handoff.
// The worker never needs a family swap completion to answer this request.
// The frame on the panel stays there, black when the panel goes off (dark).
bool NativeGopDisplay::pausePresentation(bool keepParkedOnFailure, bool dark)
{
    if (!fCopyLock)
        return false;
    IOLockLock(fCopyLock);
    fDirectBarrier = true;
    fDirectBarrierDone = false;
    fDirectBarrierDark = dark;
    fCapture.invalidate();
    IOLockWakeup(fCopyLock, &fSlot, true);
    uint64_t deadline;
    clock_interval_to_deadline(fGpuFenceWaitMs + 2000, kMillisecondScale, &deadline);
    while (!fDirectBarrierDone && !fCopyStop) {
        if (IOLockSleepDeadline(fCopyLock, &fDirectBarrierDone, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    const bool ready = !fCopyStop && fDirectBarrierDone && fDirectBarrierOK;
    IOLockUnlock(fCopyLock);
    if (!ready && !keepParkedOnFailure)
        resumePresentation();
    return ready;
}

void NativeGopDisplay::resumePresentation()
{
    IOLockLock(fCopyLock);
    fDirectBarrier = false;
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
}

// The splash again from the current layers. Its Job stays out of jobDoneAction's frame.
void NativeGopDisplay::queueScanoutRepair(bool always)
{
    Job repair;
    if (fPipe.forcedRefreshJob(&repair) && (gopgpu::needsRepair(fScanoutMap, true) || always)) {
        repair.gpuRepair = true;
        queueRefresh(repair);
    }
}

// On the work loop: the job a waiting swap needs is done (its read of the surfaces the swap takes off the screen is over; in flip mode
// the swap's own frame is on the panel): complete the swap, then take the next queued one.
void NativeGopDisplay::jobDoneAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (__atomic_load_n(&display->fScaleTerminal, __ATOMIC_ACQUIRE)) {
        display->finishScaleQuarantine();
        return;
    }
    if (!display->presentationOnline())
        return;
    IOMFBSwapIORequest *swap = display->fWaitingSwap;
    IOLockLock(display->fCopyLock);
    const bool wake = display->fPanelPower.wakeComplete, offline = display->fPanelPower.offline;
    display->fPanelPower.wakeComplete = false;
    const bool done = swap && display->fDoneSerial >= display->fWaitSerial;
    IOLockUnlock(display->fCopyLock);
    if (offline)
        display->disconnectMode(gopmodes::Presentation::quarantined);
    if (wake) {
        display->darkIdleLit();   // piano-dark-idle: the drivers back at their lit state before the backlight
        const bool redraw = display->fPanelHeld;
        display->fPanelHeld = false;
        const bool verified = display->dpuIdleDisplay(true);   // PianoDpu's idle refresh learns the display is on: back at 120 Hz before the backlight
        if (!verified)
            display->holdPanel();
        const IOReturn restored = verified ? display->restoreDynamicMode() : kIOReturnSuccess;
        if (restored != kIOReturnSuccess)
            IOLog("NativeGopDisplay%s: deferred display mode restore failed (%#x)\n", display->logTag(), restored);
        if (display->presentationOnline() && !display->fPanelHeld) {   // neither rate change left it held
            display->publishDisplayPower(true);
            if (display->fModeGateAttached)
                display->fModeGate->commandWakeup(&display->fPanelPower, false);
            if (display->fBacklightCallout)
                display->backlightCallout(true);
            if (redraw)   // a frame offered while the flips were held went to the boot framebuffer, not to the panel
                display->queueScanoutRepair(true);
            if (!done)
                display->swap_begin_gated();
        }
    }
    // An expired client may have already queued DMA into the splash. After
    // it acknowledges retirement, rebuild the splash from the current layers.
    if (gopgpu::needsRepair(display->fScanoutMap, false)) {
        IOLockLock(display->fCopyLock);
        display->fPanelNeedsFull = true;
        IOLockUnlock(display->fCopyLock);
        if (!done)
            display->queueScanoutRepair();
    }
    // A cursor move can complete before its job runs: the tick may have stopped when that job was skipped.
    const auto drawSkipped = [display] {
        if (display->fVblIdle && __atomic_load_n(&display->fUnfinished, __ATOMIC_ACQUIRE))
            display->swap_begin_gated();
    };
    if (display->fPhysical) {
        if (!done) {
            if (!swap)
                drawSkipped();
            return;
        }
        IOLockLock(display->fCopyLock);
        display->fWaitSerial = 0;
        IOLockUnlock(display->fCopyLock);
        display->finishWaitingSwap(true);
        display->swap_begin_gated();
        return;
    }
    if (!display->completeInFlight()) {
        drawSkipped();
        return;
    }
    display->swap_begin_gated();
    if (display->fJobDone && gopgpu::needsRepair(display->fScanoutMap, false))
        display->fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

// Return requests in PROGRAM order except independently latched cursor moves. A reader may span several worker
// completions, so a later timestamp must never overwrite an earlier one.
bool NativeGopDisplay::completeInFlight()
{
    auto &state = *fSwapTimeline;
    bool completed = false;
    for (;;) {
        decltype(state.flight)::Entry e;
        IOLockLock(fCopyLock);
        const bool popped = state.flight.popDone(e);
        if (popped)
            fWaitSerial = state.flight.empty() ? 0 : state.flight.front().serial;
        IOLockUnlock(fCopyLock);
        if (!popped)
            break;
        completed = true;
        if (!e.result.shown) {
            finishRequest(e.swap, false);
            continue;
        }
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = e.swap;
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - e.start, &waited);
        ++fDeferred;
        fDeferNs += waited;
        if (waited > fDeferMaxNs)
            fDeferMaxNs = waited;
        if (fFrameInfoMode) {
            uint64_t period = 0, micro = 0;
            nanoseconds_to_absolutetime(goprefresh::periodNs(fRefreshHz), &period);
            nanoseconds_to_absolutetime(1000, &micro);
            const int32_t phaseUs = __atomic_load_n(&fFrameInfoPhaseUs, __ATOMIC_ACQUIRE);
            const int64_t phase = int64_t(phaseUs) * int64_t(micro ? micro : 1);
            const bool send = __atomic_load_n(&fFrameInfoSend, __ATOMIC_ACQUIRE) != 0;
            if (!send && e.result.time)
                ++fFrameInfoStats.held;
            fFrameInfoPending = {e.id, gopframeinfo::reported(send, e.result.time, period, phase), e.result.absolute};
        }
        if (!fFrameInfoMode && fRelbufInfo)
            fFrameInfoPending = {e.id, 0, e.result.absolute};
        traceComplete(e.info, e.result.trace);
        state.completingCursor = e.cursor;
        completeDisplaySwap_gated(e.swap);
        state.completingCursor = false;
    }
    if (completed && state.flight.empty())
        fPipe.swapDone(__atomic_load_n(&fLastFlipped, __ATOMIC_ACQUIRE));
    return completed;
}

// Stop/quarantine has drained the worker. Return detached family requests
// through the existing unlink-and-drop path, without a presentation stamp.
void NativeGopDisplay::discardInFlight()
{
    auto &flight = fSwapTimeline->flight;
    IOLockLock(fCopyLock);
    flight.finish(UINT64_MAX, {});
    decltype(fSwapTimeline->flight)::Entry e;
    while (flight.popDone(e)) {
        IOLockUnlock(fCopyLock);
        finishRequest(e.swap, false);
        IOLockLock(fCopyLock);
    }
    IOLockUnlock(fCopyLock);
}

void NativeGopDisplay::retainJob(const Job &job)
{
    if (job.underlay.surface)
        reinterpret_cast<const OSObject *>(job.underlay.surface)->retain();
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->retain();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->retain();
}

void NativeGopDisplay::releaseJob(const Job &job)
{
    if (job.underlay.surface)
        reinterpret_cast<const OSObject *>(job.underlay.surface)->release();
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->release();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->release();
}

// A refresh job (the work loop): dropped when a swap's job waits (that one draws a newer state anyway).
void NativeGopDisplay::queueRefresh(const Job &source, bool nativeRecovery)
{
    auto &job = fSwapTimeline->queued;
    job = source;
    if (job.video && fPipe.videoSlot < gopcompose::kLayers)
        job.underlay = fSwapTimeline->underlay[fPipe.videoSlot];
    if (fDirectEnabled) {
        job.scanoutActive = fDirectSlots;
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots) == 0;
        if (nativeRecovery || job.video)
            for (unsigned i = 0; i < 2; ++i)
                job.scanout[i] = fSwapTimeline->sources[i];
    }
    if (fPhysical)
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots & 3u) == 0;
    retainJob(job);
    Job displaced;
    IOLockLock(fCopyLock);
    if (nativeRecovery) {
        if (fNativeRecovery != NativeRecovery::idle) {
            IOLockUnlock(fCopyLock);
            releaseJob(job);
            return;
        }
        fNativeRecovery = NativeRecovery::pending;
    }
    const gopcompose::Offer result = gopcompose::offer(fSlot, job, &displaced);
    if (result == gopcompose::Offer::Taken)
        fCopyRequestTime = mach_absolute_time();
    if (nativeRecovery || result != gopcompose::Offer::Dropped)
        IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    if (result == gopcompose::Offer::Dropped)
        releaseJob(job);
    else if (result == gopcompose::Offer::Merged)
        releaseJob(displaced);
}

// The frame the copy thread left undrawn, again from the current layers. A layer written since its swap is taken at its newest
// revision, with the GPU's newest fence: the skipped swap's fence does not cover it. A revision already taken keeps its fence, so
// continuing GPU work cannot push the retry back. The family's ready bit of a movie lives in the swap request, which has completed:
// from here on that fence and the seed decide.
void NativeGopDisplay::queueRetry()
{
    IOLockLock(fCopyLock);
    const bool swapWaits = fSlot.busy && !fSlot.job.refresh;   // it draws a newer state, and would drop the retry and its fence
    IOLockUnlock(fCopyLock);
    auto &state = *fSwapTimeline;
    auto &job = state.refresh;
    if (swapWaits || !fPipe.retryJob(true, &job))
        return;
    const auto rewritten = [](const void *layer, auto &taken) {
        const auto *surface = static_cast<const IOSurface *>(layer);
        if (!surface || (taken.memory == ioSurfaceMemory(surface) && taken.seed == ioSurfaceUnlockSeed(surface)))
            return false;
        taken.memory = ioSurfaceMemory(surface);
        taken.seed = ioSurfaceUnlockSeed(surface);
        return true;
    };
    const bool base = rewritten(job.base, state.sources[0]), cursor = rewritten(job.overlay, state.sources[1]);
    bool video = false;
    if (job.video) {
        auto &input = state.underlay[fPipe.videoSlot];
        video = rewritten(input.surface, input) || !input.ready;
        input.ready = true;
        auto &kind = fRoles.kind[fPipe.videoSlot];
        kind = gopcompose::SlotKind(uint8_t(kind) | gopcompose::LayerRoles::kReady);
    }
    if (base || cursor || video) {
        pianodisplay::Fence producer;
        job.fenced = gpuFence(&job.fence, fDirectEnabled ? &producer : nullptr);
        if (!job.fenced && fDirectEnabled) {
            producer = {};
            job.fenced = gpuFence(&job.fence);
        }
        if (base) state.sources[0].producer = producer;
        if (cursor) state.sources[1].producer = producer;
    }
    fRetries++;
    queueRefresh(job);
}

static void fourcc(uint32_t format, char code[5])
{
    for (unsigned i = 0; i < 4; i++) {
        const char c = static_cast<char>(format >> (24 - 8 * i));
        code[i] = c >= 32 && c < 127 ? c : '?';
    }
    code[4] = 0;
}

// Each new combination of layers and each new kind of layer (its index, size and format, or off), once a boot (the first kLayerKinds).
void NativeGopDisplay::noteLayers(const gopcompose::SwapLayers &swap, uint32_t swapID)
{
    if (!(fMasksSeen >> swap.mask & 1)) {
        fMasksSeen |= 1u << swap.mask;
        GOPLOG("swap layers %#x first seen (swap %u)\n", swap.mask, swapID);
    }
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        if (!(swap.mask >> layer & 1))
            continue;
        IOSurface *surface = static_cast<IOSurface *>(const_cast<void *>(swap.surface[layer]));
        LayerKind kind = {layer, 0, 0, 0, !surface};
        if (surface) {
            kind.width = static_cast<uint32_t>(ioSurfaceWidth(surface));
            kind.height = static_cast<uint32_t>(ioSurfaceHeight(surface));
            kind.format = ioSurfacePixelFormat(surface);
        }
        bool seen = false;
        for (unsigned i = 0; i < fKindCount && i < kLayerKinds && !seen; i++)
            seen = fKinds[i].layer == kind.layer && fKinds[i].off == kind.off && fKinds[i].width == kind.width &&
                   fKinds[i].height == kind.height && fKinds[i].format == kind.format;
        if (seen)
            continue;
        if (fKindCount >= kLayerKinds) {
            if (fKindCount++ == kLayerKinds)
                GOPLOG("more than %u kinds of layers: the others are not logged\n", kLayerKinds);
            continue;
        }
        fKinds[fKindCount++] = kind;
        char code[5];
        fourcc(kind.format, code);
        if (kind.off)
            GOPLOG("layer %u off (swap %u)%s\n", layer, swapID,
                   layer == 0 ? ": no frame, the panel shows black (the cursor still drawn)" : layer == 1 ? ": the cursor hidden" : "");
        else if (layer == 0)
            GOPLOG("layer 0: %ux%u '%s' (swap %u): the frame, composed at (0, 0)\n", kind.width, kind.height, code, swapID);
        else if (layer == 1)
            GOPLOG("layer 1: %ux%u '%s' at (%d, %d) (swap %u): the cursor, %s\n", kind.width, kind.height, code, swap.x1, swap.y1, swapID,
                   !fCursorMode ? "not drawn (native-gop-display-cursor=0)"
                   : kind.format != gopcompose::kFormatBGRA ? "not drawn (only 'BGRA' is blended)"
                                                            : "blended over the frame at that origin (straight alpha)");
        else
            GOPLOG("layer %u: %ux%u '%s' (swap %u): not composed (no position is known for layers 2 and 3)\n", layer, kind.width,
                   kind.height, code, swapID);
    }
}

// Layer 1's geometry for a job (the copy thread): its glyph rectangle (IOSurface's origin and extents; the whole surface with
// native-gop-display-cursor=2 or when the words are not consistent) with the surface's pixel (0, 0) at the layer's origin. False: not
// drawn (none, the cursor off, not 'BGRA').
bool NativeGopDisplay::overlayOf(IOSurface *surface, int32_t x, int32_t y, gopcompose::Overlay *o,
                                 const gopcompose::CursorGeometry &geometry)
{
    *o = gopcompose::Overlay();
    if (!surface || !fCursorMode)
        return false;
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    if (ioSurfacePixelFormat(surface) != gopcompose::kFormatBGRA || !width || !height || width > 16384 || height > 16384)
        return false;
    IOSurfaceOriginAndExtents extents = {};
    if (fCursorMode == 1)
        extents = ioSurfaceOriginAndExtents(surface);
    o->visible = true;
    o->x = x;
    o->y = y;
    o->glyph = gopcompose::glyphRect(uint32_t(width), uint32_t(height), fCursorMode == 1 ? extents.words : nullptr);
    gopcompose::hotSpot(extents.words, &o->hotX, &o->hotY);
    if ((width != fGlyphW || height != fGlyphH || !(o->glyph == fGlyphLogged)) && fCursorLogs < 8) {   // the first few shapes
        fCursorLogs++;
        fGlyphW = uint32_t(width);
        fGlyphH = uint32_t(height);
        fGlyphLogged = o->glyph;
        GOPLOG("cursor: surface %llux%llu, glyph %d,%d %dx%d, hot spot (%d, %d) (origin-and-extents words %u %u %u %u %u %u); its "
               "pixel (0, 0) at (%d, %d) on the panel\n", width, height, o->glyph.x, o->glyph.y, o->glyph.w, o->glyph.h, o->hotX, o->hotY,
               extents.words[0], extents.words[1], extents.words[2], extents.words[3], extents.words[4], extents.words[5], x, y);
    }
    gopcompose::placeCursor(*o, geometry);
    return true;
}

bool NativeGopDisplay::runNativeRecovery(const Job &job, bool retired)
{
    if (!retired || (job.refresh && !panelFenceReady()))
        return false;
    if (fDirectEnabled && (!directSourcesCurrent(job) || !directProducerReady(job)))
        return false;

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay overlay;
    overlayOf(cursor, job.x1, job.y1, &overlay, job.cursor);
    const uint32_t width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    const auto onPanel = gopcompose::overlayOnPanel(overlay, width, height);
    const auto plan = gopcompose::fullCopyPlan(gopcompose::panelRect(width, height));
    bool complete = false;
    if (compose(plan, job, base, cursor, overlay, onPanel, &complete, nullptr, true) || !complete)
        return false;

    const auto status = scaleRecovery(PianoDpuScaleRecovery::complete);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    if (status != kIOReturnSuccess)
        return false;
    fPanel = {};
    if (!job.refresh) {
        fNeedFenced = job.fenced;
        fSwapTimeline->needFence = job.fenceSequence ? job.fenceSequence : job.fence;
        fSwapTimeline->needFenceExact = job.fenceSequence != 0;
        fSwapTimeline->needStrictFence = false;  // Recovery already acquired the PROGRAM fence above.
    }
    __atomic_store_n(&fScaledPixels, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    return true;
}

IOMemoryDescriptor *NativeGopDisplay::fillCursorGlyph(PianoDpuCursorRequest &cursor, IOSurface *glyph,
                                                     const gopcompose::Overlay &o)
{
    if (!glyph) return nullptr;
    auto *memory = ioSurfaceMemory(glyph);
    if (memory) memory->retain();
    const auto pixels = ioSurfacePackedRgb(glyph, memory);
    cursor.glyph.surface = glyph;
    cursor.glyph.memory = memory;
    gopdirect::fillRgbFlip(cursor.glyph, pixels, gopdirect::bgraFetchFormat(pixels, false));
    cursor.glyphX = o.glyph.x;
    cursor.glyphY = o.glyph.y;
    cursor.glyphW = o.glyph.w;
    cursor.glyphH = o.glyph.h;
    cursor.x = o.x;
    cursor.y = o.y;
    cursor.glyphSeed = ioSurfaceUnlockSeed(glyph);
    return memory;
}

// DMA4 has no scaler. Keep one immutable sampled glyph for moves. Allocate
// a fresh tile on a change, since even a timed-out submit can still latch.
bool __attribute__((noinline)) NativeGopDisplay::scaleCursor(PianoDpuCursorRequest &cursor, IOSurface *glyph,
                                                            const gopcompose::Overlay &o, bool positionOnly)
{
    const Rect &part = o.glyph;
    const auto &g = o.geometry;
    const int64_t left = int64_t(o.x) + part.x, top = int64_t(o.y) + part.y;
    if (part.empty() || uint32_t(part.w) > kPianoDpuCursorMaxDim || uint32_t(part.h) > kPianoDpuCursorMaxDim ||
        left > INT32_MAX || top > INT32_MAX || !cursor.glyph.memory)
        return false;
    auto &state = *fSwapTimeline;
    auto &held = state.tileImage;
    auto *backing = static_cast<IOMemoryDescriptor *>(cursor.glyph.memory);
    if (!state.cursorTile || held.surface != glyph || held.memory != backing || held.seed != cursor.glyphSeed ||
        held.glyph != part || held.geometry != g || cursor.imageChanged) {
        if (positionOnly) return false;   // no authority to read a new revision here
        gopcompose::RowSource rows;
        Mapped mapped{};
        if (!openSource(glyph, &rows, &mapped, false) || mapped.memory != backing || !gopscale::cursorFits(rows, g))
            return false;
        auto *tile = createBgraSurface(uint32_t(part.w), uint32_t(part.h), (uint32_t(part.w) * 4 + 63u) & ~63u);
        if (!tile) return false;
        auto *object = reinterpret_cast<OSObject *>(tile);
        auto *memory = ioSurfaceMemory(tile);
        auto *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        const uint64_t offset = ioSurfaceBaseOffset(tile), pitch = ioSurfaceBytesPerRow(tile);
        if (!map || !map->getVirtualAddress() || (offset | pitch) % 4 ||
            !gopcompose::surfaceRowsFit(map->getLength(), offset, pitch, uint32_t(part.w) * 4, uint32_t(part.h))) {
            OSSafeReleaseNULL(map);
            object->release();
            return false;
        }
        if (mapped.cached) {
            const auto &r = g.source;
            invalidateRows(rows, r.x, r.right(), r.y, r.bottom());
            __asm__ volatile("dsb sy" ::: "memory");
        }
        auto *dst = reinterpret_cast<uint8_t *>(map->getVirtualAddress()) + offset;
        for (uint32_t y = 0; y < uint32_t(part.h); ++y)
            gopscale::cursorRow(reinterpret_cast<uint32_t *>(dst + y * pitch), rows, g, uint32_t(part.x),
                                uint32_t(part.y) + y, uint32_t(part.w));
        __asm__ volatile("dsb sy" ::: "memory");
        map->release();
        if (ioSurfaceMemory(glyph) != backing || ioSurfaceUnlockSeed(glyph) != cursor.glyphSeed) {
            object->release();
            return false;
        }
        reinterpret_cast<OSObject *>(glyph)->retain();
        backing->retain();
        OSSafeReleaseNULL(state.cursorTile);
        OSSafeReleaseNULL(state.tileOwner);
        OSSafeReleaseNULL(state.tileBacking);
        state.cursorTile = object;
        state.tileOwner = reinterpret_cast<OSObject *>(glyph);
        state.tileBacking = backing;
        held = {glyph, backing, cursor.glyphSeed, part, g};
    }
    auto *tile = reinterpret_cast<IOSurface *>(state.cursorTile);
    auto *memory = ioSurfaceMemory(tile);
    if (!memory) return false;
    const auto pixels = ioSurfacePackedRgb(tile, memory);
    cursor.glyph = {};
    cursor.glyph.surface = tile;
    cursor.glyph.memory = memory;
    gopdirect::fillRgbFlip(cursor.glyph, pixels, gopdirect::bgraFetchFormat(pixels, false));
    cursor.glyphSeed = ioSurfaceUnlockSeed(tile);
    cursor.glyphX = cursor.glyphY = 0;
    cursor.x = int32_t(left);
    cursor.y = int32_t(top);
    return true;
}

void NativeGopDisplay::recordCursor(const PianoDpuCursorRequest &cursor, bool visible)
{
    if (cursor.flushed) __atomic_add_fetch(&fPlaneSwaps, 1u, __ATOMIC_RELAXED);
    if (cursor.moved) __atomic_add_fetch(&fPlaneMoves, 1u, __ATOMIC_RELAXED);
    if (cursor.newSurface) __atomic_add_fetch(&fPlaneSurfaceChanges, 1u, __ATOMIC_RELAXED);
    if (cursor.newSeed) __atomic_add_fetch(&fPlaneSeedChanges, 1u, __ATOMIC_RELAXED);
    if (visible) __atomic_store_n(&fPlaneCacheMode, cursor.cacheMode, __ATOMIC_RELAXED);
    if (cursor.moved || cursor.imageChanged || cursor.newSurface || cursor.newSeed || visible != fCursorPlaneShown)
        traceShown(fSwapTimeline->shown.plane(cursor.flipFrame, cursor.frame.version != kPianoDpuCursorMoveVersion || !cursor.flushed));
    fCursorPlaneShown = visible;
    gopcompose::CursorHoldImage image{cursor.glyph.surface, cursor.glyph.memory, cursor.glyphSeed,
                                           {cursor.glyphX, cursor.glyphY, cursor.glyphW, cursor.glyphH}};
    const bool movable = visible && image.permitsMove(image.surface, image.memory, image.seed, cursor.x, cursor.y,
                                                       uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    if (movable && cursor.glyph.surface == fSwapTimeline->cursorTile)
        image = fSwapTimeline->tileImage;  // the next swap still names WindowServer's source
    IOLockLock(fCopyLock);
    fSwapTimeline->cursorHoldImage = movable ? image : gopcompose::CursorHoldImage{};
    IOLockUnlock(fCopyLock);
}

// Something new is on the display (goptrace::Shown's bits; 0: nothing): its counts in the registry and, for the panel, the timeline.
void __attribute__((noinline)) NativeGopDisplay::traceShown(uint32_t bits)
{
    using goptrace::Shown;
    if (!bits)
        return;
    const auto &shown = fSwapTimeline->shown;
    GOP_TRACE(tracedPanel(), kPianoTraceShown, shown.content(), bits, uint32_t(refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz))));
    if (bits & Shown::kNewFrame) {
        setProperty("frames-shown", shown.frames, 64);
        setProperty("frames-flipped", shown.flipped, 64);
        setProperty("frames-copied", shown.copied, 64);
    }
    if (bits & Shown::kPointer)
        setProperty("pointer-updates", shown.pointers, 64);
}

// The worker has the GPU's answer for a job's picture: after its wait, or at once where the producer behind a lease was done.
void NativeGopDisplay::traceFence(const Job &job, const gopfence::Acquire &answer, uint64_t fence)
{
    GOP_TRACE(tracedPanel(), kPianoTraceFenceDone, fSwapTimeline->shown.content(), job.fenced ? uint32_t(fence) : 0,
              (answer.retired ? 1u : 0u) | (answer.covered ? 2u : 0u) | (job.fenced ? 4u : 0u) | (job.refresh ? 8u : 0u));
}

// The vsync's interrupt has woken the work loop: told at the interrupt's own time where PianoDpu gives it.
void __attribute__((noinline)) NativeGopDisplay::traceVsync()
{
    if (!tracedPanel())
        return;
    auto &last = fSwapTimeline->vsyncStamp;
    uint64_t stamp = __atomic_load_n(&fTimedVblankStamp, __ATOMIC_ACQUIRE), ns = 0;
    if (!stamp)
        stamp = mach_absolute_time();
    if (last && stamp > last)
        absolutetime_to_nanoseconds(stamp - last, &ns);
    last = stamp;
    GOP_TRACE_AT(true, stamp, kPianoTraceVsync, uint32_t(fVblankIrqTicks), uint32_t(ns / 1000), fVblankArmed ? 3u : 2u);
}

void NativeGopDisplay::invalidateCursorHoldImage()
{
    if (!fCopyLock || !fSwapTimeline)
        return;
    IOLockLock(fCopyLock);
    fSwapTimeline->cursorHoldImage = {};
    fSwapTimeline->accounting.work.invalidateMove();
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
}

bool __attribute__((noinline)) NativeGopDisplay::runCursorPosition(const Job &job)
{
    auto *glyph = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay overlay;
    bool flipped = false;
    if ((!fDirectNeedsShadow || directLeaseCurrent()) && overlayOf(glyph, job.x1, job.y1, &overlay, job.cursor) &&
        runCursorJob(job, nullptr, glyph, overlay, gopcompose::overlayOnPanel(overlay, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height)),
                     false, flipped, fDirectNeedsShadow)) {
        fCursorX = overlay.x;
        fCursorY = overlay.y;
        return true;
    }
    invalidateCursorHoldImage();
    return false;
}

void __attribute__((noinline)) NativeGopDisplay::prepareCursorRetry(Job &job)
{
    // The job still owns the pipe snapshot and its serial. Retry through the
    // normal cursor path, which may read a changed glyph or compose the base.
    job.cursorPositionOnly = false;
    uint32_t submitted = 0, retired = 0;
    const bool answered = readGpuFences(&submitted, &retired);
    job.fenced = answered || fNeedFenced;
    job.fence = answered ? submitted : uint32_t(fSwapTimeline->needFence);
    job.fenceSequence = !answered && fSwapTimeline->needFenceExact ? fSwapTimeline->needFence : 0;
}

bool NativeGopDisplay::cursorCanOutliveBase(const Job &job)
{
    if (job.kind != Job::kFull || !job.base || !job.overlay || job.video ||
        (job.overlayChanged && !job.cursorPositionOnly) || !fCursorPlaneShown || !fPanel.cursor.empty())
        return false;
    IOLockLock(fCopyLock);
    const bool sameGlyph = fSwapTimeline->cursorHoldImage.surface == job.overlay;
    IOLockUnlock(fCopyLock);
    return sameGlyph;
}

// Only after the DPU accepted the transaction. A polling completion has
// no IRQ timestamp, so retain the worker observation in that case. A
// reshow without a flush supplies no timing sample.
void NativeGopDisplay::recordLatch(const PianoDpuFlipRequest &request, bool frame)
{
    if (!request.flushMask && !request.latchUs && !request.latchTimeAbs)
        return;
    const uint64_t now = mach_absolute_time();
    const uint64_t edge = request.latchTimeAbs ? request.latchTimeAbs : now;
    if (fRelbufInfo)
        fRelbufInfoLatch = edge;
    if (frame && fFrameInfoMode)
        fFrameInfoFlipTime = fFrameInfoMode == gopframeinfo::kAbsolute ? edge : mach_continuous_time() - (now - edge);
}

bool NativeGopDisplay::runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o,
                                    const Rect &onPanel, bool covered, bool &flipped, bool leasedBase, bool *uncoveredFlip)
{
    using Work = gopcompose::CursorWork;
    using Result = PianoDpuCursorResult;
    const bool wanted = fCursorMode && (glyph || job.overlayChanged || fCursorPlaneShown);
    const Work work = gopcompose::cursorWork(cursorPlaneEnabled(), fPanel, job, wanted);
    if (work == Work::legacy) return false;
    if (__atomic_load_n(&fCursorDisplayOff, __ATOMIC_ACQUIRE)) {
        cursorRefusal(Result::paused);
        return false;
    }
    if (work == Work::shadow || fScaledPixels) {
        cursorRefusal(fScaledPixels ? Result::scaled : Result::shadow);
        return false;
    }
    if (work == Work::frame && !covered) {
        // Never let DMA4's combined present bypass drawJob's covered-only flip rule.
        if (uncoveredFlip) *uncoveredFlip = true;
        return false;
    }
    auto &cursor = fSwapTimeline->planeCursor;
    cursor = {};
    cursor.flipFrame = work == Work::frame;
    cursor.producerComplete = covered;
    cursor.imageChanged = job.overlayChanged && !job.cursorPositionOnly;
    auto *glyphMemory = fillCursorGlyph(cursor, glyph, o);
    if ((leasedBase && glyph && (glyphMemory != job.scanout[1].memory || cursor.glyphSeed != job.scanout[1].seed)) ||
        (glyph && o.geometry.transformed() && !scaleCursor(cursor, glyph, o, job.cursorPositionOnly))) {
        OSSafeReleaseNULL(glyphMemory);
        cursorRefusal(Result::mapping);
        return false;
    }
    bool lossless = false;
    pianodpu::flip::UbwcFrame plane;
    auto *frameMemory = cursor.flipFrame ? fillFlip(base, cursor.frame, lossless, plane) : nullptr;
    if (cursor.flipFrame && !frameMemory) {
        OSSafeReleaseNULL(glyphMemory);
        cursorRefusal(Result::frame);
        return false;
    }
    bool enabled = true, shown = false;
    if (!plane.modifier || findFlipService()) {
        cursor.frame.size = sizeof cursor;
        IOLockLock(gCursorPlaneLock);
        enabled = cursorPlaneEnabled();
        shown = enabled && (plane.modifier ? compressedFlip(base, cursor.frame, plane, covered, &cursor)
                                           : callCursor(cursor, job.onlyCursorPosition()));
        IOLockUnlock(gCursorPlaneLock);
    }
    OSSafeReleaseNULL(frameMemory);
    OSSafeReleaseNULL(glyphMemory);
    if (!shown) {
        if (enabled) cursorRefusal(cursor.result, cursor.routeReason);
        if (cursor.usingBoot && fPanel.flipped)
            fPanel = {}; // a hardware revert can expose an older splash even on a cursor-only hide
        return false;
    }
    recordCursor(cursor, !onPanel.empty());
    flipped = cursor.flipFrame;
    if (!job.refresh)
        recordLatch(cursor.frame, flipped);
    if (flipped) {
        gopcompose::Plan plan;
        plan.tryFlip = true;
        gopcompose::commitJob(fPanel, plan, true, {});
        if (lossless) ++fLosslessFlips;
    }
    return true;
}

gopgpu::Frame NativeGopDisplay::gpuCopySource(IOSurface *base)
{
    auto *memory = ioSurfaceMemory(base);
    const auto pixels = ioSurfacePackedRgb(base, memory);
    if (pixels.width != fVideo.v_width || pixels.height != fVideo.v_height)
        return {};
    const uint64_t pixel = gopcompose::bytesPerPixel(pixels.fourcc);
    const bool bgra = gopdirect::bgraReadFormat(pixels) != 0;
    const bool half = pixels.fourcc == gopcompose::kFormatRGhA && pixels.layout == gopdirect::Layout::linear &&
                      pixels.bytesPerElement == pixel;
    if ((!bgra && !half) || pixels.rowBytes > UINT32_MAX || pixels.rowBytes % pixel)
        return {};
    const uint64_t bytes = gopgpu::mappedBytes(pixels.allocation, pixels.offset, pixels.rowBytes,
                                              pixels.width * pixel, pixels.height, PAGE_MASK);
    if (!bytes)
        return {};
    // GOP's CPU path quantizes half-float code values without a transfer function.
    return {reinterpret_cast<OSObject *>(base), memory, pixels.offset, bytes, pixels.rowBytes,
            pixels.width, pixels.height, bgra ? NGP_BGRX8888 : NGP_RGBA16F_ENCODED};
}

void NativeGopDisplay::noteJobFence(const Job &job, bool covered)
{
    if (job.kind == Job::kFull && !job.refresh)
        fFrameCovered = covered;
    // The newest swap job's fence, or that of the revision a retry reads: what the panel's state needs.
    if (job.fenced || (!job.refresh && job.kind == Job::kFull)) {
        fNeedFenced = job.fenced;
        fSwapTimeline->needFence = job.surfaceAcquire ? fSwapTimeline->acquiredFence : (job.fenceSequence ? job.fenceSequence : job.fence);
        fSwapTimeline->needFenceExact = job.fenceSequence != 0;
        fSwapTimeline->needStrictFence = job.surfaceAcquire && !covered;
    }
}

// The copy worker waits for the producer before choosing direct flip or
// composing into the boot framebuffer. Only the worker sleeps for COMPLETE.
bool NativeGopDisplay::runJob(const Job &job, bool retired, bool covered, bool *flipped, bool *shown)
{
    *flipped = false;
    fSwapTimeline->frameHeld = false;
    if (job.kind == Job::kCursor && !covered && fNeedFenced && fSwapTimeline->needStrictFence &&
        !panelFenceReady())
        return true;   // A composed cursor update would also read the pending desktop.
    noteJobFence(job, covered);
    const bool panelFinished = !fNeedFenced || (job.refresh ? panelFenceReady() : retired);
    const bool retryCover = job.refresh && fSwapTimeline->bootCover.coveredUs;
    switch (gopcompose::verdict(job, retired, (job.gpuRepair || retryCover) ? gopcompose::kRefreshAlways : fRefreshPolicy,
                                fFrameCovered, panelFinished)) {
    case gopcompose::Verdict::NotNeeded:
        fRefreshSkipped++;   // the GPU had finished the frame before its copy read it; the last refresh still runs
        return true;
    case gopcompose::Verdict::Unfinished:   // the previous composition stays on the panel; the ticks retry (swap_begin_gated)
        if (!job.refresh) {
            const bool keepCursor = cursorCanOutliveBase(job);
            if (!keepCursor && !clearCursorPlane()) return false;
            fPanel.current = false;   // the next job composes the whole panel
            fUnfinishedJobs++;
            if (fPanel.flipped) {     // flip mode: the swap completes, so the surface the DPU scans must not stay on the panel
                releasePanelSurface(keepCursor);
                fPanel.flipped = false;
                fPanel.cursor = Rect();
                GOPLOG("flip mode: a copy of the last frame is on the panel until the GPU finishes the next one\n");
            }
            static unsigned undrawn;
            if (++undrawn <= 8 || undrawn % 100 == 0)
                GOPLOG("the GPU had not finished %s after %u ms (fence %u): not copied, the previous frame stays; retried at the next "
                       "ticks (%u so far)\n", job.kind == Job::kFull ? "a frame" : "the frame under a cursor move", fGpuFenceWaitMs,
                       job.fence, undrawn);
        }
        GOP_TRACE(tracedPanel(), kPianoTraceUnfinished, fSwapTimeline->shown.content(), job.fenced ? job.fence : 0,
                  (job.refresh ? 1u : 0u) | uint32_t(fUnfinishedJobs) << 8);
        __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
        return true;
    case gopcompose::Verdict::Draw:
        break;
    }
    if (job.scaledWidth || job.scaledHeight) {
        // The desktop's own surface is still what the pipes stretch: only the pointer's plane moves over it.
        if (job.kind == Job::kCursor && !job.refresh && job.overlay && fPanel.flipped && !fScaledPixels && runCursorPosition(job)) {
            fSwapTimeline->accounting.work.cursorPresented();
            if (shown) *shown = true;
            return true;
        }
        if (cursorPlaneEnabled() && fCursorMode && !job.refresh && (job.overlay || job.overlayChanged || fCursorPlaneShown))
            cursorRefusal(PianoDpuCursorResult::scaled);
        if (!clearCursorPlane()) return false;
    }
    const auto scaled = runScaledJob(job);
    if (scaled != ScaledResult::fallback) {
        if (shown) *shown = scaled == ScaledResult::shown;
        return scaled == ScaledResult::shown;
    }
    // Direct swaps already examined this frame before attempting a lease.
    if (fSwapTimeline->bootCover.enabled && (!fDirectEnabled || job.refresh) &&
        coverBootSwap(job, static_cast<IOSurface *>(const_cast<void *>(job.base)), covered))
        return true;
    return drawJob(job, covered, flipped, shown);
}

// The tiles of the frame did not decode: PianoDpu took it off the panel again, the frame before it is back. A job that writes the
// surface and came after the fence this frame was judged finished by explains that: the frame is whole once that job is done, and is
// offered again then. The swap stays open meanwhile, so the frame before it keeps its surface. Without such a job it is not known
// when the frame is whole: false, and the caller composes it.
bool __attribute__((noinline)) NativeGopDisplay::flipOnceWhole(const Job &job, IOSurface *base, PianoDpuFlipRequest &request)
{
    auto &state = *fSwapTimeline;
    while (request.result == kPianoDpuFlipFault && job.surfaceAcquire && job.fenceSequence) {
        NativeAdrenoSurfaceFenceReply reply = {};
        const uint32_t answer = querySurfaceFence(base, reply);
        if (answer != NativeAdrenoSurfaceFenceAnswerDiscarded &&
            (answer != NativeAdrenoSurfaceFenceAnswerReply || !reply.matched || reply.writer <= state.acquiredFence))
            return false;
        bool answered = false;
        if (answer == NativeAdrenoSurfaceFenceAnswerDiscarded ||
            !waitGpuFence(reply.writer, &answered, mach_absolute_time(), true) || surfaceDiscarded(job)) {
            state.frameHeld = true;   // known not to be whole: neither shown nor composed, the job asks for its fence again
            return false;
        }
        static unsigned late;
        if (++late <= 8 || late % 100 == 0)
            GOPLOG("swap %u was offered at fence %llu, its surface was still written by %llu: offered again (%u so far)\n",
                   gFlipTraceJob.swapID, state.acquiredFence, reply.writer, late);
        state.acquiredFence = reply.writer;
        state.fenceObservedUs = ticketNowUs();
        if (dpuFlip(base, &request, true))
            return true;
        if (state.frameHeld)
            return false;
    }
    return false;
}

bool NativeGopDisplay::drawJob(const Job &job, bool covered, bool *flipped, bool *shown)
{
    IOSurface *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    IOSurface *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay o;
    overlayOf(cursor, job.x1, job.y1, &o, job.cursor);
    const uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    Rect onPanel = gopcompose::overlayOnPanel(o, width, height);
    const Rect whole = gopcompose::panelRect(width, height);
    const bool frameCovered = job.refresh ? fFrameCovered : covered;
    bool flipWithheld = false;
    const bool cursorHandled = !job.scaledWidth && !job.scaledHeight &&
        runCursorJob(job, base, cursor, o, onPanel, frameCovered, *flipped, false, &flipWithheld);
    if (fSwapTimeline->frameHeld)
        return false;
    if (flipWithheld)
        __atomic_add_fetch(&gFlipWithheldUncovered, 1, __ATOMIC_RELAXED);
    if (cursorHandled) {
        if (*flipped) ++fFlips;
        else fSwapTimeline->accounting.work.cursorPresented();
        if (shown) *shown = true;
        if (!onPanel.empty()) {
            fCursorX = o.x;
            fCursorY = o.y;
        }
        if (*flipped) __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        return true;
    }
    if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE)) return false;
    if (job.refresh && fCursorPlaneShown && cursorPlaneEnabled()) {
        // A refresh of the splash background must not paint a second cursor.
        onPanel = {};
        cursor = nullptr;
    } else if (!clearCursorPlane()) {
        return false;
    }
    // Damage (§5c): only for a frame the GPU's fence covered (a refresh: the frame on screen was), never once an audit failed, and not
    // when the periodic whole composition is due.
    const uint64_t jobStart = mach_absolute_time();
    bool fullDue = false;
    if (fDamageFullS && fLastFullCompose) {
        uint64_t period = 0;
        nanoseconds_to_absolutetime(uint64_t(fDamageFullS) * 1000000000ull, &period);
        fullDue = jobStart - fLastFullCompose >= period;
    }
    auto &plan = fSwapTimeline->plan;
    plan = gopcompose::planJob(fPanel, job, onPanel, whole,
                                                gopcompose::damageAllowed(fDamageMode && !fDamageAuditOff, frameCovered, fullDue));
    if (fScaledPixels) {
        // Replace the packed pixels before presenting the inherited geometry.
        plan = gopcompose::fullCopyPlan(whole);
    } else if (job.scaledWidth) {
        // The scaler did not take this desktop: stretched to the panel by the copy, all of it (its damage is in its own pixels).
        const bool bootBack = job.flip || fPanel.flipped;
        plan = gopcompose::fullCopyPlan(whole);
        plan.bootBack = bootBack;
    }
    auto &request = fSwapTimeline->flip;
    request = {};
    if (plan.tryFlip && !frameCovered && !flipWithheld)
        __atomic_add_fetch(&gFlipWithheldUncovered, 1, __ATOMIC_RELAXED);
    // An uncovered swap is still being written: compose it into the boot framebuffer instead of scanning its live IOSurface.
    if (plan.tryFlip && frameCovered &&
        (dpuFlip(base, &request, frameCovered) || (!job.refresh && flipOnceWhole(job, base, request)))) {
        *flipped = true;
        ++fFlips;
        if (!job.refresh)
            recordLatch(request, true);
    }
    if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE))
        return false;
    if (fSwapTimeline->frameHeld)
        return false;
    if (fDamageMode && !*flipped && job.kind == Job::kFull && !job.refresh) {   // why a frame was composed whole, or that none of it was
        if (plan.full)
            ++*(job.frameAll ? &fWholeNoRegion : !frameCovered ? &fWholeUncovered : fullDue ? &fWholePeriodic : &fWholeOther);
        else if (plan.damage && !plan.count)
            fDamageNothing++;
    }
    return finishDraw(job, flipped, shown, base, cursor, o, onPanel, frameCovered, jobStart);
}

bool NativeGopDisplay::finishDraw(const Job &job, bool *flipped, bool *shown, IOSurface *base, IOSurface *cursor,
                                  const gopcompose::Overlay &o, const Rect &onPanel, bool frameCovered, uint64_t jobStart)
{
    const Rect whole = gopcompose::panelRect(uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    auto &plan = fSwapTimeline->plan;
    auto &request = fSwapTimeline->flip;
    bool copied = false;
    bool *frameCopied = shown ? &copied : nullptr;
    if (!*flipped && plan.count) {
        auto copy = gopgpu::Result::inactive;
        if (!job.refresh && job.kind == Job::kFull && __atomic_load_n(&fGpuPresenterActive, __ATOMIC_ACQUIRE)) {
            [&]() __attribute__((noinline)) {
                const bool thumb = fThumbPeriod && (!fThumbNext || jobStart >= fThumbNext);
                const bool wholeFrame = plan.full && !fScaledPixels && !job.scaledWidth && !thumb && frameCovered &&
                                        (onPanel.empty() || ensureBuffers());
                copy = gopgpu::present(fScanoutMap, wholeFrame && base ? gpuCopySource(base) : gopgpu::Frame{});
            }();
        }
        if (copy == gopgpu::Result::stopped || !presentationOnline() ||
            __atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE))
            return false;
        if (copy == gopgpu::Result::gpu) {
            copied = true;
            __asm__ volatile("dsb sy" ::: "memory");
            if (!onPanel.empty()) {
                // The GPU replaced every base pixel, including the old
                // glyph. Blend the new glyph with the same clipped CPU path.
                auto &glyph = fSwapTimeline->glyph;
                glyph = {};
                gopcompose::addRect(glyph, onPanel);
                if (compose(glyph, job, base, cursor, o, onPanel))
                    return false;
            }
        } else {
            if (compose(plan, job, base, cursor, o, onPanel, nullptr, nullptr, false, frameCopied)) {
                if (!job.refresh)
                    return false; // the required row buffers could not be allocated
                fRefreshAborts++;
                gopcompose::abortedJob(fPanel, plan, onPanel);
                return true;
            }
            gopgpu::countFallback(fScanoutMap, copy);
        }
    }
    if (fAuditFailedNow) {   // the region left out a pixel that changed: damage off, the whole panel now
        fAuditFailedNow = false;
        fDamageAuditOff = true;
        [&]() __attribute__((noinline)) {
            GOPLOG("damage: a frame's dirty region %d,%d %dx%d left out a change: panel (%d, %d) showed #%08x, the frame has #%08x (%u of "
                   "%u points differ); damage copies off for this boot, the whole panel composed now (the cursor %d,%d %dx%d)\n",
                   plan.frameRect.x, plan.frameRect.y, plan.frameRect.w, plan.frameRect.h, fAuditX, fAuditY, fAuditShown, fAuditWanted,
                   fAuditBad, fAuditCount, onPanel.x, onPanel.y, onPanel.w, onPanel.h);
        }();
        plan = gopcompose::planJob(fPanel, job, onPanel, whole, false);
        copied = false;
        if (compose(plan, job, base, cursor, o, onPanel, nullptr, nullptr, false, frameCopied))
            return false;
    }
    if (!*flipped && plan.full && plan.count)
        fLastFullCompose = jobStart;
    if (!*flipped && plan.count) {
        if (!restoreScaled())
            return false;
        // The copy never shows half done: the boot framebuffer goes back on the panel only now.
        if (plan.bootBack) {
            if (!dpuFlip(nullptr, &request))
                copied = false;
            else if (!job.refresh && copied)
                recordLatch(request, false);
        }
        if (job.flip && (plan.full || plan.damage) && !job.refresh) {
            fFlipCopies++;
            if (plan.cursorForced && !fCursorForced++)
                GOPLOG("flip mode: software cursor fallback composed a frame into the boot framebuffer\n");
        }
    }
    if (!onPanel.empty()) {
        fCursorX = o.x;
        fCursorY = o.y;
    }
    if (*flipped || (plan.count && plan.full))   // the panel shows the whole current state again
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    gopcompose::commitJob(fPanel, plan, *flipped, onPanel);
    if (shown) *shown = *flipped || copied;
    return true;
}

bool NativeGopDisplay::directProducerReady(const Job &job)
{
    if (!job.scanoutFamilyReady)
        return false;
    if (!job.scanoutActive)
        return true;
    pianodisplay::Fence now;
    if (!readDirectFence(now))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if ((job.scanoutActive & (1u << i)) && !now.covers(job.scanout[i].producer))
            return false;
    return true;
}

bool NativeGopDisplay::directSourcesCurrent(const Job &job)
{
    const void *surfaces[] = {job.base, job.overlay};
    for (unsigned i = 0; i < 2; ++i) {
        const auto *surface = static_cast<const IOSurface *>(surfaces[i]);
        if (surface && (ioSurfaceMemory(surface) != job.scanout[i].memory || ioSurfaceUnlockSeed(surface) != job.scanout[i].seed))
            return false;
    }
    return true;
}

void __attribute__((noinline)) NativeGopDisplay::recordDirectLeaseFailure(pianodisplay::LeaseDiagnostic diagnostic,
    IOSurface *base, IOMemoryDescriptor *memory, const gopdirect::Surface *pixels)
{
    gopdirect::Surface current;
    if (!pixels && base) {
        current = ioSurfacePackedRgb(base, memory);
        pixels = &current;
    }
    gopdirect::LeaseBufferFacts facts;
    if (pixels) {
        // Read the allocation's advertised layout before the verified &BGA-to-BGRA normalization.
        const auto layout = ioSurfaceLayout(base, pixels->planes);
        facts = {{pixels->fourcc, unsigned(layout), pixels->width, pixels->height, pixels->rowBytes, diagnostic.usage}};
    }
    fSwapTimeline->leaseStats.record(diagnostic.failure, facts);
}

bool __attribute__((noinline)) NativeGopDisplay::runOrdinaryFallback(const Job &job, bool retired, bool covered,
    bool &flipped, bool *shown, bool deferFence)
{
    if (deferFence) {
        const auto acquire = waitDirectFallback(job);
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline())
            return false;
        retired = acquire.retired;
        covered = acquire.covered;
    }
    const bool finished = runJob(job, retired, covered, &flipped, shown);
    return finished || (!job.scaledWidth && !fScaledPixels && !fSwapTimeline->frameHeld);
}

bool NativeGopDisplay::runDirectJob(const Job &job, bool retired, bool covered, bool &flipped, bool *shown, bool deferFence)
{
    using namespace gopdirect;
    const uint64_t closed = __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE);
    if (closed && job.serial <= closed)
        return keepDirect();
    if (job.refresh) {
        return fDirectNeedsShadow || fDirectAwaitingBase || (closed && fDirectLastAttempt <= closed) || runOrdinaryFallback(job, retired, covered, flipped, shown, deferFence);
    }
    if (fDirectNeedsShadow && job.fenced && !retired && cursorCanOutliveBase(job))
        return releasePanelSurface(true) && leaveDirectUndrawn(job, covered);
    if (fDirectAwaitingBase && !(job.scanoutChanged & 1u))
        return true;

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    const bool unsupported = !supportedShadow(job.scanoutActive, cursor != nullptr);
    bool ready = directProducerReady(job);
    // In this order: a discarded job counts as done. Neither a lease nor a later refresh shows what it left.
    if (ready && surfaceDiscarded(job)) {
        fSwapTimeline->acquiredFence = NativeAdrenoSurfaceFenceNever;
        if (fDirectNeedsShadow)
            return releasePanelSurface() && leaveDirectUndrawn(job, false);
        fDirectAwaitingBase = false;
        return runOrdinaryFallback(job, false, false, flipped, shown, false);
    }
    if (deferFence && ready) {   // a lease's frame has no wait to time: its producer was done before
        fSwapTimeline->fenceObservedUs = ticketNowUs();
        traceFence(job, {true, true}, job.scanout[0].producer.issued);
        PianoGpuFrame frame = beginFrame();
        endFrame(frame, job.scanout[0].producer.issued);
    }
    bool stale = !directSourcesCurrent(job);
    auto &cover = fSwapTimeline->bootCover;
    const bool wasCovering = cover.coveredUs != 0;
    // Keep the base plane on ordinary scanout until the boot cover finishes.
    if (cover.enabled && retired && coverBootSwap(job, base, covered && !unsupported && !stale)) {
        noteJobFence(job, covered);
        return true;
    }
    auto *memory = base ? ioSurfaceMemory(base) : nullptr;
    const bool sameBacking = fDirectSurface && base &&
        (reinterpret_cast<OSObject *>(base) == fDirectSurface || memory == fDirectBacking);
    // The surface on the panel was drawn again in place. A lease needs a window of its own: it is shown again as an ordinary frame.
    const bool again = sameBacking && (job.scanoutChanged & 1u);
    if (again && !keepDirect())
        return false;

    const bool hardwareCursor = cursorPlaneEnabled() && fCursorMode;
    const bool cursorUpdate = fDirectNeedsShadow && hardwareCursor && !unsupported &&
        base && job.kind == Job::kCursor && !(job.scanoutChanged & ~2u) &&
        reinterpret_cast<OSObject *>(base) == fDirectSurface && memory == fDirectBacking;
    Reason updateRefusal = Reason::none;
    if (cursorUpdate) {
        if (stale)
            updateRefusal = Reason::seedChanged;
        else if (!ready)
            updateRefusal = job.fenced ? Reason::pendingFence : Reason::missingFence;
        else if (!directLeaseCurrent())
            updateRefusal = Reason::lease;
        else {
            gopcompose::Overlay overlay;
            if ((!cursor || overlayOf(cursor, job.x1, job.y1, &overlay, job.cursor)) &&
                runCursorJob(job, base, cursor, overlay, gopcompose::overlayOnPanel(overlay, fVideo.v_width, fVideo.v_height),
                             covered, flipped, true)) {
                if (shown) *shown = true;
                return true;
            }
            updateRefusal = Reason::cursor;
        }
    }

    const auto tryDirect = [&]() __attribute__((noinline)) -> bool {
        using F = pianodisplay::LeaseFailure;
        pianodisplay::LeaseDiagnostic leaseDiagnostic{F::cursorCurrent};
        const Surface *leasePixels = nullptr;
        fDirectLastAttempt = job.serial;
        const bool admitCursor = hardwareCursor && cursor;
        Reason refusal = updateRefusal;
        if (refusal == Reason::none)
            refusal = job.scanoutActive == 3 && !admitCursor ? Reason::cursor :
                      unsupported ? Reason::slotMove : Reason::roles;
        // A packed desktop in the boot framebuffer gives way to a frame through the same scaler; one of the panel's size is composed first.
        const bool scaledJob = job.scaledWidth || job.scaledHeight;
        if ((!fScaledPixels || scaledJob) && base && job.scanoutFullscreen &&
            pianodpu::overlay::singleBaseSwap(job.scanoutActive, job.scanoutChanged, admitCursor)) {
            auto &layer = fSwapTimeline->layer;
            layer = {};
            Surface &s = layer.surface;
            s = ioSurfacePackedRgb(base, memory);
            s.fence = ready ? Fence::retired : job.fenced ? Fence::pending : Fence::missing;
            const bool lossless = __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0;
            // program_hardware_gated established that all of the desktop is on all of the panel.
            layer.src = layer.dst = {0, 0, kPanelWidth, kPanelHeight};
            if (scaledJob) layer.src = {0, 0, int32_t(job.scaledWidth), int32_t(job.scaledHeight)};
            layer.color = Color::matchingSdr;
            layer.identityTransform = true;
            if (stale)
                refusal = Reason::seedChanged;
            else if (!ready)
                refusal = s.fence == Fence::pending ? Reason::pendingFence : Reason::missingFence;
            else {
                refusal = compositorHandoff(true, job.scanoutActive, job.scanoutChanged, layer, lossless, admitCursor);
                if (refusal == Reason::none &&
                    (fDpuSwaps || fVideoPhys != pianodpu::kSplash || fVideo.v_rowBytes != pianodpu::kSplashStride ||
                     fVideo.v_width != kPanelWidth || fVideo.v_height != kPanelHeight))
                    refusal = Reason::hardware;
            }
            if (refusal == Reason::none) {
                auto &request = fSwapTimeline->direct;
                request = {};
                request.flip.size = sizeof request;
                request.flip.version = kPianoDpuDirectVersion;
                request.flip.surface = base;
                request.flip.memory = memory;
                request.activeSlots = job.scanoutActive;
                request.changedSlots = job.scanoutChanged;
                request.seed = job.scanout[0].seed;
                request.producer = job.scanout[0].producer;
                IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
                // The producer's retained lease covers this backing, seed and fence.
                const auto outcome = leasedHandoff(job.scanoutActive, job.scanoutChanged, layer,
                    [&] {
                        leasePixels = &s;
                        if (!gpu) {
                            leaseDiagnostic.failure = F::noService;
                            return false;
                        }
                        const bool leased = takeDirectLease(job, gpu, request, leaseDiagnostic, stale);
                        cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));   // a move shown meanwhile brings its own
                        if (!leased)
                            return false;
                        if (!request.lease) {
                            leaseDiagnostic.failure = F::emptyToken;
                            return false;
                        }
                        s = ioSurfacePackedRgb(base, memory);
                        s.fence = Fence::retired;
                        return true;
                    }, [&] {
                        fillRgbFlip(request.flip, s, bgraFetchFormat(s, lossless));
                        request.plane = compressedPlane(s, request.seed);
                        return callDirectFrame(request, job, job.scanoutActive & 2u ? cursor : nullptr);
                    }, lossless, admitCursor);
                refusal = outcome.refusal;
                const auto result = outcome.result;
                if (request.lease) {
                    if (!job.refresh && result == kPianoDpuFlipShown)
                        recordLatch(request.flip, true);
                    auto *lease = static_cast<OSObject *>(request.lease);
                    if (result == kPianoDpuFlipShown) {
                        auto *object = reinterpret_cast<OSObject *>(base);
                        object->retain();
                        OSSafeReleaseNULL(fDirectSurface);
                        fDirectSurface = object;
                        fDirectBacking = memory;
                        OSSafeReleaseNULL(fDirectLease);
                        fDirectLease = lease;
                        fDirectNeedsShadow = true;
                        fDirectAwaitingBase = false;
                        fPanel = {};
                        fPanel.flipped = true;
                        if (fScaledPixels) {   // a return to the boot framebuffer reads the panel's own rows: black, not a packed desktop
                            clearScanout();
                            __atomic_store_n(&fScaledPixels, false, __ATOMIC_RELEASE);
                        }
                        __atomic_add_fetch(&fDirectHits, 1, __ATOMIC_RELAXED);
                        ++fFlips;
                        if (s.fourcc == gopcompose::kFormatBGRALossless)
                            ++fLosslessFlips;
                        if (s.ubwc.compressed())
                            ++fSwapTimeline->compressedShown;
                        flipped = true;
                        if (shown) *shown = true;
                        noteJobFence(job, true);
                        return true;
                    }
                    lease->release();
                    fDirectNeedsShadow |= outcome.needsShadow();
                    if (refusal == Reason::none && result < kPianoDpuFlipResults)
                        __atomic_add_fetch(&fDirectDpuRefused[result], 1, __ATOMIC_RELAXED);
                }
                if (result == kPianoDpuFlipFence || result == kPianoDpuFlipStale)
                    stale = true;  // The checked revision changed after it left this worker.
                if (refusal == Reason::lease && !directProducerReady(job))
                    stale = true;
            }
            if (refusal == Reason::format && __atomic_load_n(&fDirectRefused[unsigned(refusal)], __ATOMIC_RELAXED) < 8) [&]() __attribute__((noinline)) {
                const char *layout = s.layout == Layout::linear ? "linear" : s.layout == Layout::tiled ? "tiled" :
                                     s.layout == Layout::compressed ? "compressed" : "unverified";
                GOPLOG("direct scanout format refusal: IOSurface %#x %ux%u planes %u, %s, element %u, offset %llu row %llu\n",
                       ioSurfacePixelFormat(base), s.width, s.height, s.planes, layout, s.bytesPerElement, s.offset, s.rowBytes);
            }();
        }
        if (refusal == Reason::lease)
            recordDirectLeaseFailure(leaseDiagnostic, base, memory, leasePixels);
        if (refusal != Reason::none)
            __atomic_add_fetch(&fDirectRefused[unsigned(refusal)], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&fDirectFallbacks, 1, __ATOMIC_RELAXED);
        return false;
    };
    if (!cover.enabled && !again && job.serial != fDirectLastAttempt && tryDirect()) {
        if (wasCovering)
            __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        return true;
    }

    // The DPU may still lease this very frame. Importing its UBWC tiles for composition can then wait for the
    // shadow that composition would submit. The lease ends first, including on a retry of this serial
    // (tryDirect runs once and the return uses a separate request).
    if (fDirectNeedsShadow && fSwapTimeline->direct.flip.result == kPianoDpuFlipIndeterminate)
        return releasePanelSurface() && leaveDirectUndrawn(job, covered);

    // This picture of a scaled desktop could not be scanned out itself: the scaler takes a packed copy of it.
    if (fDirectNeedsShadow && job.scaledWidth && !unsupported && !stale && ready && updateRefusal != Reason::lease) {
        if (!clearCursorPlane())
            return false;   // the copy carries its own pointer
        const auto scaled = runScaledJob(job);
        if (scaled != ScaledResult::fallback) {
            if (shown) *shown = scaled == ScaledResult::shown;
            return scaled == ScaledResult::shown;
        }
    }

    // Outside a direct handoff the normal flip, hardware cursor and copy
    // paths own the frame. A live direct window has to retire through shadow.
    if (!fDirectNeedsShadow && !unsupported && !stale) {
        fDirectAwaitingBase = false;
        return runOrdinaryFallback(job, retired, covered, flipped, shown, deferFence);
    }
    // An unsupported slot, stale backing or failed producer can only keep a
    // known image. Never read the previous direct allocation as a recovery source.
    if (unsupported || stale || !ready || updateRefusal == Reason::lease) {
        if (!releasePanelSurface())
            return false;
        // The swap's own frame, late or written again: the retry reads it once its fence has passed.
        return (!stale && (!job.fenced || retired)) || leaveDirectUndrawn(job, covered);
    }
    return composeDirect(job, base, cursor, covered, shown);
}

// What composeDirect() draws and where. In a frame of its own, gone before the composition: the pointer's plane is moved from inside
// that, down to PianoDpu, on the same stack. False: the pointer has no picture.
bool __attribute__((noinline)) NativeGopDisplay::planDirectShadow(const Job &job, IOSurface *cursor)
{
    auto &work = fSwapTimeline->directShadow;
    work.overlay = {};
    if (cursor && !overlayOf(cursor, job.x1, job.y1, &work.overlay, job.cursor))
        return false;
    const auto width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    work.onPanel = gopcompose::overlayOnPanel(work.overlay, width, height);
    auto &shadow = fSwapTimeline->shadow;
    shadow = job;
    shadow.flip = false;
    if (fScaledPixels || job.scaledWidth || fDirectNeedsShadow || !fPanel.current)
        shadow.kind = Job::kFull;
    auto panel = fPanel;
    panel.flipped = false;
    work.plan = gopcompose::planJob(panel, shadow, work.onPanel, gopcompose::panelRect(width, height));
    return true;
}

// A frame that got no lease, composed into the boot framebuffer, which then takes the direct frame's place on the panel.
bool __attribute__((noinline)) NativeGopDisplay::composeDirect(const Job &job, IOSurface *base, IOSurface *cursor, bool covered, bool *shown)
{
    using namespace gopdirect;
    if (!planDirectShadow(job, cursor))
        return releasePanelSurface();
    auto &work = fSwapTimeline->directShadow;
    auto &shadow = fSwapTimeline->shadow;
    bool owed = false;   // the desktop was written again under the rows: the next tick draws it (queueRetry)
    const bool settled = settleShadow([&] {
        if (fDirectShadowSerial == job.serial)
            return ShadowResult::complete;
        if (!work.plan.count)
            return ShadowResult::unsupported;
        bool complete = false;
        auto &pointer = fSwapTimeline->composeCursor;
        pointer.begin(fDirectNeedsShadow && cursor && work.plan.full);
        // A pointer that can move takes two compositions. The boot framebuffer keeps the last picture until both are whole:
        // it is what the panel goes back to when either is refused.
        const bool deferred = pointer.active;
        const bool aborted = compose(work.plan, shadow, base, cursor, work.overlay, work.onPanel, &complete, nullptr, false, nullptr,
                                     false, deferred);
        pointer.active = false;
        if (aborted)
            return ShadowResult::aborted;
        if (deferred) {
            const auto current = [&] { return directSourcesCurrent(shadow) && directProducerReady(shadow); };
            if (!complete) {
                owed = !current();   // else a layer cannot be read, and a retry would find it the same
                return ShadowResult::unsupported;
            }
            const auto pointerDrawn = redrawMovedCursor(job, base, cursor, work.overlay, work.onPanel);
            if (pointerDrawn == ShadowResult::aborted)
                return ShadowResult::aborted;
            const uint64_t began = mach_absolute_time();
            if (pointerDrawn != ShadowResult::complete ||
                !publishShadow(work.plan, fScanout, fDirectShadowPixels, size_t(fVideo.v_rowBytes), current)) {
                owed = true;
                return ShadowResult::unsupported;
            }
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
            fWriteNs += ns;
            fCopyNs += ns;
        } else if (!complete) {
            return ShadowResult::unsupported;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        fDirectShadowSerial = job.serial;
        return ShadowResult::complete;
    }, [&] {
        // Only a completed composition is a picture to show.
        return fDirectShadowSerial == job.serial ? restoreDirect() && restoreScaled() : releasePanelSurface();
    }, [&] {
        fDirectAwaitingBase = false;
        gopcompose::commitJob(fPanel, work.plan, false, work.onPanel);
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        if (shown) *shown = fDirectShadowSerial == job.serial;
    });
    return settled && owed ? leaveDirectUndrawn(job, covered) : settled;
}

// The panel does not show this job's frame. The next tick draws the whole panel from the layers then on screen (queueRetry), so the
// desktop does not wait for another swap.
void NativeGopDisplay::leaveUndrawn(const Job &job)
{
    fPanel.current = false;
    fDirectAwaitingBase = false;
    if (!job.refresh)
        ++fUnfinishedJobs;
    GOP_TRACE(tracedPanel(), kPianoTraceUnfinished, fSwapTimeline->shown.content(), job.fenced ? job.fence : 0,
              (job.refresh ? 1u : 0u) | uint32_t(fUnfinishedJobs) << 8);
    __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
}

bool NativeGopDisplay::leaveDirectUndrawn(const Job &job, bool covered)
{
    noteJobFence(job, covered);
    leaveUndrawn(job);
    return true;
}

bool NativeGopDisplay::skipChangedFrame(const Job &job)
{
    // Retire the previous panel fetch before releasing the serial.
    if (!releasePanelSurface() || !clearCursorPlane() || !restoreScaled()) return false;
    fPanel = {};
    leaveUndrawn(job);
    return true;
}

// A detached movie is behind the premultiplied desktop and in front of
// the background. Composite all three layers into the captured framebuffer.
// Stage first so a stale input cannot leave a half-painted window on screen.
bool NativeGopDisplay::runVideoJob(const Job &job, bool covered, bool &shown)
{
    // The CPU reads all three layers: the desktop composition's fence rule applies, not a scanout lease's producer proof.
    noteJobFence(job, covered);
    if ((job.refresh ? !panelFenceReady() : job.fenced && !covered) || (job.underlay.surface && !job.underlay.ready) ||
        (fDirectEnabled && !directSourcesCurrent(job)))
        return skipChangedFrame(job);
    if (!keepDirect() || !clearCursorPlane()) return false;

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay overlay;
    overlayOf(cursor, job.x1, job.y1, &overlay, job.cursor);
    const auto onPanel = gopcompose::overlayOnPanel(overlay, fVideo.v_width, fVideo.v_height);
    auto &plan = fSwapTimeline->plan;
    plan = gopcompose::fullCopyPlan(gopcompose::panelRect(fVideo.v_width, fVideo.v_height));
    bool complete = false;
    if (compose(plan, job, base, cursor, overlay, onPanel, &complete) || !complete)
        return !fSwapTimeline->frameHeld && skipChangedFrame(job);   // held: the frame on the panel stays until the desktop decodes
    __asm__ volatile("dsb sy" ::: "memory");
    if (!restoreScaled() || (fPanel.flipped && !dpuFlip(nullptr, &fSwapTimeline->fallbackFlip)))
        return false;
    shown = true;
    fPanel.flipped = false;
    fDirectAwaitingBase = false;
    gopcompose::commitJob(fPanel, plan, false, onPanel);
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    return true;
}

// The newest fence the GPU handed out (the swap path only: it also looks PianoA830's service up, once a second until found).
bool NativeGopDisplay::gpuFence(uint32_t *fence, pianodisplay::Fence *direct)
{
    if (!fGpuFences || !fGpuFenceSymbol)
        return false;
    if (!fGpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fGpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fGpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching("PianoA830");
        IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!gpu)
            return false;
        __atomic_store_n(&fGpu, gpu, __ATOMIC_RELEASE);
        GOPLOG("GPU fences from %s: a swap's copy waits for the GPU work handed out before it (at most %u ms)\n",
              gpu->getName(), fGpuFenceWaitMs);
    }
    if (direct) {
        if (!readDirectFence(*direct) || !direct->fresh())
            return false;
        *fence = direct->issued;
        return true;
    }
    uint32_t retired = 0;
    return readGpuFences(fence, &retired);
}

// Ask by the first byte of the retained IOSurface's backing, without taking the GPU's gate. The copy worker asks before the frame's
// flip or copy, so nobody may have wired a new surface yet, and XNU panics on a physical lookup in unwired memory. The worker holds no
// lock here: a first prepare can block.
uint64_t NativeGopDisplay::surfacePage(const IOSurface *surface)
{
    auto *memory = surface ? ioSurfaceMemory(surface) : nullptr;
    if (!memory)
        return 0;
    // A physical lookup only reads: prepare kIODirectionOut (the read direction). An own-direction prepare (kIODirectionNone: InOut
    // for an IOSurface) is refused with XNU's "prepared read only" report while another holder (a kept map) has the memory prepared
    // read-only; kIODirectionOut is accepted then, and wires the memory read-only itself when nobody holds it. complete() names the
    // same direction.
    if (memory->prepare(kIODirectionOut) != kIOReturnSuccess)
        return 0;
    IOByteCount length = 0;
    const uint64_t firstPa = memory->getPhysicalSegment(ioSurfaceBaseOffset(surface), &length, kIOMemoryMapperNone);
    memory->complete(kIODirectionOut);
    return firstPa;
}

uint32_t NativeGopDisplay::querySurfaceFence(const IOSurface *surface, NativeAdrenoSurfaceFenceReply &reply)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    const OSSymbol *symbol = __atomic_load_n(&gSurfaceFenceSymbol, __ATOMIC_ACQUIRE);
    uint64_t firstPa = gpu && symbol ? surfacePage(surface) : 0;
    if (!firstPa)
        return NativeAdrenoSurfaceFenceAnswerNoPage;
    const IOReturn status = gpu->callPlatformFunction(symbol, false, &firstPa, &reply, nullptr, nullptr);
    return status == kIOReturnSuccess ? NativeAdrenoSurfaceFenceAnswerReply
         : status == NativeAdrenoAbiFenceDiscarded ? NativeAdrenoSurfaceFenceAnswerDiscarded : NativeAdrenoSurfaceFenceAnswerNotReady;
}

// The newest job that writes the surface of this page: known from its submit on, before the GPU has run it. 0: not known.
uint64_t NativeGopDisplay::surfaceWriter(uint64_t page) const
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    const OSSymbol *symbol = __atomic_load_n(&gSurfaceFenceSymbol, __ATOMIC_ACQUIRE);
    NativeAdrenoSurfaceFenceReply reply = {};
    return gpu && symbol && gpu->callPlatformFunction(symbol, false, &page, &reply, nullptr, nullptr) == kIOReturnSuccess &&
        reply.matched ? reply.writer : 0;
}

// A recovery gave up the job that wrote the surface. Its fence passes like any other, so ask after the wait.
bool NativeGopDisplay::surfaceDiscarded(const Job &job)
{
    NativeAdrenoSurfaceFenceReply reply = {};
    return job.surfaceAcquire &&
        querySurfaceFence(static_cast<const IOSurface *>(job.base), reply) == NativeAdrenoSurfaceFenceAnswerDiscarded;
}

uint64_t NativeGopDisplay::pickSurfaceFence(const Job &job)
{
    NativeAdrenoSurfaceFenceReply reply = {};
    const uint32_t answer = job.fenceSequence ? querySurfaceFence(static_cast<const IOSurface *>(job.base), reply)
                                              : NativeAdrenoSurfaceFenceAnswerNotReady;
    if (answer == NativeAdrenoSurfaceFenceAnswerDiscarded)
        return NativeAdrenoSurfaceFenceNever;
    const auto pick = NativeAdrenoSurfaceFencePickFence(answer, reply, job.fenced, job.fenceSequence);
    auto &counts = fSwapTimeline->surfFencePick;
    if (pick.kind == NativeAdrenoSurfaceFenceHit) {
        __atomic_fetch_add(&counts.hits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&counts.saved, pick.saved, __ATOMIC_RELAXED);
        return pick.fence;
    }
    if (pick.kind == NativeAdrenoSurfaceFenceMiss)
        __atomic_fetch_add(&counts.misses, 1, __ATOMIC_RELAXED);
    else
        __atomic_fetch_add(&counts.kept, 1, __ATOMIC_RELAXED);
    return 0;
}

// A surface pick can race a writer publication. Recheck after waiting and
// require confirmation before allowing scanout. Fall back to the PROGRAM
// watermark and any later writer we can identify for this page.
bool NativeGopDisplay::checkSurfaceFence(const Job &job, uint32_t swapID, uint64_t picked, uint64_t &global)
{
    NativeAdrenoSurfaceFenceReply reply = {};
    const uint32_t answer = querySurfaceFence(static_cast<const IOSurface *>(job.base), reply);
    if (answer == NativeAdrenoSurfaceFenceAnswerDiscarded) {
        global = NativeAdrenoSurfaceFenceNever;
        return false;
    }
    const bool matched = answer == NativeAdrenoSurfaceFenceAnswerReply && reply.matched && reply.target;
    const uint64_t programmed = job.fenceSequence;
    const uint64_t target = NativeAdrenoSurfaceFenceTarget(reply, programmed);
    const uint64_t writer = reply.unmanifested && reply.target > programmed ? reply.writer : reply.target;
    const bool writerRetired = matched && NativeAdrenoSurfaceFenceRetired(target, reply.retired);
    const auto check = NativeAdrenoSurfaceFenceCheck(picked, programmed, writer, matched,
        NativeAdrenoSurfaceFenceRetired(writer, reply.retired), NativeAdrenoSurfaceFenceRetired(programmed, reply.retired));
    auto &c = fSwapTimeline->surfFenceCheck;
    if (check.unknown)
        __atomic_fetch_add(&c.unknown, 1, __ATOMIC_RELAXED);
    if (check.advanced && writerRetired)
        __atomic_fetch_add(&c.advanced, 1, __ATOMIC_RELAXED);
    if (check.early) {
        if (!__atomic_load_n(&c.early, __ATOMIC_RELAXED)) {
            __atomic_store_n(&c.earlySwap, swapID, __ATOMIC_RELAXED);
            __atomic_store_n(&c.earlyPicked, picked, __ATOMIC_RELAXED);
            __atomic_store_n(&c.earlyWriter, writer, __ATOMIC_RELAXED);
            __atomic_store_n(&c.earlyGlobal, programmed, __ATOMIC_RELAXED);
        }
        uint64_t curMax = __atomic_load_n(&c.maxDist, __ATOMIC_RELAXED);
        while (check.distance > curMax &&
               !__atomic_compare_exchange_n(&c.maxDist, &curMax, check.distance, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            {}
        __atomic_fetch_add(&c.early, 1, __ATOMIC_RELEASE);
    }
    if (matched)
        global = NativeAdrenoSurfaceFenceMax(programmed, target);
    return writerRetired && NativeAdrenoSurfaceFenceRetired(picked, reply.retired);
}

// runDirectJob has finished trying the lease. Let shots use the current
// frame during the GPU wait, then bracket only the ordinary presentation.
gopfence::Acquire NativeGopDisplay::waitDirectFallback(const Job &job)
{
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.finishWrite();
        IOLockUnlock(fCopyLock);
    }
    const auto acquire = waitJobFence(job, true);
    traceFence(job, acquire, fSwapTimeline->acquiredFence);
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.beginWrite();
        IOLockUnlock(fCopyLock);
    }
    if (fSwapTimeline->drawAt)
        fSwapTimeline->drawAt = mach_absolute_time();
    return acquire;
}

// The lease of the frame's buffer. When native-gop-display-lease-wait-ms is non-zero, a refusal that ends by itself is asked again
// (waitDirectLease). stale: the frame was drawn into meanwhile.
bool __attribute__((noinline)) NativeGopDisplay::takeDirectLease(const Job &job, IOService *gpu, PianoDpuDirectRequest &request,
    pianodisplay::LeaseDiagnostic &diagnostic, bool &stale)
{
    auto &waits = fSwapTimeline->leaseWaits;
    const uint64_t started = mach_absolute_time(), before = waits.waits;
    for (;;) {
        uint64_t blocker = 0;
        diagnostic = {};
        if (gpu->callPlatformFunction("native-adreno-display-lease", false, &request, &diagnostic, &blocker, nullptr) == kIOReturnSuccess) {
            if (waits.waits != before)
                waits.end(waits.granted);
            return true;
        }
        if (diagnostic.failure == pianodisplay::LeaseFailure::none)
            diagnostic.failure = pianodisplay::LeaseFailure::platform;
        const bool again = blocker && gopdirect::leaseWaitable(diagnostic.failure) &&
            waitDirectLease(job, blocker, started, gopdirect::leaseBlockedByJob(diagnostic.failure));
        stale = stale || !directSourcesCurrent(job);
        if (!again || stale) {
            if (waits.waits != before)
                waits.end(waits.givenUp);
            return false;
        }
    }
}

// A lease was refused for unfinished GPU work, blocker the newest of it. alone: that one job, and an older one of another program on
// another ring does not hold the frame up. The buffer may have more than one writer: the next try asks for all of them again, under the
// lock that work is submitted with, so the wait itself allows nothing. True when the blocker has passed within the limit, counted from
// started over all of a frame's waits, and the frame can still be shown: the caller asks again. The last frame stays on the
// panel and the cursor moves (cursorWaitSlice), and as in waitDirectFallback a shot can be taken meanwhile.
bool __attribute__((noinline)) NativeGopDisplay::waitDirectLease(const Job &job, uint64_t blocker, uint64_t started, bool alone)
{
    auto &waits = fSwapTimeline->leaseWaits;
    if (!waits.limitNs)
        return false;
    const uint64_t before = mach_absolute_time();
    uint64_t spent = 0;
    absolutetime_to_nanoseconds(before - started, &spent);
    if (spent >= waits.limitNs)
        return false;
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.finishWrite();
        IOLockUnlock(fCopyLock);
    }
    bool answered = false;
    const bool retired = waitGpuFence(blocker, &answered, started, false, waits.limitNs, alone);
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.beginWrite();
        IOLockUnlock(fCopyLock);
    }
    if (fSwapTimeline->drawAt)
        fSwapTimeline->drawAt = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - before, &ns);
    waits.note(ns);
    uint64_t issued = 0, allBefore = 0;
    if (!retired && answered && spent + ns >= waits.limitNs)   // a GPU that does not answer is not a late one
        waits.end(waits.expired);
    else if (retired && alone) {
        waits.end(waits.jobs);
        if (readGpuFenceSequence(&issued, &allBefore) && allBefore < blocker)
            waits.end(waits.overtook);
    }
    const uint64_t closed = __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE);
    return retired && answered && !(closed && job.serial <= closed) && !__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) &&
        presentationOnline() && directProducerReady(job);
}

gopfence::Acquire NativeGopDisplay::waitJobFence(const Job &job, bool ordinary, uint64_t acquireStarted)
{
    PianoGpuFrame frame = beginFrame();
    const auto acquire = waitProducerFence(job, ordinary, acquireStarted);
    endFrame(frame, acquire.covered ? uint32_t(fSwapTimeline->acquiredFence) : 0);
    return acquire;
}

// The lease of the frame's buffer. When native-gop-display-lease-wait-ms is non-zero, a refusal that ends by itself is asked again
// (waitDirectLease). stale: the frame was drawn into meanwhile.
bool __attribute__((noinline)) NativeGopDisplay::takeDirectLease(const Job &job, IOService *gpu, PianoDpuDirectRequest &request,
    pianodisplay::LeaseDiagnostic &diagnostic, bool &stale)
{
    auto &waits = fSwapTimeline->leaseWaits;
    const uint64_t started = mach_absolute_time(), before = waits.waits;
    for (;;) {
        uint64_t blocker = 0;
        diagnostic = {};
        if (gpu->callPlatformFunction("native-adreno-display-lease", false, &request, &diagnostic, &blocker, nullptr) == kIOReturnSuccess) {
            if (waits.waits != before)
                waits.end(waits.granted);
            return true;
        }
        if (diagnostic.failure == pianodisplay::LeaseFailure::none)
            diagnostic.failure = pianodisplay::LeaseFailure::platform;
        const bool again = blocker && gopdirect::leaseWaitable(diagnostic.failure) &&
            waitDirectLease(job, blocker, started, gopdirect::leaseBlockedByJob(diagnostic.failure));
        stale = stale || !directSourcesCurrent(job);
        if (!again || stale) {
            if (waits.waits != before)
                waits.end(waits.givenUp);
            return false;
        }
    }
}

// A lease was refused for unfinished GPU work, blocker the newest of it. alone: that one job, and an older one of another program on
// another ring does not hold the frame up. The buffer may have more than one writer: the next try asks for all of them again, under the
// lock that work is submitted with, so the wait itself allows nothing. True when the blocker has passed within the limit, counted from
// started over all of a frame's waits, and the frame can still be shown: the caller asks again. The last frame stays on the
// panel and the cursor moves (cursorWaitSlice), and as in waitDirectFallback a shot can be taken meanwhile.
bool __attribute__((noinline)) NativeGopDisplay::waitDirectLease(const Job &job, uint64_t blocker, uint64_t started, bool alone)
{
    auto &waits = fSwapTimeline->leaseWaits;
    if (!waits.limitNs)
        return false;
    const uint64_t before = mach_absolute_time();
    uint64_t spent = 0;
    absolutetime_to_nanoseconds(before - started, &spent);
    if (spent >= waits.limitNs)
        return false;
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.finishWrite();
        IOLockUnlock(fCopyLock);
    }
    bool answered = false;
    const bool retired = waitGpuFence(blocker, &answered, started, false, waits.limitNs, alone);
    if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.beginWrite();
        IOLockUnlock(fCopyLock);
    }
    if (fSwapTimeline->drawAt)
        fSwapTimeline->drawAt = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - before, &ns);
    waits.note(ns);
    uint64_t issued = 0, allBefore = 0;
    if (!retired && answered && spent + ns >= waits.limitNs)   // a GPU that does not answer is not a late one
        waits.end(waits.expired);
    else if (retired && alone) {
        waits.end(waits.jobs);
        if (readGpuFenceSequence(&issued, &allBefore) && allBefore < blocker)
            waits.end(waits.overtook);
    }
    const uint64_t closed = __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE);
    return retired && answered && !(closed && job.serial <= closed) && !__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) &&
        presentationOnline() && directProducerReady(job);
}

// The refresh rate the display shows frames at, 0 while it is dark.
uint32_t NativeGopDisplay::litHz() const
{
    return (!fPowerPublished || fPowerPublishedOn) && (!fExternal || fPlugged) && presentationOnline()
        ? __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED) : 0;
}

// The refresh the worker's frame is for, when the GPU's clock follows this display's frames; wanted 0: it does not.
PianoGpuFrame NativeGopDisplay::beginFrame()
{
    const uint64_t now = mach_absolute_time(), stamp = __atomic_load_n(&fTimedVblankStamp, __ATOMIC_ACQUIRE);
    if (stamp)
        fSwapTimeline->vsync = stamp;
    uint32_t lit[2] = {};
    for (unsigned i = 0; i < 2; ++i)
        if (const NativeGopDisplay *display = __atomic_load_n(&sDisplays[i], __ATOMIC_ACQUIRE))
            lit[i] = display->litHz();
    PianoGpuFrame frame{};
    if (!goprefresh::setsGpuClock(lit, fExternal) || __atomic_exchange_n(&gFrameTimed, true, __ATOMIC_ACQUIRE))
        return frame;
    frame.period = refreshAbsoluteTime(goprefresh::periodNs(lit[fExternal]));
    frame.wanted = goprefresh::fenceDeadlineAbs(now, fSwapTimeline->vsync, frame.period, refreshAbsoluteTime(500000));
    return frame;
}

// The GPU finished it; fence 0: it did not, or nobody can tell.
void NativeGopDisplay::endFrame(PianoGpuFrame &frame, uint32_t fence)
{
    if (!frame.wanted)
        return;
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    const OSSymbol *symbol = __atomic_load_n(&gGpuFrameSymbol, __ATOMIC_ACQUIRE);
    frame.fence = fence;
    if (fence && gpu && symbol)
        gpu->callPlatformFunction(symbol, false, &frame, nullptr, nullptr, nullptr);
    __atomic_store_n(&gFrameTimed, false, __ATOMIC_RELEASE);
}

gopfence::Acquire NativeGopDisplay::waitProducerFence(const Job &job, bool ordinary, uint64_t acquireStarted)
{
    using S = gopfence::Source;
    auto &state = *fSwapTimeline;
    state.fenceObservedUs = 0;
    state.acquiredFence = job.fenceSequence ? job.fenceSequence : job.fence;
    state.acquireSource = job.fenced ? S::global : S::none;
    if (!job.fenced)
        return {};

    const auto wait = [&](uint64_t fence, S source, bool &answered) {
        state.acquireSource = source;
        const uint64_t before = mach_absolute_time();
        const bool retired = waitGpuFence(fence, &answered, acquireStarted, job.fenceSequence != 0);
        uint64_t elapsed = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - before, &elapsed);
        __atomic_fetch_add(&state.acquireWaitNs[unsigned(source)], elapsed, __ATOMIC_RELAXED);
        return retired;
    };
    bool answered = false;
    if (ordinary) {
        const uint64_t picked = pickSurfaceFence(job);
        // The previous frame stays until a swap brings another: no refresh draws a surface whose fence never retires.
        if (picked == NativeAdrenoSurfaceFenceNever) {
            state.acquiredFence = picked;
            return {false, false};
        }
        if (picked) {
            if (!wait(picked, S::surface, answered)) {
                state.acquiredFence = NativeAdrenoSurfaceFenceMax(state.acquiredFence, picked);
                return {false, false};
            }
            if (checkSurfaceFence(job, gFlipTraceJob.swapID, picked, state.acquiredFence)) {
                state.acquiredFence = picked;
                state.fenceObservedUs = ticketNowUs();
                return {true, true};
            }
            if (state.acquiredFence == NativeAdrenoSurfaceFenceNever)
                return {false, false};
        }
        __atomic_fetch_add(&state.acquireFallbacks, 1, __ATOMIC_RELAXED);
    }
    const bool retired = wait(state.acquiredFence, S::global, answered);
    if (retired && surfaceDiscarded(job)) {
        state.acquiredFence = NativeAdrenoSurfaceFenceNever;
        return {false, false};
    }
    if (retired)
        state.fenceObservedUs = ticketNowUs();
    return {retired || (!answered && !job.surfaceAcquire), retired && answered};
}

bool NativeGopDisplay::readDirectFence(pianodisplay::Fence &fence)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    return gpu && gpu->callPlatformFunction("native-adreno-display-fence", false, &fence,
                                            nullptr, nullptr, nullptr) == kIOReturnSuccess;
}

bool NativeGopDisplay::readGpuFenceSequence(uint64_t *issued, uint64_t *retired)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    return gpu && gpu->callPlatformFunction("native-adreno-fence-sequence", false, issued, retired,
                                            nullptr, nullptr) == kIOReturnSuccess;
}

// Keep the desktop's original fence and hang guard. Wake for the cursor
// one millisecond before vblank (msm_atomic.c), updating its own target
// across refresh changes. Do not spend another frame if already preempted.
uint64_t NativeGopDisplay::cursorWaitSlice(uint64_t &deadline)
{
    const auto &frame = fSwapTimeline->current;
    if (fExternal || !fCursorPlaneShown || !fPanel.flipped || frame.kind != Job::kFull ||
        frame.ordered || frame.refresh || frame.video || !frame.overlay)
        return UINT64_MAX;
    const uint64_t margin = refreshAbsoluteTime(1000000);
    uint64_t now = mach_absolute_time();
    if (deadline && now >= deadline) {
        if (now - deadline < margin) showWaitingCursor();
        now = mach_absolute_time();
        deadline = 0;
    }
    if (!deadline) {
        const uint64_t period = refreshAbsoluteTime(goprefresh::periodNs(__atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED)));
        deadline = goprefresh::fenceDeadlineAbs(now + margin, __atomic_load_n(&fTimedVblankStamp, __ATOMIC_ACQUIRE), period, margin);
    }
    uint64_t ns = 0;
    if (deadline > now) absolutetime_to_nanoseconds(deadline - now, &ns);
    return ns ? ns : 1;
}

// A row of the copy thread's own bands is written, or it waits for the others'. Those rows are in memory: the frame before is whole on
// the panel, and so is the one in the boot framebuffer, which is not touched before the pointer has its place in them, too.
void __attribute__((noinline)) NativeGopDisplay::pollComposeCursor()
{
    auto &pointer = fSwapTimeline->composeCursor;
    const uint64_t before = mach_absolute_time();
    const bool more = cursorWaitSlice(pointer.at) != UINT64_MAX;
    const uint64_t ticks = mach_absolute_time() - before;
    pointer.looked(more, ticks, refreshAbsoluteTime(8000000));
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    __atomic_fetch_add(&pointer.us, ns / 1000, __ATOMIC_RELAXED);
    if (ns / 1000 > pointer.maxUs)
        __atomic_store_n(&pointer.maxUs, ns / 1000, __ATOMIC_RELAXED);
}

// The composed rows, not published yet, have the pointer where it was when they were drawn, and are to take the place of the plane it
// moved on meanwhile: its old and new rectangles again, in the same rows, for where it is now. unsupported: the desktop changed since,
// and the rows are no longer the frame's. aborted: no memory or no pixels for now, as for the rows themselves.
gopdirect::ShadowResult __attribute__((noinline)) NativeGopDisplay::redrawMovedCursor(const Job &job, IOSurface *base, IOSurface *cursor,
                                                                                      gopcompose::Overlay &overlay, Rect &onPanel)
{
    using gopdirect::ShadowResult;
    auto &shadow = fSwapTimeline->shadow;
    if (job.x1 == shadow.x1 && job.y1 == shadow.y1 && job.cursor == shadow.cursor)
        return ShadowResult::complete;
    shadow.x1 = job.x1;
    shadow.y1 = job.y1;
    shadow.cursor = job.cursor;   // the glyph and its revision are those the rows were composed with
    if (!overlayOf(cursor, job.x1, job.y1, &overlay, job.cursor))
        return ShadowResult::unsupported;
    auto &plan = fSwapTimeline->glyph;
    plan = {};
    gopcompose::addRect(plan, onPanel);
    onPanel = gopcompose::overlayOnPanel(overlay, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    gopcompose::addRect(plan, onPanel);
    __atomic_fetch_add(&fSwapTimeline->composeCursor.redrawn, 1, __ATOMIC_RELAXED);
    if (!plan.count)
        return ShadowResult::complete;
    bool complete = false;
    if (compose(plan, shadow, base, cursor, overlay, onPanel, &complete, nullptr, false, nullptr, false, true))
        return ShadowResult::aborted;
    return complete ? ShadowResult::complete : ShadowResult::unsupported;
}

void NativeGopDisplay::showWaitingCursor()
{
    auto &state = *fSwapTimeline;
    auto &move = state.moving;
    // A composition is one write for a shot from its first row to its end, and its frame keeps its own latch time.
    const bool composing = state.composeCursor.active;
    const uint64_t frameLatch = fRelbufInfoLatch;
    IOLockLock(fCopyLock);
    bool take = !fCopyStop && !fDirectBarrier && !state.draining && fPanelPower.canPresent() &&
        state.cursorHoldImage.surface && gopcompose::waitingCursor(fSlot, state.current, move);
    if (take && !state.composeCursor.allows(move, state.current)) {
        move = {};
        take = false;
    }
    if (take) {
        retainJob(move);
        if (fShotEnabled && !composing) fCapture.beginWrite();
    }
    IOLockUnlock(fCopyLock);
    if (!take) return;

    auto *glyph = static_cast<IOSurface *>(const_cast<void *>(move.overlay));
    // A move reuses the installed DMA4 mapping. A replacement image needs
    // its own completed writer, independently of the waiting desktop.
    bool ready = move.cursorPositionOnly;
    if (!ready) {
        NativeAdrenoSurfaceFenceReply reply{};
        ready = querySurfaceFence(glyph, reply) == NativeAdrenoSurfaceFenceAnswerReply &&
                reply.matched && reply.target && NativeAdrenoSurfaceFenceRetired(reply.target, reply.retired);
    }
    bool flipped = false, signal = false;
    gopcompose::Overlay overlay;
    if (ready && (!fDirectNeedsShadow || directLeaseCurrent()) && overlayOf(glyph, move.x1, move.y1, &overlay, move.cursor)) {
        const auto bounds = gopcompose::overlayOnPanel(overlay, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
        const auto saved = gFlipTraceJob;
        traceBegin(move.serial);
        fRelbufInfoLatch = 0;
        if (!bounds.empty() && runCursorJob(move, nullptr, glyph, overlay, bounds, true, flipped, fDirectNeedsShadow)) {
            fCursorX = overlay.x;
            fCursorY = overlay.y;
            IOLockLock(fCopyLock);
            const bool fromSlot = gopcompose::acceptCursor(fSlot, fBusy, state.current, move, state.removedMove);
            auto &work = state.accounting.work;
            if (fromSlot) {
                work.done.cursor += work.waiting.cursor;
                work.waiting.cursor = false;
            }
            work.endCursor(false, true);
            signal = state.flight.finishCursor(move.serial, {true, 0, fRelbufInfoLatch,
                __atomic_load_n(&gFlipTrace->lastSwapEntry, __ATOMIC_ACQUIRE)});
            IOLockUnlock(fCopyLock);
            releaseJob(state.removedMove);
            state.removedMove = {};
            if (composing) __atomic_fetch_add(&state.composeCursor.moves, 1, __ATOMIC_RELAXED);
        }
        gFlipTraceJob = saved;
    }
    if (composing)
        fRelbufInfoLatch = frameLatch;
    else if (fShotEnabled) {
        IOLockLock(fCopyLock);
        fCapture.finishWrite();
        IOLockUnlock(fCopyLock);
    }
    releaseJob(move);
    move = {};
    if (signal && fJobDone) fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

// The copy thread waits for retirement for at most fGpuFenceWaitMs. True when the GPU
// retired it; *answered false when the GPU does not answer (no fence to go by: the job is drawn as without fences).
// Retired is the fence with every one before it on all rings, for a picture whose older writers nobody can name; exact only compares all
// 64 bits. alone is the job of that sequence and no other: for a caller that asks about the rest itself (waitDirectLease).
bool NativeGopDisplay::waitGpuFence(uint64_t sequence, bool *answered, uint64_t acquireStarted, bool exact, uint64_t limitNs, bool alone)
{
    *answered = false;
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (!gpu)
        return false;
    const uint64_t start = mach_absolute_time();
    const uint32_t mode = __atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE);
    const bool deadline = mode == gopfence::Deadline;
    const uint64_t budget = limitNs ? limitNs : fGpuFenceWaitMs * 1000000ull;
    using pianodisplay::FenceWake;
    FenceWake wake = FenceWake::Ready;
    bool watch = !fExternal;
    bool sharedEvent = fGpuFenceEventSymbol != nullptr;
    FencePollTiming sample;
    const auto elapsed = [acquireStarted] {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - acquireStarted, &ns);
        return ns;
    };
    // The hardware's 32-bit event is a wake hint. Only the sampled sequence authorizes a latch.
    uint32_t fence = uint32_t(sequence);
    const auto observe = [&](bool *retired) {
        if (alone)
            return gpu->callPlatformFunction("native-adreno-job-over", false, &sequence, retired, nullptr, nullptr) == kIOReturnSuccess;
        if (exact) {
            uint64_t issued = 0, done = 0;
            const bool ok = readGpuFenceSequence(&issued, &done);
            *retired = done >= sequence;
            return ok;
        }
        uint32_t submitted = 0, done = 0;
        const bool ok = gpu->callPlatformFunction(fGpuFenceSymbol, false, &submitted, &done, nullptr, nullptr) == kIOReturnSuccess;
        *retired = static_cast<int32_t>(done - fence) >= 0;
        return ok;
    };
    uint64_t cursorDeadline = 0;
    const auto sleepPoll = [&](uint32_t delayNs) {
        const uint64_t cursorNs = cursorWaitSlice(cursorDeadline);
        const uint64_t before = elapsed();
        if (before >= budget)
            return;
        const uint64_t remaining = cursorNs < budget - before ? cursorNs : budget - before;
        wake = FenceWake::Ready;
        const auto noteSleep = [&](uint64_t requested) {
            if (mode != gopfence::Unavailable) {
                const uint64_t slept = elapsed() - before;
                sample.sleeps++;
                sample.sleepNs += slept;
                sample.lateSleeps += slept > 2 * requested;
            }
        };
        if (watch) {
            // The provider rechecks after arming. If the IRQ was lost, one
            // safety deadline gets us back to polling the watermark.
            watch = false;
            uint64_t safety = remaining < gopfence::kWatchSafetyNs ? remaining : gopfence::kWatchSafetyNs;
            const IOReturn slept = gpu->callPlatformFunction("native-adreno-display-fence-watch", false, &fence, &safety, &wake, nullptr);
            if (slept == kIOReturnSuccess || slept == kIOReturnTimeout) {
                noteSleep(safety);
                if (slept == kIOReturnTimeout)
                    wake = FenceWake::Slice;
                if (wake == FenceWake::Event)
                    __atomic_fetch_add(&gGpuWatchWakes, 1, __ATOMIC_RELAXED);
                if (wake == FenceWake::Slice)
                    __atomic_fetch_add(&gGpuWatchTimeouts, 1, __ATOMIC_RELAXED);
                // The job is over. If the wait goes on it is for an older one on another ring, and the event has no more to say.
                if (wake == FenceWake::Slice || slept == kIOReturnSuccess)
                    sharedEvent = false;
                return;
            }
        }
        if (sharedEvent) {
            uint64_t slice = remaining < gopfence::kPollNs ? remaining : gopfence::kPollNs;
            const IOReturn slept = gpu->callPlatformFunction(fGpuFenceEventSymbol, false, &fence, &slice, &wake, nullptr);
            if (slept == kIOReturnSuccess || slept == kIOReturnTimeout) {
                noteSleep(slice);
                if (slept == kIOReturnTimeout)
                    wake = FenceWake::Slice;
                if (!fExternal && wake == FenceWake::Slice)
                    __atomic_fetch_add(&gGpuFencePollTicks, 1, __ATOMIC_RELAXED);
                sharedEvent = slept == kIOReturnTimeout;
                return;
            }
            sharedEvent = false;
        }
        if (deadline || cursorNs < delayNs) {
            // The interval uses a 1 ns scale. Only the display worker waits on this channel.
            if (assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&fGpuFencePollMode), THREAD_UNINT,
                    TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY,
                    remaining < delayNs ? uint32_t(remaining) : delayNs, 0, 1) == THREAD_WAITING)
                thread_block(THREAD_CONTINUE_NULL);
        } else {
            IOSleep(1);
        }
        wake = FenceWake::Slice;
        noteSleep(gopfence::kPollNs);
        if (!fExternal)
            __atomic_fetch_add(&gGpuFencePollTicks, 1, __ATOMIC_RELAXED);
    };
    const auto result = gopfence::wait(budget, deadline, observe, elapsed, sleepPoll);
    uint64_t waited = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &waited);
    if (result.retired) {
        if (wake == FenceWake::Event)
            fGpuEventWakes++;
        else if (wake == FenceWake::Slice)
            fGpuSliceWakes++;
    }
    if (mode != gopfence::Unavailable) {
        IOLockLock(fCopyLock);
        auto &sum = fFencePollTiming[deadline ? 1 : 0];
        sum.waits++;
        sum.sleeps += sample.sleeps;
        sum.sleepNs += sample.sleepNs;
        sum.lateSleeps += sample.lateSleeps;
        IOLockUnlock(fCopyLock);
    }
    *answered = result.answered;
    if (result.timedOut && !limitNs)   // the hang guard's
        fGpuTimeouts++;
    fGpuWaits++;
    fGpuWaitNs += waited;
    if (waited > fGpuWaitMaxNs)
        fGpuWaitMaxNs = waited;
    return result.retired;
}

bool NativeGopDisplay::readGpuFences(uint32_t *submitted, uint32_t *retired)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    return gpu && gpu->callPlatformFunction(fGpuFenceSymbol, false, submitted, retired, nullptr, nullptr) == kIOReturnSuccess;
}

bool NativeGopDisplay::panelFenceReady()
{
    if (!fNeedFenced)
        return true;
    auto &state = *fSwapTimeline;
    uint64_t issued = 0, retired = 0;
    const bool ready = state.needFenceExact
        ? (readGpuFenceSequence(&issued, &retired) ? retired >= state.needFence : !state.needStrictFence)
        : gpuRetired(uint32_t(fSwapTimeline->needFence), state.needStrictFence);
    if (ready)
        state.needStrictFence = false;
    return ready;
}

// Whether the GPU retired fence (true when it does not answer). This never waits.
bool NativeGopDisplay::gpuRetired(uint32_t fence, bool requireAnswer)
{
    uint32_t submitted = 0, retired = 0;
    return readGpuFences(&submitted, &retired) ? static_cast<int32_t>(retired - fence) >= 0 : !requireAnswer;
}

void NativeGopDisplay::copyThreadMain(void *owner, wait_result_t)
{
    static_cast<NativeGopDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

gopfence::WorkerAcquire __attribute__((noinline)) NativeGopDisplay::acquireWorkerFence(const Job &job, gopfence::Route route)
{
    gopfence::WorkerAcquire result;
    result.deferred = route == gopfence::Route::tryLease;
    const uint64_t acquireStarted = mach_absolute_time();
    if (result.deferred) {
        // A lease can run now only if its original producer is already covered.
        auto &state = *fSwapTimeline;
        state.fenceObservedUs = 0;
        state.acquireSource = gopfence::Source::global;
        state.acquiredFence = job.fenceSequence ? job.fenceSequence : job.fence;
    } else {
        result.fence = waitJobFence(job, route == gopfence::Route::ordinary, acquireStarted);
    }
    if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline())
        return result;

    IOLockLock(fCopyLock);
    result.recoverNative = !job.onlyCursorPosition() && fNativeRecovery == NativeRecovery::pending;
    IOLockUnlock(fCopyLock);

    if (route != gopfence::Route::global && result.recoverNative) {
        // A shadow handoff needs the PROGRAM producer and shares the original guard.
        result.fence = waitJobFence(job, false, acquireStarted);
        result.deferred = false;
    }
    return result;
}

// The copy thread: takes the waiting job (busy with it under the lock, so a swap that takes its surfaces off the screen waits), waits
// for its GPU fence, draws it, and when a swap waits for it tells the work loop.
void NativeGopDisplay::copyLoop()
{
    auto &accounting = fSwapTimeline->accounting.work;
    auto &retryJob = fSwapTimeline->retry;
    retryJob = {};
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE)) {
            if (retryJob.serial) {
                accounting.discardDrawing();
                gopcompose::finishJob(fBusy, &fDoneSerial, 0);
                IOLockUnlock(fCopyLock);
                releaseJob(retryJob);
                retryJob = {};
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (!presentationOnline()) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (fDirectBarrier) {
            if (fDirectBarrierDone) {
                IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
                continue;
            }
            const bool dark = fDirectBarrierDark;
            if (fShotEnabled)
                fCapture.beginWrite();
            IOLockUnlock(fCopyLock);
            // The panel keeps the frame itself, no copy of it: a copy needs the GPU client to decode the tiles in time, and when it
            // fails the panel is black until the next frame (with the copy, 7 of 13 changes were: tablet 1, 2026-12-31, W-457).
            // PianoDpu's window holds the surface until a later flush has replaced it. WindowServer draws its first frame into
            // another one, its second into this one: swap_submit holds it back until the first is shown (noteRateChange).
            const bool released = dark ? releasePanelSurface(false, true) : keepDirect();
            const bool ready = released || !fDirectNeedsShadow;   // the lease has to end, a late flip is PianoDpu's to settle
            if (ready)
                clearCursorPlane();   // the mode change hides it
            IOLockLock(fCopyLock);
            if (fShotEnabled)
                fCapture.finishWrite();
            fDirectBarrierOK = ready;
            fDirectBarrierDone = true;
            IOLockWakeup(fCopyLock, &fDirectBarrierDone, false);
            continue;
        }
        bool on;
        if (fPanelPower.begin(on)) {
            const uint32_t system = fPanelSystem, api = fPanelAPI;
            IOLockUnlock(fCopyLock);
            const bool scanout = (fDirectEnabled && !fDpuPanel) || setPanelPower(on, system, api);
            IOLockLock(fCopyLock);
            fPanelPower.finish(on && !fPanelNeedsWake, scanout);
            if (fPanelPower.wakeComplete || fPanelPower.offline) {
                IOLockUnlock(fCopyLock);
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            continue;
        }
        auto &job = fSwapTimeline->current;
        if (!retryJob.serial && fSlot.busy && fSwapTimeline->draining) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (!fPanelPower.canPresent() || (!retryJob.serial && !gopcompose::takeJob(fSlot, fBusy, &job))) {
            if (!fDirectLease) {
                IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
                continue;
            }
            // A writer, producer exit or reset may arrive without a swap.
            // PianoDpu then holds the frame on the panel by itself.
            uint64_t deadline;
            clock_interval_to_deadline(16, kMillisecondScale, &deadline);
            if (IOLockSleepDeadline(fCopyLock, &fSlot, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                !fCopyStop && !fDirectBarrier) {
                IOLockUnlock(fCopyLock);
                const bool current = directLeaseCurrent();
                IOLockLock(fCopyLock);
                if (!current && !fCopyStop && !fDirectBarrier) {
                    if (fShotEnabled)
                        fCapture.beginWrite();
                    IOLockUnlock(fCopyLock);
                    keepDirect();
                    IOLockLock(fCopyLock);
                    if (fShotEnabled)
                        fCapture.finishWrite();
                }
            }
            continue;
        }
        const bool newFrame = !retryJob.serial && job.kind == Job::kFull && !job.refresh;
        if (retryJob.serial) {
            job = retryJob;
            retryJob = {};
        } else {
            accounting.begin();
        }
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fCopyRequestTime, &waited);
        // Boot cover examines the base itself before trying a lease. The
        // same surface acquire covers that read when there is no live shadow.
        const auto fenceRoute = gopfence::route(job.surfaceAcquire, fDirectEnabled && !fSwapTimeline->bootCover.enabled,
            fNativeRecovery == NativeRecovery::pending || fScaledPixels || fDirectNeedsShadow);
        IOLockUnlock(fCopyLock);
        if (newFrame)
            dropDecoded();   // the rows of a desktop frame that has a successor
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        traceBegin(job.serial);
        fSwapTimeline->shown.begin(job.serial, job.refresh);
        const auto acquire = acquireWorkerFence(job, fenceRoute);
        if (!acquire.deferred)   // else a lease or its fallback has the answer
            traceFence(job, acquire.fence, fSwapTimeline->acquiredFence);
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline()) {
            retryJob = job;
            gFlipTraceJob = {};
            IOLockLock(fCopyLock);
            continue;
        }
        const bool recoverNative = acquire.recoverNative;
        bool flipped = false;
        IOLockLock(fCopyLock);
        if (fPanelNeedsFull) {
            fPanel.current = false;
            fPanel.sinceFull = {};
            fPanelNeedsFull = false;
        }
        if (fShotEnabled)
            fCapture.beginWrite();
        auto &drawAt = fSwapTimeline->drawAt;
        drawAt = fWakeFrameSync && job.kind == Job::kFull && job.base && !job.refresh ? mach_absolute_time() : 0;
        IOLockUnlock(fCopyLock);
        const bool retired = acquire.fence.retired, covered = acquire.fence.covered;
        bool settled = true;
        bool drawn = false;   // the job's picture is on the display; a refresh's is the one before
        bool retryCursor = false;
        fFrameInfoFlipTime = 0;
        if (fRelbufInfo)
            fRelbufInfoLatch = 0;
        if (job.onlyCursorPosition()) {
            retryCursor = !runCursorPosition(job);
            if (retryCursor)
                prepareCursorRetry(job);
        } else if (recoverNative) {
            settled = runNativeRecovery(job, retired);
            drawn = settled;
        } else if (job.video) {
            settled = runVideoJob(job, covered, drawn);
        } else if (fPhysical)
            flipped = runDpJob(job, retired, covered);
        else if (fDirectEnabled)
            settled = runDirectJob(job, retired, covered, flipped, &drawn, acquire.deferred);
        else {
            const bool finished = runJob(job, retired, covered, &flipped, &drawn);
            settled = finished || (!job.scaledWidth && !fScaledPixels && !fSwapTimeline->frameHeld);
        }
        // WindowServer's first frame is on the panel and the boot cover is over. From here every way back to the boot framebuffer,
        // PianoDpu's own reverts included, finds black or a later picture there, never the one of the start.
        if (flipped && fBootPixels && !fPhysical && !fExternal && !fSwapTimeline->bootCover.enabled) {
            clearScanout();
            fBootPixels = false;
        }
        fSwapTimeline->fenceObservedUs = 0;
        IOLockLock(fCopyLock);
        if (fShotEnabled)
            fCapture.finishWrite();
        if (fCopyStop) {
            retryJob = job;
            break;
        }
        if (recoverNative && settled)
            fNativeRecovery = NativeRecovery::complete;
        if (retryCursor || __atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline()) {
            retryJob = job;
            continue;
        }
        if (!settled) {
            if (recoverNative && fSlot.busy) {
                // The newer job can complete the shadow copy and covers the
                // outstanding serial once it finishes.
                accounting.discardDrawing();
                fBusy = {};
                IOLockUnlock(fCopyLock);
                releaseJob(job);
                gFlipTraceJob = gopcompose::fliptrace::JobInfo{};
                IOLockLock(fCopyLock);
                continue;
            }
            // Keep the job and its family serial for another attempt unless stopping.
            retryJob = job;
            if (fCopyStop)
                break;
            uint64_t retry;
            clock_interval_to_deadline(16, kMillisecondScale, &retry);
            if (!fDirectBarrier)
                IOLockSleepDeadline(fCopyLock, &fSlot, retry, THREAD_UNINT);
            continue;
        }
        const bool shown = drawn && (!job.refresh || recoverNative || job.video);
        // The panel-power worker can finish a draw before the work loop runs its power-on notification.
        if (drawAt && shown && ((fDpuPanel || fDirectEnabled) ? fPanelPower.canPresent()
                              : !__atomic_load_n(&fCursorDisplayOff, __ATOMIC_ACQUIRE))) {
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_store_n(&fWakeFrameAt, drawAt, __ATOMIC_RELEASE);
        }
        if (flipped)
            __atomic_fetch_add(&fSwapTimeline->acquireFlips[unsigned(fSwapTimeline->acquireSource)], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&fLastFlipped, flipped, __ATOMIC_RELEASE);
        uint64_t done = 0;
        const bool wakeSwap = gopcompose::finishJob(fBusy, &done, fWaitSerial);
        const bool signal = fPhysical ? wakeSwap : !fSwapTimeline->flight.empty();
        fDoneSerial = done;
        const bool observed = fPhysical ? flipped : (job.onlyCursorPosition() || shown);
        if (!fPhysical && signal)
            fSwapTimeline->flight.finish(done, {observed, flipped ? fFrameInfoFlipTime : 0,
                observed && fRelbufInfo ? fRelbufInfoLatch : 0, __atomic_load_n(&gFlipTrace->lastSwapEntry, __ATOMIC_ACQUIRE)});
        IOLockUnlock(fCopyLock);
        traceShown(fSwapTimeline->shown.settled(job.kind == Job::kFull, job.refresh, job.overlayChanged, drawn || flipped, flipped));
        releaseJob(job);
        gFlipTraceJob = gopcompose::fliptrace::JobInfo{};   // no job runs: a present outside one names no swap
        if ((signal || __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE)) && fJobDone)
            fJobDone->interruptOccurred(nullptr, nullptr, 0);
        IOLockLock(fCopyLock);
        accounting.finish(observed);
    }
    accounting.discardDrawing();
    accounting.discardWaiting();
    accounting.invalidateMove();
    IOLockUnlock(fCopyLock);
    clearCursorPlane();
    dropDecoded();
    if (fDirectEnabled) {
        releasePanelSurface(false, true);
        // PianoDpu still holds the wired backing if scanout is indeterminate.
        OSSafeReleaseNULL(fDirectSurface);
        OSSafeReleaseNULL(fDirectLease);
        if (fDirectShadowPixels) {
            IOFreeData(fDirectShadowPixels, fVideo.v_rowBytes * fVideo.v_height);
            fDirectShadowPixels = nullptr;
        }
    }
    releaseJob(retryJob);
    if (presentationOnline() && (fPanelNeedsWake || fPanelTouch))
        setPanelPower(true, 0, 0);
    OSSafeReleaseNULL(fPanelTouch);
    IOLockLock(fCopyLock);
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

// The kernel address of a surface's memory, mapped once for the next jobs. *cached: the mapping is cacheable.
const uint8_t *NativeGopDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory, bool *cached)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.map->getMemoryDescriptor() == memory) {
            entry.used = ++fSurfaceMapClock;
            *cached = (entry.map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface)
        dropSurfaceMap(*slot);
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): another holder
    // that prepared it read-only first (PianoDpu's window before 2026-11-15) makes XNU refuse a prepare that may write. The kept map
    // is completed with the direction prepare() took.
    const IODirection shared = memory->getDirection();
    const PianoPrepared how = pianoPrepareSurface(
        [memory, shared](bool readOnly) { return memory->prepare(readOnly ? kIODirectionOut : shared) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
        fMapFailures++;
        return nullptr;
    }
    const IODirection direction = how == pianoPrepareReadOnly ? kIODirectionOut : shared;
    if (how == pianoPrepareReadOnly && fReadOnlyPrepares++ < 4)
        GOPLOG("a %llux%llu surface's memory is prepared read-only by another holder: read through a read-only prepare (%llu so far)\n",
              ioSurfaceWidth(surface), ioSurfaceHeight(surface), fReadOnlyPrepares);
    auto *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    if (!map) {
        memory->complete(direction);
        fMapFailures++;
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, map, direction, ++fSurfaceMapClock};
    *cached = (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

// Before a cacheable read of memory others write (the GPU through the SMMU, not snooping the CPU's caches), every
// cache line of the range is cleaned and invalidated to the point of coherency by VA (DC CIVAC: a read-permission operation, so a
// read-only mapping takes it; this kernel is not built IO-coherent, so IOKit's incoherent-IO flush would be a set/way flush of the
// whole cache above its bulk size). Lines this alias never dirtied are only dropped; the next loads fetch what memory holds. It runs
// after the job's fence wait, over exactly the rows (or row spans) the job reads; one barrier after the last range.
static void invalidateForRead(const uint8_t *start, uint64_t length, bool barrier = true)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ull << ((ctr >> 16) & 15);   // DminLine: the smallest data cache line
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    if (barrier)
        __asm__ volatile("dsb sy" ::: "memory");
}

static gopbootcover::Picture bootPicture(const gopcompose::RowSource &source, bool cached)
{
    return gopbootcover::picture(source.width, source.height, [&](uint32_t y) {
        const auto *row = source.bytes + uint64_t(y) * source.rowBytes;
        if (cached)
            invalidateForRead(row, uint64_t(source.width) * 4);
        return row;
    });
}

// The DPU retains the settled scanout's map during this callback. Keep the
// image in the reserved GOP buffer, which the producer cannot reuse. PianoDpu
// maps the surface read-only and uncached (it has no cacheable alias since
// k27 0174's attribute generation): nothing to invalidate before the read.
int NativeGopDisplay::copyBootArtwork(void *context, const OSObject *surface, IOMemoryMap *map,
                                      uint64_t offset, uint32_t stride)
{
    auto *display = static_cast<NativeGopDisplay *>(context);
    if (!surface)
        return display->fCopyAnyPicture ? 0 : ENXIO;   // the boot framebuffer is on the panel already
    const auto *iosurface = reinterpret_cast<const IOSurface *>(surface);
    const uint32_t format = ioSurfacePixelFormat(iosurface);
    if (format != gopcompose::kFormatBGRA && format != gopcompose::kFormatBGRALossless)
        return ENOTSUP;
    const pianodpu::overlay::BaseSize size{uint32_t(ioSurfaceWidth(iosurface)), uint32_t(ioSurfaceHeight(iosurface))};
    if (size.width != display->fVideo.v_width || size.height != display->fVideo.v_height)
        return display->fCopyAnyPicture && pianodpu::overlay::validBaseSize(size) ? display->saveStretched(map, offset, stride, size)
                                                                                  : ENOTSUP;
    return display->saveBootArtwork(map, offset, stride);
}

// A scaled desktop leaves the panel (releasePanelSurface): its picture in the panel's own pixels.
int __attribute__((noinline)) NativeGopDisplay::saveStretched(IOMemoryMap *map, uint64_t offset, uint32_t stride,
                                                              pianodpu::overlay::BaseSize size)
{
    const uint32_t width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    const size_t rowBytes = size_t(size.width) * 4;
    if (!map || !map->getVirtualAddress() || !gopcompose::surfaceRowsFit(map->getLength(), offset, stride, rowBytes, size.height))
        return ENXIO;
    if (!ensureBuffers())
        return ENOMEM;
    const size_t bytes = gopscale::Stretch::bytes(size.width, width);
    auto *workspace = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!workspace)
        return ENOMEM;
    const gopcompose::RowSource source{reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + offset, stride, size.width,
                                       size.height, gopcompose::kFormatBGRA};
    if ((map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache)
        for (uint32_t y = 0; y < size.height; ++y)
            invalidateForRead(source.bytes + uint64_t(y) * stride, rowBytes);
    gopscale::Stretch stretch;
    stretch.init(workspace, source, width, height);
    for (uint32_t y = 0; y < height; ++y) {
        stretch.draw(fLine, y, 0, width, source, *fTables);
        memcpy(fScanout + uint64_t(y) * fVideo.v_rowBytes, fLine, size_t(width) * 4);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IOFreeData(workspace, bytes);
    return 0;
}

int NativeGopDisplay::saveBootArtwork(IOMemoryMap *map, uint64_t offset, uint32_t stride)
{
    const uint32_t width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    const size_t rowBytes = size_t(width) * 4;
    if (!map || !map->getVirtualAddress() || !gopcompose::surfaceRowsFit(map->getLength(), offset, stride, rowBytes, height))
        return ENXIO;
    const auto *pixels = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + offset;
    const bool cached = (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    if (!fCopyAnyPicture &&
        bootPicture({pixels, stride, width, height, gopcompose::kFormatBGRA}, cached) != gopbootcover::Picture::artwork)
        return ENOENT;
    for (uint32_t y = 0; y < height; ++y) {
        const auto *row = pixels + uint64_t(y) * stride;
        if (cached)
            invalidateForRead(row, rowBytes);
        memcpy(fScanout + uint64_t(y) * fVideo.v_rowBytes, row, rowBytes);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

// The GPU client's rows of the UBWC frame at image, a completed surface that belongs to the caller. Null: no client answered, or the
// frame was drawn again meanwhile. Tiles, flags and padding never reach a CPU reader.
static OSObject *decodeFrame(IOMemoryMap *scanout, IOSurface *surface, IOMemoryDescriptor *memory, uint32_t seed, uint32_t width,
                             uint32_t height, const NGPImage &image, NGPImage &rows)
{
    const auto current = [&] { return ioSurfaceMemory(surface) == memory && ioSurfaceUnlockSeed(surface) == seed; };
    if (!current())
        return nullptr;
    gopgpu::Product output{lookupProduct, nullptr, image};
    const gopgpu::Frame frame{reinterpret_cast<OSObject *>(surface), memory, 0, memory->getLength(), uint32_t(image.pitch),
                              width, height, NGP_DECODE_BGRA, &output};
    if (gopgpu::present(scanout, frame) != gopgpu::Result::gpu || !output.surface)
        return nullptr;
    rows = output.layout;
    const auto *decoded = ioSurfaceMemory(reinterpret_cast<IOSurface *>(output.surface));
    if (current() && decoded && decoded != memory && !rows.modifier &&
        gopcompose::surfaceRowsFit(decoded->getLength(), rows.offset, rows.pitch, uint64_t(width) * 4, height))
        return output.surface;
    output.surface->release();
    return nullptr;
}

// Runs fn(surface, map, layout) over the decoded rows of the scanout PianoDpu holds for this callback.
template <class Read>
static int readDecoded(IOMemoryMap *scanout, OSObject *object, OSObject *backing, const PianoDpuCompressed &c, Read read)
{
    auto *surface = reinterpret_cast<IOSurface *>(object);
    auto *memory = static_cast<IOMemoryDescriptor *>(backing);
    NGPImage rows;
    auto *decoded = decodeFrame(scanout, surface, memory, c.seed, c.width, c.height,
                                {pianodpu::flip::kQcomCompressed, c.offset, c.stride, c.bytes, c.metaOffset, c.metaStride, c.metaBytes},
                                rows);
    if (!decoded)
        return EBUSY;
    int error = EINVAL;
    auto *md = ioSurfaceMemory(reinterpret_cast<IOSurface *>(decoded));
    if (md->prepare(kIODirectionOut) == kIOReturnSuccess) {
        auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
        error = read(decoded, map, rows);
        if (ioSurfaceMemory(surface) != memory || ioSurfaceUnlockSeed(surface) != c.seed)
            error = EBUSY;
        OSSafeReleaseNULL(map);
        md->complete(kIODirectionOut);
    }
    decoded->release();
    return error;
}

int NativeGopDisplay::decodeBootArtwork(void *context, OSObject *surface, OSObject *memory, const PianoDpuCompressed &c)
{
    auto *display = static_cast<NativeGopDisplay *>(context);
    if (c.width != display->fVideo.v_width || c.height != display->fVideo.v_height)
        return ENOTSUP;
    return readDecoded(display->fScanoutMap, surface, memory, c, [&](OSObject *, IOMemoryMap *map, const NGPImage &rows) {
        return display->saveBootArtwork(map, rows.offset, uint32_t(rows.pitch));
    });
}

bool NativeGopDisplay::coverBootSwap(const Job &job, IOSurface *base, bool covered)
{
    using gopbootcover::Picture;
    auto &cover = fSwapTimeline->bootCover;
    const uint64_t now = ticketNowUs();
    const auto finish = [&] {
        if (cover.coveredUs)
            GOPLOG("boot picture cover ends at %llu us (held %llu us)\n", now, now - cover.coveredUs);
        cover.finish();
        fSwapTimeline->frameHeld = false;   // a picture that did not decode ends the cover; the panel can still show the frame
        return false;
    };
    if (job.video || job.gpuRepair || job.overlay || fCursorPlaneShown || !base || fScaledPixels ||
        job.scaledWidth || job.scaledHeight ||
        __atomic_load_n(&fSwapTimeline->bootCoverInterrupted, __ATOMIC_ACQUIRE))
        return finish();
    if (job.refresh && !cover.coveredUs)
        return false;
    if (!cover.withinWindow(now))
        return finish();
    if (job.refresh)
        return true; // the worker already examined the base of this retry

    gopcompose::RowSource source{};
    Mapped mapped{};
    if (!covered || !openSource(base, &source, &mapped, true) || source.format != gopcompose::kFormatBGRA ||
        source.width != fVideo.v_width || source.height != fVideo.v_height)
        return finish();
    switch (bootPicture(source, mapped.cached)) {
    case Picture::scene:
        return finish();
    case Picture::artwork:
        // Once WindowServer's logo has faded, keep its saved image through
        // any further boot artwork until the first scene or the deadline.
        if (cover.coveredUs && cover.sawArtwork)
            return true;
        cover.sawArtwork = true;
        if (cover.coveredUs)
            GOPLOG("boot picture cover ends at %llu us (boot artwork resumed)\n", now);
        cover.coveredUs = 0;
        return false;
    case Picture::dark:
        break;
    }
    if (cover.coveredUs)
        return true;

    bool saved = false;
    if (fPanel.flipped) {
        if (!findFlipService())
            return finish();
        PianoDpuScanoutRequest read{copyBootArtwork, this, ENXIO, decodeBootArtwork};
        const auto status = fDpu->callPlatformFunction(kPianoDpuScanoutFunction, false, &read, nullptr, nullptr, nullptr);
        if (!read.error && status != kIOReturnSuccess)
            return finish(); // the sample changed during the copy
        saved = !read.error;
    }
    if (!saved && bootPicture({fScanout, fVideo.v_rowBytes, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                              gopcompose::kFormatBGRA}, false) != Picture::artwork)
        return finish();
    if (fPanel.flipped && !dpuFlip(nullptr, &fSwapTimeline->fallbackFlip))
        return finish();

    cover.coveredUs = now;
    fPanel = {};
    // Let the swap complete without reporting a latch for its dark IOSurface.
    // The usual undrawn-frame retry also handles expiry if no new swap arrives.
    __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
    GOPLOG("boot picture cover at %llu us (%s artwork)\n", now, saved ? "last scanout" : "GOP");
    return true;
}

struct GopShotRead {
    NativeGopDisplay *display;
    struct sysctl_req *req;
    uint64_t epoch;
    uint8_t *chunk;
    size_t pixelBytes = 0;
    bool decoded = false;
};

int NativeGopDisplay::shotCheckLocked(uint64_t epoch) const
{
    const int state = fCapture.check(epoch, presentationOnline() && fPanelPower.canPresent(),
                                     __atomic_load_n(&fScaledPixels, __ATOMIC_ACQUIRE));
    return state ? state : fDirectBarrier ? EBUSY : 0;
}

// The DPU cookie, not the last swap, identifies the image. The decode runs
// outside both display locks. Never return raw flags, padding or stale pixels.
int NativeGopDisplay::shotDecode(void *context, OSObject *surface, OSObject *memory, const PianoDpuCompressed &c)
{
    auto *read = static_cast<GopShotRead *>(context);
    return readDecoded(read->display->fScanoutMap, surface, memory, c, [&](OSObject *decoded, IOMemoryMap *map, const NGPImage &rows) {
        read->decoded = true;
        return shotRead(context, decoded, map, rows.offset, uint32_t(rows.pitch));
    });
}

int NativeGopDisplay::shotRead(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride)
{
    auto *read = static_cast<GopShotRead *>(context);
    auto *display = read->display;
    uint32_t format = GOP_SHOT_BGRA8;
    if (surface) {
        if (!read->decoded) format = ioSurfacePixelFormat(reinterpret_cast<const IOSurface *>(surface));
        const auto *shown = reinterpret_cast<const IOSurface *>(surface);
        if ((format != GOP_SHOT_BGRA8 && format != GOP_SHOT_BGA) ||
            (!read->decoded && (ioSurfaceWidth(shown) != GOP_SHOT_WIDTH || ioSurfaceHeight(shown) != GOP_SHOT_HEIGHT)))
            return ENOTSUP;   // a scaled desktop has no picture of the shot's size, scanned out or packed (shotCheckLocked)
    } else {
        if (display->fVideo.v_width != GOP_SHOT_WIDTH || display->fVideo.v_height != GOP_SHOT_HEIGHT ||
            display->fVideo.v_rowBytes > UINT16_MAX)
            return ENXIO;
        map = display->fScanoutMap;   // stop() drains the OID before releasing this mapping
        stride = static_cast<uint32_t>(display->fVideo.v_rowBytes);
    }
    const uint64_t address = map ? map->getVirtualAddress() : 0;
    const int bounds = gop_shot_bounds(address != 0, map ? map->getLength() : 0, offset, stride);
    if (bounds)
        return bounds;
    const auto *bytes = reinterpret_cast<const uint8_t *>(address) + offset;
    const GopShotHeader header{GOP_SHOT_VERSION, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT, format,
                               surface ? GOP_SHOT_FLIP : GOP_SHOT_BOOT};
    int error = SYSCTL_OUT(read->req, &header, sizeof header);
    while (!error) {
        uint64_t at = 0;
        const size_t count = gop_shot_chunk(read->pixelBytes, stride, &at);
        if (!count)
            break;
        // A reader never waits for a presentation. The lock covers one
        // kernel copy so the worker can flip or write GOP between chunks.
        // User faults and copyout happen after unlocking.
        if (read->decoded && (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache)
            invalidateForRead(bytes + at, count);
        if (!IOLockTryLock(display->fCopyLock))
            return EBUSY;
        error = display->shotCheckLocked(read->epoch);
        if (!error)
            memcpy(read->chunk, bytes + at, count);   // neither PianoDpu's map nor the boot framebuffer's needs an invalidate
        IOLockUnlock(display->fCopyLock);
        if (!error) {
            error = SYSCTL_OUT(read->req, read->chunk, count);
            if (!error)
                read->pixelBytes += count;
        }
    }
    return error;
}

int NativeGopDisplay::shotSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    auto *display = static_cast<NativeGopDisplay *>(arg);
    const int access = gop_shot_access(display->fShotEnabled, kauth_cred_issuser(kauth_cred_get()), req->newptr != 0);
    if (access)
        return access;
    if (!req->oldptr)
        return SYSCTL_OUT(req, nullptr, GOP_SHOT_BYTES);
    if (req->oldlen < GOP_SHOT_BYTES)
        return ENOMEM;
    const auto nowUs = [] {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    };
    const bool diagnose = display->fShotDiagnostics;
    const uint64_t startUs = diagnose ? nowUs() : 0;
    uint64_t epoch = 0;
    PianoDpuScanoutDiagnostics dpuDiagnostics;
    size_t pixelBytes = 0;
    const auto busy = [&](gopshot::BusyReason reason, uint64_t endEpoch) {
        if (diagnose) {
            const uint64_t endUs = nowUs();
            const auto wide = [](uint64_t value) { return static_cast<unsigned long long>(value); };
            const auto &before = dpuDiagnostics.before;
            const auto &after = dpuDiagnostics.after;
            IOLog("NativeGopDisplay: gop-shot EBUSY reason=%s count=%llu start-us=%llu end-us=%llu epoch=%llu/%llu bytes=%zu "
                  "before=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu "
                  "after=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu\n",
                  gopshot::busyReasonName(reason), wide(display->fShotBusy.record(reason)), wide(startUs), wide(endUs),
                  wide(epoch), wide(endEpoch), pixelBytes,
                  unsigned(before.available), before.surface ? "surface" : "boot", before.base, before.stride, before.state,
                  wide(before.flips), wide(before.reshows), wide(before.toBoot),
                  unsigned(after.available), after.surface ? "surface" : "boot", after.base, after.stride, after.state,
                  wide(after.flips), wide(after.reshows), wide(after.toBoot));
        }
        return EBUSY;
    };
    if (!IOLockTryLock(display->fCopyLock))
        return busy(gopshot::BusyReason::copyLock, epoch);
    epoch = display->fCapture.epoch;
    const int ready = display->shotCheckLocked(epoch);
    const bool hold = !ready && display->fJobDone;
    if (hold)
        ++display->fSwapTimeline->flight.readers;
    IOLockUnlock(display->fCopyLock);
    if (ready)
        return ready == EBUSY ? busy(gopshot::BusyReason::oddEpoch, epoch) : ready;
    // Covers decode, every SYSCTL_OUT and every return path. The DPU
    // mapping pin and capture epoch still protect the bytes themselves.
    struct Reader {
        NativeGopDisplay *display;
        ~Reader()
        {
            if (!display) return;
            IOLockLock(display->fCopyLock);
            const bool last = !--display->fSwapTimeline->flight.readers;
            IOLockUnlock(display->fCopyLock);
            if (last)
                display->fJobDone->interruptOccurred(nullptr, nullptr, 0);
        }
    } reader{hold ? display : nullptr};
    auto *chunk = static_cast<uint8_t *>(IOMallocData(GOP_SHOT_CHUNK_BYTES));
    if (!chunk)
        return ENOMEM;
    GopShotRead read{display, req, epoch, chunk};
    PianoDpuScanoutRequest request{shotRead, &read, 0, shotDecode};
    OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    const IOReturn result = dpu ? dpu->callPlatformFunction(kPianoDpuScanoutFunction, false, &request,
                                                          diagnose ? &dpuDiagnostics : nullptr, nullptr, nullptr)
                                : kIOReturnNotFound;
    OSSafeReleaseNULL(dpu);
    if (result == kIOReturnNotFound)
        request.error = shotRead(&read, nullptr, nullptr, 0, 0);
    IOFreeData(chunk, GOP_SHOT_CHUNK_BYTES);
    pixelBytes = read.pixelBytes;
    if (result == kIOReturnBusy)
        return busy(gopshot::dpuBusyReason(dpuDiagnostics.busy), epoch);
    if (result != kIOReturnSuccess && result != kIOReturnNotFound)
        return ENXIO;
    if (request.error && request.error != EBUSY)
        return request.error;
    if (!IOLockTryLock(display->fCopyLock))
        return busy(gopshot::BusyReason::copyLock, epoch);
    const int stable = display->shotCheckLocked(epoch);
    const uint64_t endEpoch = display->fCapture.epoch;
    IOLockUnlock(display->fCopyLock);
    if (stable == ENXIO || stable == ENOTSUP)
        return stable;
    if (stable || request.error)
        return busy(gopshot::BusyReason::finalEpoch, endEpoch);
    return 0;
}

void NativeGopDisplay::registerShot()
{
    bzero(&fShotOid, sizeof fShotOid);
    fShotOid.oid_parent = &sysctl__machdep_children;
    fShotOid.oid_number = OID_AUTO;
    fShotOid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fShotOid.oid_arg1 = this;
    fShotOid.oid_name = "native_gop_display_shot";
    fShotOid.oid_handler = shotSysctl;
    fShotOid.oid_fmt = "S,GopShotHeader";
    fShotOid.oid_descr = "Root-only native panel scanout debugging";
    fShotOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fShotOid);
    fShotRegistered = true;
}

int NativeGopDisplay::directStats(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    auto *display = static_cast<NativeGopDisplay *>(arg);
    PianoTemporary<char[6912]> reportStorage;
    if(!reportStorage)return ENOMEM;
    auto &report=reportStorage.get();
    unsigned used = 0;
    const auto append = [&](const char *prefix, const char *name, const uint64_t *counter) {
        const uint64_t value = __atomic_load_n(counter, __ATOMIC_RELAXED);
        const int size = snprintf(report + used, sizeof report - used, "%s%s%s=%llu", used ? " " : "", prefix, name,
                                  static_cast<unsigned long long>(value));
        if (size > 0 && unsigned(size) < sizeof report - used)
            used += unsigned(size);
    };
    append("", "hits", &display->fDirectHits);
    append("", "fallbacks", &display->fDirectFallbacks);
    append("", "flip-withheld-uncovered", &gFlipWithheldUncovered);
    const char *const names[] = {
        "none", "disabled", "layers", "roles", "z-order", "detach", "geometry", "color", "format", "bounds",
        "missing-fence", "pending-fence", "visibility", "hardware", "in-flight", "serial", "cursor", "slot-move", "seed", "lease"
    };
    static_assert(sizeof names / sizeof names[0] == unsigned(gopdirect::Reason::count));
    for (unsigned i = 1; i < sizeof names / sizeof names[0]; ++i)
        append("", names[i], &display->fDirectRefused[i]);
    for (unsigned i = 1; i < kPianoDpuFlipResults; ++i)
        append("dpu-", pianoDpuFlipResultName(i), &display->fDirectDpuRefused[i]);
    const auto &leaseStats = display->fSwapTimeline->leaseStats;
    for (unsigned i = 1; i < unsigned(gopdirect::LeaseFailure::count); ++i)
        append("lease-", gopdirect::kLeaseFailureNames[i], &leaseStats.counter(i));
    const auto facts = leaseStats.last();
    for (unsigned i = 0; i < sizeof gopdirect::kLeaseBufferNames / sizeof gopdirect::kLeaseBufferNames[0]; ++i)
        append("lease-last-", gopdirect::kLeaseBufferNames[i], &facts.values[i]);
    const auto &waits = display->fSwapTimeline->leaseWaits;
    append("lease-", "waits", &waits.waits);
    append("lease-", "wait-granted", &waits.granted);
    append("lease-", "wait-given-up", &waits.givenUp);
    append("lease-", "wait-us", &waits.us);
    append("lease-", "wait-max-us", &waits.maxUs);
    append("lease-", "wait-job", &waits.jobs);
    append("lease-", "wait-job-overtook", &waits.overtook);
    append("lease-", "wait-expired", &waits.expired);
    const auto &pointer = display->fSwapTimeline->composeCursor;
    append("compose-", "cursor-moves", &pointer.moves);
    append("compose-", "cursor-us", &pointer.us);
    append("compose-", "cursor-max-us", &pointer.maxUs);
    append("compose-", "cursor-redrawn", &pointer.redrawn);
    return SYSCTL_OUT(req, report, used + 1);
}

void NativeGopDisplay::registerDirectStats()
{
    fDirectOid.oid_parent = &sysctl__machdep_children;
    fDirectOid.oid_number = OID_AUTO;
    fDirectOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fDirectOid.oid_arg1 = this;
    fDirectOid.oid_name = "piano_dpu_direct_scanout";
    fDirectOid.oid_handler = directStats;
    fDirectOid.oid_fmt = "A";
    fDirectOid.oid_descr = "NativeGopDisplay direct scanout outcomes";
    fDirectOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fDirectOid);
}

// The rows [y0, y1) and columns [x0, x1) of a source (its own coordinates, clipped to it) that a composition reads.
static void invalidateRows(const gopcompose::RowSource &source, int64_t x0, int64_t x1, int64_t y0, int64_t y1)
{
    x0 = gopcompose::max64(x0, 0);
    y0 = gopcompose::max64(y0, 0);
    x1 = gopcompose::min64(x1, source.width);
    y1 = gopcompose::min64(y1, source.height);
    if (x1 <= x0 || y1 <= y0)
        return;
    const unsigned pixelBytes = gopcompose::bytesPerPixel(source.format);
    if (x0 == 0 && uint64_t(x1) == source.width) {   // whole rows: one range
        invalidateForRead(source.bytes + uint64_t(y0) * source.rowBytes,
                          uint64_t(y1 - y0 - 1) * source.rowBytes + uint64_t(x1) * pixelBytes, false);
        return;
    }
    for (int64_t y = y0; y < y1; y++)
        invalidateForRead(source.bytes + uint64_t(y) * source.rowBytes + uint64_t(x0) * pixelBytes, uint64_t(x1 - x0) * pixelBytes, false);
}

void NativeGopDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fCopyStop = true;
    IOLockWakeup(fCopyLock, &fSlot, true);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    const bool left = fSlot.busy;
    const Job job = fSlot.job;
    fSlot = gopcompose::Slot();
    IOLockUnlock(fCopyLock);
    if (left)
        releaseJob(job);
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
}

// A kept map let go: its memory's prepare() completed (the map's descriptor is the one prepared), the map and the surface released.
void NativeGopDisplay::dropSurfaceMap(SurfaceMap &entry)
{
    if (IOMemoryDescriptor *memory = entry.map->getMemoryDescriptor())
        memory->complete(entry.direction);
    entry.map->release();
    reinterpret_cast<OSObject *>(entry.surface)->release();
    entry = {};
}

void NativeGopDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps)
        if (entry.surface)
            dropSurfaceMap(entry);
}

// The row buffers (the panel's width) and the conversion tables, once.
bool NativeGopDisplay::ensureBuffers()
{
    if (fLine)
        return true;
    fRowBytes = fVideo.v_width * 8;
    fRow = static_cast<uint8_t *>(IOMalloc(fRowBytes));
    fOverlayRow = static_cast<uint32_t *>(IOMalloc(fRowBytes / 2));
    fTables = static_cast<gopcompose::Tables *>(IOMalloc(sizeof(gopcompose::Tables)));
    uint32_t *line = static_cast<uint32_t *>(IOMalloc(fRowBytes / 2));
    if (!fRow || !fOverlayRow || !fTables || !line) {
        if (fRow)
            IOFree(fRow, fRowBytes);
        if (fOverlayRow)
            IOFree(fOverlayRow, fRowBytes / 2);
        if (fTables)
            IOFree(fTables, sizeof(gopcompose::Tables));
        if (line)
            IOFree(line, fRowBytes / 2);
        fRow = nullptr;
        fOverlayRow = nullptr;
        fTables = nullptr;
        GOPLOG("no memory for the row buffers\n");
        return false;
    }
    fTables->init();
    fLine = line;
    return true;
}

struct PackedRows {
    bool usable, tiles;   // tiles: UBWC, no rows here
    uint64_t offset, rowBytes;
};
// Out of line: a gopdirect::Surface in its caller's frame passes the kext's 384-byte limit.
static PackedRows __attribute__((noinline)) readPackedRows(IOSurface *surface, IOMemoryDescriptor *memory, uint32_t readFormat)
{
    const auto pixels = ioSurfacePackedRgb(surface, memory);
    return {readFormat == gopcompose::kFormatBGRA ? gopdirect::bgraReadFormat(pixels) != 0
                : pixels.layout == gopdirect::Layout::linear && pixels.bytesPerElement == gopcompose::bytesPerPixel(readFormat),
            pixels.ubwc.compressed(), pixels.offset, pixels.rowBytes};
}

// A surface opened for one job: mapped (kept for the next jobs), prepared, its rows checked against its memory. base: layer 0 ('BGRA',
// 'RGhA', or 'b3a8''s colour plane), else layer 1 ('BGRA'). Linear '&BGA' reads as 'BGRA' on either layer.
bool NativeGopDisplay::openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
{
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    uint64_t rowBytes = ioSurfaceBytesPerRow(surface), offset = ioSurfaceBaseOffset(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (base && format != fSurfaceFormat) {
        GOPLOG("surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, offset, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            GOPLOG(" plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    // '&BGA' (gopcompose::kFormatBGRALossless) is read as BGRA from its one plane, for a frame and for the cursor.
    const bool lossless = format == gopcompose::kFormatBGRALossless;
    const uint32_t readFormat = lossless ? gopcompose::kFormatBGRA : format;
    const uint64_t pixelBytes = gopcompose::bytesPerPixel(readFormat);
    bool usable = lossless || (base ? gopcompose::baseFormat(format) : format == gopcompose::kFormatBGRA);
    const uint32_t planes = ioSurfacePlaneCount(surface);
#if PIANO_GOP_IOSURFACE_LAYOUT
    constexpr bool layoutAvailable = true;
#else
    constexpr bool layoutAvailable = false;
#endif
    const bool packed = usable && (layoutAvailable || fDirectEnabled) && format != gopcompose::kFormatB3A8;
    if (packed) {
        const auto packedRows = readPackedRows(surface, memory, readFormat);
        if (base && packedRows.tiles)
            return openDecoded(surface, memory, source, mapped);
        usable = packedRows.usable;
        offset = packedRows.offset;
        rowBytes = packedRows.rowBytes;
    } else if (usable && (layoutAvailable || fDirectEnabled)) {
        usable = ioSurfaceLinear(surface, planes != 0) && (!fDirectEnabled || planes <= 2);
    }
    if (usable && !packed && (format == gopcompose::kFormatB3A8 || lossless)) {   // the colour plane ('b3a8': alpha is not shown)
        usable = planes && ioSurfacePlaneBytesPerElement(surface, 0) == 4 &&
                 (!fDirectEnabled || (ioSurfacePlaneWidth(surface, 0) == width && ioSurfacePlaneHeight(surface, 0) == height));
        if (usable) {
            offset = ioSurfacePlaneOffset(surface, 0);
            rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        }
    }
    if (!memory || !usable || !width || !height || width > 16384 || height > 16384 ||
        !gopcompose::surfaceRowsFit(memory->getLength(), offset, rowBytes, width * pixelBytes, height)) {
        static unsigned refused;
        if (refused++ < 8)
            GOPLOG("%s surface %llux%llu format %#x row %llu offset %llu (memory %llu bytes) is not read\n", base ? "a frame" : "a cursor",
                  width, height, format, rowBytes, offset, memory ? static_cast<uint64_t>(memory->getLength()) : 0ull);
        return false;
    }
    bool cached = false;
    const uint8_t *bytes = surfaceBytes(surface, memory, &cached);   // mapped and prepared once, kept for the next jobs
    if (!bytes) {
        GOPLOG("cannot map a %llux%llu surface\n", width, height);
        return false;
    }
    *source = {bytes + offset, rowBytes, static_cast<uint32_t>(width), static_cast<uint32_t>(height), readFormat};
    *mapped = {memory, cached};
    return true;
}

// The desktop's tiles as rows. A job may read them more than once (the glyph over a GPU copy, a retry), a decode is done once.
bool __attribute__((noinline)) NativeGopDisplay::openDecoded(IOSurface *surface, IOMemoryDescriptor *memory,
                                                                gopcompose::RowSource *source, Mapped *mapped)
{
    auto &d = fSwapTimeline->decoded;
    const uint32_t width = uint32_t(ioSurfaceWidth(surface)), height = uint32_t(ioSurfaceHeight(surface));
    const uint32_t seed = ioSurfaceUnlockSeed(surface);
    if (!d.rows || d.source != surface || d.memory != memory || d.seed != seed) {
        dropDecoded();
        const auto u = ioSurfacePackedRgb(surface, memory).ubwc;
        NGPImage rows;
        d.rows = decodeFrame(fScanoutMap, surface, memory, seed, width, height,
                             {pianodpu::flip::kQcomCompressed, u.offset, u.bytesPerRow, u.bytes, u.flagsOffset, u.flagsBytesPerRow,
                              u.flagsBytes}, rows);
        if (d.rows) {
            d.source = surface;
            d.memory = memory;
            d.seed = seed;
            d.offset = rows.offset;
            d.stride = rows.pitch;
        }
    }
    auto *rows = reinterpret_cast<IOSurface *>(d.rows);
    auto *rowMemory = rows ? ioSurfaceMemory(rows) : nullptr;
    bool cached = false;
    const uint8_t *bytes = rowMemory ? surfaceBytes(rows, rowMemory, &cached) : nullptr;
    if (!bytes) {
        fSwapTimeline->frameHeld = true;
        return false;
    }
    *source = {bytes + d.offset, d.stride, width, height, gopcompose::kFormatBGRA};
    *mapped = {rowMemory, cached};
    return true;
}

void NativeGopDisplay::dropDecoded()
{
    auto &d = fSwapTimeline->decoded;
    for (SurfaceMap &entry : fSurfaceMaps)
        if (d.rows && reinterpret_cast<OSObject *>(entry.surface) == d.rows)
            dropSurfaceMap(entry);
    OSSafeReleaseNULL(d.rows);
    d = {};
}

// False: the movie was written since its snapshot, and the frame is retried. A movie this path cannot read leaves videoBytes null:
// the desktop is composed without it, because no retry would change the answer and the desktop must not stop with it.
bool NativeGopDisplay::openVideo(const Job &job)
{
    auto &state = *fSwapTimeline;
    auto *surface = static_cast<IOSurface *>(const_cast<void *>(job.underlay.surface));
    if (!surface) return true;
    auto *memory = ioSurfaceMemory(surface);
    if (memory != job.underlay.memory || ioSurfaceUnlockSeed(surface) != job.underlay.seed) return false;
    const auto format = ioSurfacePixelFormat(surface);
    if (!memory || ioSurfacePlaneCount(surface) < 2 || (format != gopcompose::kFormat420v && format != gopcompose::kFormat420f))
        return true;
    const auto plane = [&](unsigned i) {
        return gopvideo::Plane{ioSurfacePlaneOffset(surface, i), ioSurfacePlaneBytesPerRow(surface, i),
                               ioSurfacePlaneWidth(surface, i), ioSurfacePlaneHeight(surface, i),
                               ioSurfacePlaneBytesPerElement(surface, i)};
    };
    auto &v = state.videoPixels;
    v = {plane(0), plane(1), ioSurfaceWidth(surface), ioSurfaceHeight(surface), memory->getLength(),
         ioSurfaceLinear(surface, 2), format == gopcompose::kFormat420f, false, job.underlay.source, job.underlay.destination};
    if (!v.valid()) return true;
    v.bt709 = gopdirect::videoMatrix(uint32_t(v.width), uint32_t(v.height)) == 0;
    bool cached = false;
    state.videoBytes = surfaceBytes(surface, memory, &cached);
    if (state.videoBytes && cached) {
        invalidateForRead(state.videoBytes + v.y.offset, (v.height - 1) * v.y.pitch + v.width, false);
        invalidateForRead(state.videoBytes + v.uv.offset, ((v.height - 1) / 2) * v.uv.pitch + ((v.width + 1) & ~1ull));
    }
    return true;
}

// Each worker owns its workspace and writes disjoint spans of the destination.
void NativeGopDisplay::composeBands(BandWorker &worker)
{
    const BandWork &work = *worker.work;
    const size_t lineBytes = work.lineBytes;
    auto *workspace = worker.workspace;
    auto *line = workspace ? reinterpret_cast<uint32_t *>(workspace) : fLine;
    auto *scratch = workspace ? workspace + lineBytes : fRow;
    auto *overlayScratch = workspace ? reinterpret_cast<uint32_t *>(workspace + 3 * lineBytes) : fOverlayRow;
    gopscale::Stretch stretch;
    if (work.stretched)
        stretch.init(workspace + 4 * lineBytes, *work.base, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    worker.aborted = !work.schedule.copyWorker(worker.index, [&](const Rect &rect) {
        uint64_t mark = mach_absolute_time();
        const int32_t right = static_cast<int32_t>(rect.right());
        for (int32_t y = rect.y; y < rect.bottom(); ++y) {
            if (work.job.refresh && __atomic_load_n(&fAbortSerial, __ATOMIC_ACQUIRE) == work.job.serial)
                return false;
            const uint32_t count = work.stretched ? 0 : gopcompose::readBaseSpan(line, scratch, y, rect.x, right, work.base);
            uint64_t now = mach_absolute_time(), ns = 0;
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.readNs += ns;
            mark = now;
            if (work.stretched)
                stretch.draw(line, uint32_t(y), uint32_t(rect.x), uint32_t(right), *work.base, *fTables);
            else
                gopcompose::convertBaseSpan(line, scratch, rect.x, right, count, work.base, *fTables);
            if (fSwapTimeline->videoBytes)
                fSwapTimeline->videoPixels.row(fSwapTimeline->videoBytes, line, y, rect.x, right, work.base != nullptr);
            if (work.cursor)
                gopscale::blendCursorRow(line, overlayScratch, y, rect.x, right, work.cursor, work.overlay, work.onPanel);
            now = mach_absolute_time();
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.convertNs += ns;
            mark = now;
            memcpy(work.destination + uint64_t(y) * work.stride + uint64_t(rect.x) * 4,
                   line + rect.x, static_cast<size_t>(rect.w) * 4);
            now = mach_absolute_time();
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.writeNs += ns;
            mark = now;
            if (worker.pointer && worker.pointer->due(now)) {
                pollComposeCursor();
                mark = mach_absolute_time();
            }
        }
        return true;
    });
    // Drain this CPU's scanout stores before joining or switching the DPU
    // back to the boot framebuffer. Staged shadow rows are ordinary RAM.
    if (work.writeCombined)
        __asm__ volatile("dsb sy" ::: "memory");
}

void NativeGopDisplay::copyBandThreadMain(void *arg, wait_result_t)
{
    auto &worker = *static_cast<BandWorker *>(arg);
    const BandWork &work = *worker.work;
    work.owner->composeBands(worker);
    IOFree(worker.workspace, work.workspaceBytes);
    IOLockLock(work.doneLock);
    if (--*work.pending == 0)
        IOLockWakeup(work.doneLock, work.pending, true);
    // The caller may release the job and this stack-backed work after unlock.
    IOLockUnlock(work.doneLock);
    thread_terminate(current_thread());
}

// A plan's rectangles into the boot framebuffer (the copy thread): per row, layer 0's part read in one run and converted (black where
// it has no pixel), layer 1's glyph blended over it, the row written at once (the framebuffer is write-combined). A plan for the whole
// panel is a frame: its time, statistics and thumbnail are the periodic line's; a cursor plan redraws the cursor's old and new
// rectangles only (the cursor line's time). Returns true if allocation fails or a refresh stops at a swap's request (fAbortSerial).
// deferPublish: the rows stay in fDirectShadowPixels, checked but not shown, and the caller publishes them.
bool NativeGopDisplay::compose(const gopcompose::Plan &plan, const Job &job, IOSurface *base, IOSurface *cursor,
                               const gopcompose::Overlay &o, const Rect &onPanel, bool *complete, const ScaledCopy *scaled,
                               bool recovering, bool *frameCopied, bool leasedShadow, bool deferPublish)
{
    if (complete)
        *complete = false;
    if (!fScanout || !plan.count)
        return false;
    if (!ensureBuffers())
        return true;
    const bool full = plan.full, refresh = job.refresh;
    const uint64_t began = mach_absolute_time();
    uint64_t mark = began;
    auto lap = [&](uint64_t &total) {
        const uint64_t now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        if (full)   // the cursor plans have their own time
            total += ns;
        mark = now;
    };
    const bool first = full && !refresh && base && !fCopies && fSurfaceFormat == 0;
    auto &baseRows = fSwapTimeline->baseRows, &cursorRows = fSwapTimeline->cursorRows;
    auto &baseMap = fSwapTimeline->baseMap, &cursorMap = fSwapTimeline->cursorMap;
    baseRows = cursorRows = {};
    baseMap = cursorMap = {};
    fSwapTimeline->frameHeld = false;
    const bool haveBase = base && openSource(base, &baseRows, &baseMap, true);
    if (fSwapTimeline->frameHeld)
        return true;   // black or the desktop's absence must not replace the frame on the panel
    const bool haveCursor = cursor && o.visible && !onPanel.empty() && openSource(cursor, &cursorRows, &cursorMap, false) &&
                            (!o.geometry.transformed() || gopscale::cursorFits(cursorRows, o.geometry));
    fSwapTimeline->videoBytes = nullptr;
    if (job.video && !openVideo(job)) return true;
    // Under a movie an unreadable layer is left out, as in the desktop's own composition: a retry would find it the same.
    if (complete && !job.video && ((base && !haveBase) || (cursor && !onPanel.empty() && !haveCursor)))
        return false;
    if (scaled && (!haveBase || baseRows.width != scaled->size.width || baseRows.height != scaled->size.height))
        return false;
    // The panel's own size is composed, and the desktop is of another.
    const bool stretched = !scaled && haveBase && job.scaledWidth == baseRows.width && job.scaledHeight == baseRows.height;
    const bool staged = deferPublish || job.video || (complete && (fDirectEnabled || (!scaled && !recovering)));
    if (staged && !scaled && !fDirectShadowPixels) {
        fDirectShadowPixels = static_cast<uint8_t *>(IOMallocData(fVideo.v_rowBytes * fVideo.v_height));
        if (!fDirectShadowPixels)
            return true;
    }
    const size_t stride = scaled ? scaled->stride : fVideo.v_rowBytes;
    const uint64_t width = scaled ? scaled->size.width : fVideo.v_width;
    const uint64_t height = scaled ? scaled->size.height : fVideo.v_height;
    uint8_t *target = scaled ? scaled->pixels : fScanout;
    if (scaled && staged && fScaledStageBytes < stride * height) {
        const size_t bytes = stride * height;
        auto *fresh = static_cast<uint8_t *>(IOMallocData(bytes));
        if (!fresh)
            return true;
        if (fScaledStage)
            IOFreeData(fScaledStage, fScaledStageBytes);
        fScaledStage = fresh;
        fScaledStageBytes = bytes;
    }
    uint8_t *destination = staged ? (scaled ? fScaledStage : fDirectShadowPixels) : target;
    lap(fPrepareNs);
    [this, &plan, &onPanel, &o, &mark](bool haveBase, bool haveCursor, bool stretched) __attribute__((noinline)) {
        const auto &baseMap = fSwapTimeline->baseMap, &cursorMap = fSwapTimeline->cursorMap;
        const auto &baseRows = fSwapTimeline->baseRows, &cursorRows = fSwapTimeline->cursorRows;
        if (baseMap.cached || cursorMap.cached) {
            for (unsigned i = 0; i < plan.count; i++) {
                const Rect &r = plan.rect[i];
                if (haveBase && baseMap.cached && stretched)
                    invalidateRows(baseRows, 0, baseRows.width, 0, baseRows.height);
                else if (haveBase && baseMap.cached)
                    invalidateRows(baseRows, r.x, r.right(), r.y, r.bottom());
                const Rect c = gopcompose::intersect(r, onPanel);
                if (haveCursor && cursorMap.cached && !c.empty()) {
                    const auto &src = o.geometry.source;
                    if (o.geometry.transformed())
                        invalidateRows(cursorRows, src.x, src.right(), src.y, src.bottom());
                    else
                        invalidateRows(cursorRows, int64_t(c.x) - o.x, c.right() - o.x, int64_t(c.y) - o.y, c.bottom() - o.y);
                }
            }
            __asm__ volatile("dsb sy" ::: "memory");
            mark = mach_absolute_time();
        }
    }(haveBase, haveCursor, stretched);
    // Each new frame's statistics, and the thumbnail when one is due: the first new frame, then once every fThumbPeriod s, on a new
    // frame or on the refresh swap_begin_gated asked for. Both come from every kSampleStep-th pixel of every kSampleStep-th row as
    // written to the panel (after conversion and the cursor), so they describe what the panel shows. The sampling time is counted as
    // conversion.
    auto &stats = fSwapTimeline->stats;
    stats = {};
    bool thumb = full && fThumbPeriod && (fThumbNext ? mach_absolute_time() >= fThumbNext : !refresh);
    if (thumb && !fThumbLuma) {
        fThumbLuma = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        fThumbCount = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        if (!fThumbLuma || !fThumbCount) {
            if (fThumbLuma)
                IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
            if (fThumbCount)
                IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
            fThumbLuma = fThumbCount = nullptr;
            fThumbPeriod = 0;
            GOPLOG("no memory for the thumbnail; thumbnails off\n");
            thumb = false;
        }
    }
    if (thumb) {
        bzero(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
        bzero(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    }
    const bool sample = full && (!refresh || thumb);
    bool aborted = false;
    const size_t workspaceBytes = size_t(width) * 16 + (stretched ? gopscale::Stretch::bytes(baseRows.width, uint32_t(width)) : 0);
    const bool ownWorkspace = stretched || size_t(width) * 8 > fRowBytes;
    auto *wideWorkspace = ownWorkspace ? static_cast<uint8_t *>(IOMalloc(workspaceBytes)) : nullptr;
    if (ownWorkspace && !wideWorkspace)
        return true;
    if (scaled && !staged)
        __atomic_store_n(&fScaledPixels, true, __ATOMIC_RELEASE);
    [this, &plan, &job, &o, &onPanel](bool haveBase, bool haveCursor, uint8_t *destination, size_t width,
                                      size_t stride, bool staged, bool stretched, uint8_t *wideWorkspace,
                                      size_t workspaceBytes) __attribute__((noinline)) {
        auto &schedule = fSwapTimeline->schedule;
        const auto &baseRows = fSwapTimeline->baseRows, &cursorRows = fSwapTimeline->cursorRows;
        gopcopy::scheduleInto(schedule, plan, __atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
        IOLock *bandLock = schedule.workers > 1 ? IOLockAlloc() : nullptr;
        uint32_t pending = 0;
        const BandWork work{this, schedule, haveBase ? &baseRows : nullptr, haveCursor ? &cursorRows : nullptr,
                            o, onPanel, job, destination, size_t(width) * 4, workspaceBytes, stride, !staged, stretched, bandLock, &pending};
        auto &workers = fSwapTimeline->workers;
        auto &pointer = fSwapTimeline->composeCursor;
        for (unsigned i = 0; i < schedule.workers; ++i)
            workers[i] = {.work = &work, .index = i};
        schedule.runWorkers([&](unsigned i) {
            if (!bandLock)
                return false;
            workers[i].workspace = static_cast<uint8_t *>(IOMalloc(workspaceBytes));
            if (!workers[i].workspace)
                return false;
            thread_t thread = nullptr;
            IOLockLock(bandLock);
            ++pending;
            const bool started = kernel_thread_start(copyBandThreadMain, &workers[i], &thread) == KERN_SUCCESS;
            if (!started)
                --pending;
            IOLockUnlock(bandLock);
            if (started) {
                thread_deallocate(thread);
            } else {
                IOFree(workers[i].workspace, workspaceBytes);
                workers[i].workspace = nullptr;
            }
            return started;
        }, [&](unsigned i) {
            workers[i].workspace = wideWorkspace;
            workers[i].pointer = pointer.active ? &pointer : nullptr;
            composeBands(workers[i]);
        }, [&] {
            if (bandLock) {
                IOLockLock(bandLock);
                while (pending) {
                    if (!pointer.active || pointer.at == pointer.kNever)
                        IOLockSleep(bandLock, &pending, THREAD_UNINT);
                    else if (!pointer.due(mach_absolute_time()))
                        IOLockSleepDeadline(bandLock, &pending, pointer.at, THREAD_UNINT);
                    else {
                        IOLockUnlock(bandLock);
                        pollComposeCursor();
                        IOLockLock(bandLock);
                    }
                }
                IOLockUnlock(bandLock);
                IOLockFree(bandLock);
            }
        });
        if (wideWorkspace)
            IOFree(wideWorkspace, workspaceBytes);
        pointer.active = false;   // what is written from here on can be the panel's
    }(haveBase, haveCursor, destination, width, stride, staged, stretched, wideWorkspace, workspaceBytes);
    const auto &schedule = fSwapTimeline->schedule;
    const auto &workers = fSwapTimeline->workers;
    for (unsigned i = 0; i < schedule.workers; ++i) {
        const auto &worker = workers[i];
        if (full) {
            fReadNs += worker.readNs;
            fConvertNs += worker.convertNs;
            fWriteNs += worker.writeNs;
        }
        aborted |= worker.aborted;
    }
    if (staged && !aborted) {
        // A source can go stale while its bands are being read. Keep the
        // prior shadow untouched until the staged pixels pass both checks.
        if (!gopdirect::publishShadow(deferPublish ? gopcompose::kNoRows : plan, target, destination, stride, [&] {
                if (fSwapTimeline->videoBytes) {
                    const auto *video = static_cast<const IOSurface *>(job.underlay.surface);
                    if (ioSurfaceMemory(video) != job.underlay.memory || ioSurfaceUnlockSeed(video) != job.underlay.seed)
                        return false;
                }
                if (leasedShadow ? !directLeaseCurrent() : fDirectEnabled && (!directSourcesCurrent(job) || (!job.video && !directProducerReady(job))))
                    return false;
                if (scaled)
                    __atomic_store_n(&fScaledPixels, true, __ATOMIC_RELEASE);
                return true;
            }))
            return false;
        if (scaled || recovering)
            __asm__ volatile("dsb sy" ::: "memory");
        lap(fWriteNs);
    }
    if (sample && !aborted) {
        // The workers have now written every row.  Read the completed panel rows so the
        // statistic describes exactly what the framebuffer contains, independent of the
        // row partition and without concurrent writes to fThumbLuma/fThumbCount.
        __asm__ volatile("dsb sy" ::: "memory");
        const uint8_t *rows = deferPublish ? destination : target;
        for (uint64_t y = 0; y < height; y += kSampleStep) {
            const uint32_t *row = reinterpret_cast<const uint32_t *>(rows + y * stride);
            sampleRow(row, nullptr, 4, y, width, height, stats, thumb);
        }
    }
    if (plan.damage && !refresh && !aborted && haveBase)   // a frame from its region: what it left out must still be on the panel
        auditDamage(plan, baseRows, baseMap.cached, onPanel);
    if (aborted)   // no statistics, no thumbnail (it is taken again)
        return true;
    if (frameCopied) *frameCopied = haveBase;
    if (complete)
        *complete = true;
    return copyStats(plan, began, width, height, haveBase, first, thumb, refresh);
}

bool NativeGopDisplay::copyStats(const gopcompose::Plan &plan, uint64_t began, uint64_t width, uint64_t height,
                                bool haveBase, bool first, bool thumb, bool refresh)
{
    const bool full = plan.full;
    const auto &baseRows = fSwapTimeline->baseRows;
    const auto &stats = fSwapTimeline->stats;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    if (plan.damage) {   // a frame (or its refresh) from its damage: the damage line's figures
        if (refresh) {
            fDamageRefreshes++;
            return false;
        }
        fDamageCopies++;
        fDamageNs += ns;
        if (ns > fDamageMaxNs)
            fDamageMaxNs = ns;
        fDamagePixels += uint64_t(gopcompose::planArea(plan));
        return false;
    }
    if (!full) {
        fCursorJobs++;
        fCursorNs += ns;
        if (ns > fCursorMaxNs)
            fCursorMaxNs = ns;
        return false;
    }
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    const uint32_t format = haveBase ? baseRows.format : 0;
    if (first && haveBase)
        GOPLOG("first copy %llux%llu format %#x into the framebuffer in %llu us\n", width, height, format, ns / 1000);
    if (thumb) {
        logThumbnail(stats, width, height, format, refresh);
        uint64_t period;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(fThumbPeriod) * 1000000000ULL, &period);
        fThumbNext = mach_absolute_time() + period;
        fThumbRequested = false;
        if (fThumbLimit && ++fThumbsTaken >= fThumbLimit) {
            fThumbPeriod = 0;
            GOPLOG("%u thumbnails taken, no more this boot (native-gop-display-thumbs)\n", fThumbsTaken);
        }
    }
    if (refresh)
        return false;
    [&]() __attribute__((noinline)) {
        const uint64_t samples = stats.samples ? stats.samples : 1;
        fLastLitPerMille = stats.lit * 1000 / samples;
        fLastMean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
        fLastCenter = stats.centre;
        if (!fFirstLitLogged && stats.samples && fLastLitPerMille >= 500) {   // the login window (or a desktop) reached the panel
            fFirstLitLogged = true;
            uint64_t nowNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            const uint64_t nowMs = nowNs / 1000000ull;
            GOPLOG("first lit frame: frame %llu, %llu.%llu%% non-black, mean #%06llx, at %llu ms (%llu ms after the first frame)\n", fFrames,
                  fLastLitPerMille / 10, fLastLitPerMille % 10, fLastMean, nowMs,
                  fFirstFrameMs && nowMs >= fFirstFrameMs ? nowMs - fFirstFrameMs : 0);
        }
        if (haveBase && format != gopcompose::kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
            GOPLOG("frame %llu: %llu of %llu sampled pixels non-black, %llu nonzero in the source, centre #%06x\n", fFrames,
                  stats.lit, stats.samples, stats.raw, stats.centre);
    }();
    return false;
}

// After a frame composed from its damage (the copy thread, its surface still prepared): kAuditPoints panel pixels outside the plan's
// rectangles and the cursor's old and new ones (GopCompose.h auditPoints) must show what the new frame has there, since its dirty
// region said nothing changed there. Each point's base pixel is read and converted as compose() does and compared with the boot
// framebuffer (a cacheable input mapping requires invalidating the pixel's line first). A difference
// sets fAuditFailedNow (runJob turns damage off).
void NativeGopDisplay::auditDamage(const gopcompose::Plan &plan, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow)
{
    Rect exclude[5];
    unsigned excluded = 0;
    for (unsigned i = 0; i < plan.count && i < 3; i++)
        exclude[excluded++] = plan.rect[i];
    exclude[excluded++] = fPanel.cursor;   // not committed yet: where the cursor was drawn before this job
    exclude[excluded++] = cursorNow;
    auto &points = fSwapTimeline->audit;
    gopcompose::auditPointsInto(points, fAuditState, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                                                                  exclude, excluded);
    unsigned bad = 0;
    for (unsigned i = 0; i < points.count; i++) {
        const int32_t x = points.x[i], y = points.y[i];
        if (cached && uint32_t(x) < base.width && uint32_t(y) < base.height)
            invalidateForRead(base.bytes + uint64_t(y) * base.rowBytes + uint64_t(x) * gopcompose::bytesPerPixel(base.format),
                              gopcompose::bytesPerPixel(base.format));
        const uint32_t count = gopcompose::readBaseSpan(fLine, fRow, y, x, x + 1, &base);
        gopcompose::convertBaseSpan(fLine, fRow, x, x + 1, count, &base, *fTables);
        const uint32_t wanted = fLine[x];
        const uint32_t shown = reinterpret_cast<const volatile uint32_t *>(fScanout + uint64_t(y) * fVideo.v_rowBytes)[x];
        if (shown != wanted && !bad++) {
            fAuditX = x;
            fAuditY = y;
            fAuditShown = shown;
            fAuditWanted = wanted;
        }
    }
    fAuditSamples += points.count;
    fAuditMismatches += bad;
    if (bad) {
        fAuditFailedNow = true;
        fAuditBad = bad;
        fAuditCount = points.count;
    }
}

// One sampled row (every kSampleStep-th pixel of LINE, 0xAARRGGBB as written to the panel) into STATS, and into the thumbnail's cells.
// SOURCE, when given, is the row before conversion (PIXELBYTES a pixel), for the count of nonzero source pixels; else LINE's own.
void NativeGopDisplay::sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width,
                                 uint64_t height, FrameStats &stats, bool thumb)
{
    const uint64_t centreY = height / 2 / kSampleStep * kSampleStep, centreX = width / 2 / kSampleStep * kSampleStep;
    const uint64_t cellRow = y * kThumbRows / height;
    for (uint64_t x = 0; x < width; x += kSampleStep) {
        const uint32_t pixel = line[x];
        const uint32_t red = pixel >> 16 & 255, green = pixel >> 8 & 255, blue = pixel & 255;
        stats.samples++;
        stats.red += red;
        stats.green += green;
        stats.blue += blue;
        const uint32_t brightest = red > green ? (red > blue ? red : blue) : (green > blue ? green : blue);
        stats.lit += brightest > 8;   // "non-black": any channel above 8 of 255
        if (source)
            stats.raw += pixelBytes == 8 ? *reinterpret_cast<const uint64_t *>(source + x * 8) != 0
                                         : *reinterpret_cast<const uint32_t *>(source + x * 4) != 0;
        else
            stats.raw += (pixel & 0xffffff) != 0;
        if (y == centreY && x == centreX)
            stats.centre = pixel & 0xffffff;
        if (thumb) {
            const uint64_t cell = cellRow * kThumbCols + x * kThumbCols / width;
            fThumbLuma[cell] += (54 * red + 183 * green + 19 * blue) >> 8;   // Rec. 709 luma weights, sum 256
            fThumbCount[cell]++;
        }
    }
}

// The thumbnail: a header with what the frame is, then kThumbRows lines of kThumbCols characters, each cell's mean luma (0..255) as
// one of " .:-=+*#%@" (dark to bright), as composed: the cursor is in it (since 2026-11-12).
void NativeGopDisplay::logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh)
{
    static const char kRamp[] = " .:-=+*#%@";
    const uint64_t samples = stats.samples ? stats.samples : 1, perMille = stats.lit * 1000 / samples;
    const uint64_t mean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    const char code[5] = {static_cast<char>(format >> 24), static_cast<char>(format >> 16), static_cast<char>(format >> 8),
                          static_cast<char>(format), 0};
    GOPLOG("thumb frame %llu%s: %llux%llu '%s', %llu.%llu%% non-black, mean #%06llx, centre #%06x, %ux%u cells of "
          "%llux%llu px, ramp \" .:-=+*#%%@\"\n", fFrames, refresh ? " (screen unchanged)" : "", width, height, code, perMille / 10,
          perMille % 10, mean, stats.centre, kThumbCols, kThumbRows, width / kThumbCols, height / kThumbRows);
    char text[kThumbCols + 1];
    for (unsigned row = 0; row < kThumbRows; row++) {
        for (unsigned column = 0; column < kThumbCols; column++) {
            const unsigned cell = row * kThumbCols + column;
            const uint32_t luma = fThumbCount[cell] ? fThumbLuma[cell] / fThumbCount[cell] : 0;
            text[column] = kRamp[luma * 10 / 256];
        }
        text[kThumbCols] = 0;
        GOPLOG("thumb %02u |%s|\n", row, text);
    }
}

static bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

static bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

static bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

static OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

// IOAVTiming describes the full uncompressed raster. DpuModes.h describes each compressed DSI link.
static bool appendTiming(OSArray *timings, OSArray *colors, uint32_t id, uint32_t width, uint32_t height, unsigned hz,
                         const pianodpu::Mode *mode, const pianodp::DpExternalTiming *dp = nullptr)
{
    const uint32_t hsync = mode ? pianodpu::kHsync : 32, hbp = mode ? pianodpu::kHbp : 80, hfp = mode ? mode->hfp : 48;
    const uint32_t vsync = mode ? pianodpu::kVsync : 6, vbp = mode ? pianodpu::kVbp : 14, vfp = mode ? mode->vfp : 3;
    const uint32_t htotal = width + hsync + hbp + hfp, vtotal = height + vsync + vbp + vfp;
    uint8_t data[80] = {};
    at<uint32_t>(data, 4) = htotal;
    at<uint32_t>(data, 8) = width;
    at<uint32_t>(data, 12) = hsync;
    at<uint32_t>(data, 16) = hbp;
    at<uint32_t>(data, 20) = hfp;
    at<uint32_t>(data, 28) = 1;
    at<uint32_t>(data, 36) = vtotal;
    at<uint32_t>(data, 40) = height;
    at<uint32_t>(data, 44) = vsync;
    at<uint32_t>(data, 48) = vbp;
    at<uint32_t>(data, 52) = vfp;
    at<uint32_t>(data, 56) = hz << 16;
    at<uint32_t>(data, 68) = htotal * vtotal * hz;
    if (dp) {
        at<uint32_t>(data, 4) = dp->horizontal.total;
        at<uint32_t>(data, 12) = dp->horizontal.syncWidth;
        at<uint32_t>(data, 16) = dp->horizontal.backPorch;
        at<uint32_t>(data, 20) = dp->horizontal.frontPorch;
        at<uint32_t>(data, 36) = dp->vertical.total;
        at<uint32_t>(data, 44) = dp->vertical.syncWidth;
        at<uint32_t>(data, 48) = dp->vertical.backPorch;
        at<uint32_t>(data, 52) = dp->vertical.frontPorch;
        at<uint32_t>(data, 56) = dp->refresh16_16;
        at<uint32_t>(data, 68) = dp->pixelHz;
    }
    OSObject *timing = ioavTimingWithData(data, 2, 4);
    if (!timing)
        return false;
    at<uint64_t>(timing, kElementID) = id;
    at<uint32_t>(timing, kElementScore) = gopmodes::kTimingID;
    ioavTimingSetColorElements(timing, colors);
    const bool ok = timings->setObject(timing);
    timing->release();
    return ok;
}

IOReturn NativeGopDisplay::setPianoDpuMode(unsigned hz, unsigned &verifiedHz, pianodpu::modes::ModeCall *call)
{
    IOService *dpu = dpuService(true);
    if (!dpu)
        return kIOReturnNotReady;
    void *rate = reinterpret_cast<void *>(uintptr_t(hz));
    if (fDpuModeSymbol)
        return dpu->callPlatformFunction(fDpuModeSymbol, false, rate, &verifiedHz, call, nullptr);
    return dpu->callPlatformFunction("PianoDpuMode", false, rate, &verifiedHz, call, nullptr);
}

static uint64_t refreshAbsoluteTime(uint64_t ns)
{
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime(ns, &ticks);
    return ticks;
}

bool NativeGopDisplay::prepareRefreshPair()
{
    static const char *const keys[goprefresh::kWords] = {
        "displayMinRefreshInterval", "displayMinRefreshIntervalMachTime",
        "displayMaxRefreshInterval", "displayMaxRefreshIntervalMachTime",
        "displayRefreshStep", "displayRefreshStepMachTime",
    };
    if (hardwarePair() || fNativeModes) {
        fDpuModeSymbol = OSSymbol::withCString("PianoDpuMode");
        fDpuQuarantineSymbol = OSSymbol::withCString(pianodpu::modes::kModeQuarantine);
        if (!fDpuModeSymbol || !fDpuQuarantineSymbol)
            return false;
    }
    fModeIDKey = OSSymbol::withCString("DPTimingModeId");
    fModeRefreshKey = OSSymbol::withCString("IOMFBDisplayRefresh");
    const unsigned count = gopmodes::count(true, fNativeModes);
    fModeIDs = OSArray::withCapacity(count);
    fModeRefresh = OSArray::withCapacity(count);
    if (!fModeIDKey || !fModeRefreshKey || !fModeIDs || !fModeRefresh)
        return false;

    for (unsigned i = 0; i < count; ++i) {
        const auto timing = gopmodes::kTimings[i];
        auto *id = OSNumber::withNumber(timing.id, 32);
        auto *refresh = OSDictionary::withCapacity(goprefresh::kWords);
        uint64_t words[goprefresh::kWords];
        bool ready = id && refresh && goprefresh::fixedAttributes(timing.hz, refreshAbsoluteTime, words) && words[goprefresh::kMinAbs];
        for (unsigned j = 0; ready && j < goprefresh::kWords; ++j)
            ready = appendNumber(refresh, keys[j], words[j], 64);
        if (ready) {
            refresh->setOptions(OSCollection::kImmutable, OSCollection::kImmutable);
            ready = fModeIDs->setObject(id) && fModeRefresh->setObject(refresh);
        }
        OSSafeReleaseNULL(id);
        OSSafeReleaseNULL(refresh);
        if (!ready) return false;
    }
    return setProperty(fModeRefreshKey, fModeRefresh->getObject(0));
}

// The override format is an array of pairs of big-endian 32-bit pixel counts.
// These are render sizes. All five use the same physical panel timings.
static void publishPanelSizes(NativeGopDisplay *display)
{
    static_assert(pianodpu::kPanelWidth % 8 == 0 && pianodpu::kPanelHeight % 8 == 0);
    auto *sizes = OSArray::withCapacity(gopmodes::kPanelSizeCount);
    if (!sizes) return;
    for (unsigned n : gopmodes::kPanelEighths) {
        const uint32_t pair[] = {__builtin_bswap32(pianodpu::kPanelWidth / 8 * n),
                                 __builtin_bswap32(pianodpu::kPanelHeight / 8 * n)};
        auto *data = OSData::withBytes(pair, sizeof pair);
        const bool added = data && sizes->setObject(data);
        OSSafeReleaseNULL(data);
        if (!added) break;
    }
    if (sizes->getCount() == gopmodes::kPanelSizeCount)
        display->setProperty("scale-resolutions", sizes);
    sizes->release();
}

// All timings share one 8-bit SDR sRGB color element.
bool NativeGopDisplay::createDisplayAttributes()
{
    if (fDpuModeHz) {
        using namespace pianodpu::modes;
        IOReturn status = kIOReturnUnsupported;
        unsigned verifiedHz = 0;
        ModeCall call;
        if (fVideo.v_width == pianodpu::kPanelWidth && fVideo.v_height == pianodpu::kPanelHeight) {
            // The survey and flip ladder run on separate threads. Verify scanout before the family registers us.
            for (unsigned attempt = 0; attempt < 80; ++attempt) {
                status = setPianoDpuMode(fDpuModeHz, verifiedHz, fPairRequested ? &call : nullptr);
                if (status != kIOReturnNotReady)
                    break;
                IOSleep(50);
            }
        }
        if (status == kIOReturnOffline) {
            GOPLOG("M3: scanout recovery could not be verified\n");
            return false;
        }
        if ((status == kIOReturnSuccess || status == kIOReturnAborted) && modeByHz(verifiedHz)) {
            const bool fallback = status == kIOReturnAborted || verifiedHz != fDpuModeHz;
            countInitial(fallback ? gInitialMode.fallback : gInitialMode.verified);
            fRefreshHz = fDpuModeHz = verifiedHz;
            fRefreshContract = true;
            fDynamicRefresh = gopmodes::readyPair(fPairRequested, status == kIOReturnSuccess && (fBuiltin || call.dynamicReady), verifiedHz);
            fNativeModes = fDynamicRefresh && call.nativeReady;
            if (fallback) GOPLOG("M3 initial mode decision=fallback active timing %u Hz\n", verifiedHz);
        } else {
            // No transaction owns the panel. The PE framebuffer still scans out.
            // Publish its physical pixels with the fixed 60 Hz software presentation contract.
            countInitial(gInitialMode.firmware);
            GOPLOG("M3 initial %u Hz decision=firmware fallback=60 Hz status=%#x\n", fDpuModeHz, status);
            fRefreshHz = kBootModeHz;
            fDpuModeHz = 0;
            fFirmwareMode = true;
            fRefreshContract = fDynamicRefresh = fNativeModes = false;
            fFlipMode = fDirectEnabled = fScalerEnabled = false;
        }
        if (fRefreshHz != kInheritedModeHz) fFrameInfoMode = gopframeinfo::kOff;
    }
    if (fPairRequested && !fDynamicRefresh)
        GOPLOG("M3 dynamic refresh preflight refused, keeping the fixed profile\n");
    // native-gop-display-120: IOMFBDisplayRefresh first (start_hardware runs before the family registers us; WindowServer reads it once,
    // in AppleDisplay::update_display_limits), so a refusal can still fall back to the old 60 Hz contract before any timing is published.
    if (fDynamicRefresh) {
        if (!prepareRefreshPair()) {
            GOPLOG("M3 dynamic refresh property preflight failed\n");
            return false;
        }
    } else if (fRefreshContract) {
        const bool published = [this]() __attribute__((noinline)) {
        uint64_t words[goprefresh::kWords] = {};
        get_timing_attributes_gated(reinterpret_cast<IOMFB::RefreshTimingAttributes *>(words), false);
        const bool published = iomfbSetDisplayRefreshProperties(this);
        GOPLOG("refresh contract: %u Hz: timing element %u<<16, IOMFBDisplayRefresh %s (min = max interval %#llx 32.32 s = %llu ns, %llu "
               "mach ticks; step 0), VBL tick on absolute deadlines\n", fRefreshHz, fRefreshHz, published ? "published" : "NOT published",
               static_cast<unsigned long long>(words[goprefresh::kMinFixed]),
               static_cast<unsigned long long>(goprefresh::periodNs(fRefreshHz)), static_cast<unsigned long long>(words[goprefresh::kMinAbs]));
        return published;
        }();
        if (!published) {   // never a half-told rate: the old contract whole (60 Hz timing, the family's slot, the relative tick)
            if (fDpuModeHz)
                return false;
            fRefreshContract = false;
            fRefreshHz = 60;
            GOPLOG("refresh contract refused: back to 60 Hz\n");
        }
    }
    uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    // The physical DP head publishes the real supported-mode list (each timing's own raster and ID) and keeps the EDID's
    // true native size for NativeFormat*, not the currently driven mode's size.
    const pianodpd::HeadMode *dpList = nullptr;
    uint32_t dpModeCount = 0;
    if (fPhysical) {
        if (fDpMode.generation && fSwapTimeline && fSwapTimeline->dpModes.count) {
            dpModeCount = fSwapTimeline->dpModes.count < pianodp::kMaxExternalTimingModes
                ? fSwapTimeline->dpModes.count : pianodp::kMaxExternalTimingModes;
            dpList = fSwapTimeline->dpModes.list;
        } else {
            dpModeCount = 1; // pre-connect placeholder: one 1080p60 test timing
        }
    }
    const unsigned elementCount = fPhysical ? dpModeCount : gopmodes::count(fDynamicRefresh, fNativeModes);
    uint32_t nativeWidth = width, nativeHeight = height;
    if (fPhysical && fDpMode.generation && fSwapTimeline && fSwapTimeline->dpModes.nativeWidth &&
        fSwapTimeline->dpModes.nativeHeight) {
        nativeWidth = fSwapTimeline->dpModes.nativeWidth;
        nativeHeight = fSwapTimeline->dpModes.nativeHeight;
    }
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3), *whitePoint = point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2), *numLayers = OSDictionary::withCapacity(1);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(elementCount);
    OSArray *timingColors = OSArray::withCapacity(1);
    // The panel's colour is IOAV Default RGB (16), the display's own primaries. The display on the USB-C port says ITU-R BT.709 (1):
    // with 16 macOS 27.3 draws a display that is not the main one into two-plane 'b3a8' surfaces, which the output does not flip.
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, fPhysical ? 1 : 16, false, nullptr, nullptr, nullptr, nullptr);
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !numLayers || !colors ||
            !timings || !timingColors || !color || !elementCount)
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        if (fPhysical) {
            if (dpList) {
                for (uint32_t i = 0; i < dpModeCount; ++i) {
                    const auto &t = dpList[i].timing;
                    const unsigned hz = (t.refresh16_16 + 32768) >> 16;
                    if (!appendTiming(timings, timingColors, dpList[i].id, t.horizontal.active,
                                      t.vertical.active, hz, nullptr, &t))
                        break;
                }
            } else {
                const auto timing = gopmodes::timing(fDynamicRefresh, fRefreshHz, 0);
                if (!appendTiming(timings, timingColors, pianodp::kFirstExternalTimingId, width, height, timing.hz, nullptr,
                                  &pianodp::kTest1080p60))
                    break;
            }
        } else {
            for (unsigned i = 0; i < gopmodes::count(fDynamicRefresh, fNativeModes); ++i) {
                const auto timing = gopmodes::timing(fDynamicRefresh, fRefreshHz, i);
                const auto *mode = fDpuModeHz ? pianodpu::modes::modeByHz(timing.hz) : nullptr;
                if (!appendTiming(timings, timingColors, timing.id, width, height, timing.hz, mode, nullptr))
                    break;
            }
        }
        if (timings->getCount() != elementCount)
            break;
        // The serial number is the size: WindowServer keeps the chosen mode per display identity. LegacyManufacturerID is the EDID
        // vendor code of the three letters ("XMI": 24 << 10 | 13 << 5 | 9 = 0x61a9), what a panel's EDID gives IOMFB and what
        // CGDisplayVendorNumber returns (0 without it).
        if (fPhysical) {
            const auto &sink = fDpMode.sink;
            const char manufacturer[] = {char('@' + ((sink.manufacturer >> 10) & 31)),
                                         char('@' + ((sink.manufacturer >> 5) & 31)),
                                         char('@' + (sink.manufacturer & 31)), 0};
            if (fDpMode.generation &&
                !(appendString(product, "ManufacturerID", manufacturer) &&
                  appendNumber(product, "LegacyManufacturerID", sink.manufacturer) &&
                  appendNumber(product, "ProductID", sink.product) && appendNumber(product, "SerialNumber", sink.serial) &&
                  appendString(product, "ProductName", *sink.name.text ? sink.name.text : manufacturer) &&
                  appendNumber(product, "WeekOfManufacture", sink.week) && appendNumber(product, "YearOfManufacture", sink.year)))
                break;
        } else if (!(appendString(product, "ManufacturerID", "XMI") && appendNumber(product, "LegacyManufacturerID", 0x61a9) &&
                     appendNumber(product, "ProductID", fExternal ? pianodp::kFakeProductId : 0x8750) &&
                     appendNumber(product, "SerialNumber", width << 16 | height) &&
                     appendString(product, "ProductName", fExternal ? pianodp::kFakeProductName : "Xiaomi Pad 8 Pro") &&
                     appendNumber(product, "WeekOfManufacture", 1) && appendNumber(product, "YearOfManufacture", 2025))) {
            break;
        }
        if (!(appendDictionary(chromaticity, "Red", point(41943, 21627)) && appendDictionary(chromaticity, "Green", point(19661, 39322)) &&
              appendDictionary(chromaticity, "Blue", point(9830, 3932))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))   // 2.2
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", fPhysical ? kOSBooleanTrue : kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (fWidthMM + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (fHeightMM + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", nativeWidth) &&
              appendNumber(attributes, "NativeFormatVerticalPixels", nativeHeight) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(nativeWidth) << 16) / (nativeHeight ? nativeHeight : 1))))
            break;
        if (!(appendString(transport, "Upstream", "Other") && appendString(transport, "Downstream", "Other")))
            break;
        constexpr uint32_t maxRectWidth = 8192, maxBufferHeight = 16384;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", maxBufferHeight) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", maxRectWidth) && appendNumber(sourceLimits, "MaxSrcRectTotal", 0) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        const uint32_t scale = fPhysical ? 1 : 4;   // the output's pipes do not scale
        if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", scale) && appendNumber(scalingLimits, "RGBLayer_MaxScale", scale)))
            break;
        // QuartzCore 27.3 reads MaxNumLayers only as "> 1" (supports detaching); without it the cursor never gets its own swap
        // layer and WindowServer redraws the desktop for every pointer move (REA r5 row 23). The built-in flip path with the
        // DMA4 cursor publishes 2 (the slots are mapped back to desktop/cursor roles, GopLayerRoles.h); every other display
        // keeps one composed plane. start_hardware runs before the family registers us; failing this contract must fail start.
        // The USB-C display's cursor has a plane of its own too (DMA2, DpuExternal.h).
        fMaxLayers = NATIVE_GOP_IOMFB_ABI == 2 && fCursorMode &&
                     (fPhysical || (!fExternal && fFlipMode && cursorPlaneEnabled())) ? 2 : 1;
        // Keep Piano's existing desktop source limits. The logical cursor
        // layer maps to DMA4 regardless of the family's physical slot.
        if (fMaxLayers > 1) {
            OSArray *pipeWidths = OSArray::withCapacity(4), *pipeHeights = OSArray::withCapacity(4);
            if (!pipeWidths || !pipeHeights) {
                OSSafeReleaseNULL(pipeWidths);
                OSSafeReleaseNULL(pipeHeights);
                break;
            }
            for (unsigned i = 0; i < 4; ++i) {
                const uint32_t pw = i == 0 ? maxRectWidth : (i == 1) ? kPianoDpuCursorMaxDim : 0u;
                const uint32_t ph = i == 0 ? maxBufferHeight : (i == 1) ? kPianoDpuCursorMaxDim : 0u;
                OSNumber *w = OSNumber::withNumber(pw, 32);
                OSNumber *h = OSNumber::withNumber(ph, 32);
                if (w) pipeWidths->setObject(w);
                if (h) pipeHeights->setObject(h);
                OSSafeReleaseNULL(w);
                OSSafeReleaseNULL(h);
            }
            const bool pipeLimits = pipeWidths->getCount() == 4 && pipeHeights->getCount() == 4 &&
                                    sourceLimits->setObject("MaxSrcRectWidthForPipe", pipeWidths) &&
                                    sourceLimits->setObject("MaxSrcRectHeightForPipe", pipeHeights);
            OSSafeReleaseNULL(pipeWidths);
            OSSafeReleaseNULL(pipeHeights);
            if (!pipeLimits)
                break;
        }
        if (!appendNumber(numLayers, "MaxNumLayers", fMaxLayers, 32) || !setProperty("IOMFBNumLayers", numLayers))
            break;
        // QuartzCore 27.3's AppleDisplay constructor reads this boolean (the AppleDisplay::sub_18def4f68 query at 0x18def5bf0, the
        // branch a real device takes) into the byte its dedicated_cursor_plane slot returns (display+0x7870, read at 0x18e20c588).
        // With the byte set begin_cursor_update (0x18e1e4eac) takes its hardware branch and the cursor mode becomes 5 (the dedicated
        // cursor plane) instead of 2; SkyLight then stops compositing the pointer into the desktop, which cost a whole-desktop swap
        // per pointer move (pad2 on r5u9j: mask 0x1 swaps only, plane_moves 0, WindowServer 109 % CPU). The pointer then rides layer 1
        // of the swap record (+984 bit 1, +2952, +97/+101), which program_hardware_gated reads and runCursorJob shows on the DMA4
        // plane. Published exactly with the two layers, before registration: a single composed plane keeps CA's software cursor,
        // and the start that loses flip mode takes the key back (publishLayerLimit). Needs live confirmation: the mode word is
        // WindowServer's own.
        // Advertise the dedicated swap layer. QuartzCore's separate SCL connection is chip-gated and has no driver implementation.
        if (fMaxLayers > 1 && !setProperty("IOMFBSupportsGPLite", true))
            break;
        // Publish at registration. CA caches the limits and can detach a
        // windowed movie as soon as the second layer is available.
        const auto yuvKeys = gopcompose::yuvCapability(!fExternal && fMaxLayers > 1);
        if (!setProperty("IOMFBYUVSupportKey", yuvKeys.support) || !setProperty("IOMFBYUV420UnSupported", yuvKeys.unsupported420) ||
            !setProperty("IOMFBYUVPackedUnSupported", yuvKeys.unsupportedPacked))
            break;
        if (fPhysical) {
            const auto &sink = fDpMode.sink;
            char uuid[37];
            snprintf(uuid, sizeof(uuid), "4E474F50-4450-%04X-%04X-%012llX", unsigned(sink.manufacturer),
                     unsigned(sink.product), static_cast<unsigned long long>(sink.serial));
            if (!setProperty("IOMFBUUID", uuid))
                break;
        } else {
            setProperty("IOMFBUUID", fExternal ? pianodp::kFakeUuid : "4E474F50-4449-5350-0000-000000008750");
        }
        // External, display index 0: the attributes macOS 27's WindowServer accepted on the VM-era display (UPSTREAM). D6's display:
        // external too, "primary" as piano-dp-fake-primary says (default 0, the panel's value; what WindowServer makes of it is D6's
        // question). native-gop-display-builtin=1: the panel built-in instead (fBuiltin).
        const bool presentationPublished = setProperty("external", !fBuiltin);
        if (fDynamicRefresh && !presentationPublished)
            break;
        setProperty("primary", fExternal ? static_cast<unsigned long long>(fFake.primary) : 0ULL, 32);
        if (!fExternal && !fPhysical && width == pianodpu::kPanelWidth && height == pianodpu::kPanelHeight)
            publishPanelSizes(this);
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
            setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
            setProperty("IOMFBMaxSrcPixels", sourceLimits) && setProperty("IOMFBScalingLimits", scalingLimits);
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(numLayers);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    if (!done || publishInitialMode() != kIOReturnSuccess) {
        GOPLOG("createDisplayAttributes failed (%s)\n", done ? "set_digital_out_mode" : "an element or a property");
        return false;
    }
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); %s; IOMFBSupportsGPLite=%s; gpuoom-plane1\n", fMaxLayers,
           fMaxLayers > 1 ? "desktop layer 0, cursor layer 1 (slots role-mapped)" : "single composed plane",
           fMaxLayers > 1 ? "Yes (the dedicated cursor plane)" : "not published");
    return true;
}

// The layer limit again (start_hardware lost the flip path after createDisplayAttributes): still before registration.
bool NativeGopDisplay::publishLayerLimit(unsigned count)
{
    OSDictionary *numLayers = OSDictionary::withCapacity(1);
    const bool done = numLayers && appendNumber(numLayers, "MaxNumLayers", count, 32) && setProperty("IOMFBNumLayers", numLayers);
    OSSafeReleaseNULL(numLayers);
    if (!done) {
        GOPLOG("layer policy: could not publish MaxNumLayers=%u\n", count);
        return false;
    }
    if (count < 2 && fMaxLayers > 1)   // the dedicated cursor plane goes with the two layers its pointer rides: CA's software cursor again
        removeProperty("IOMFBSupportsGPLite");
    fMaxLayers = uint8_t(count);
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); single composed plane (no flip path)\n", count);
    return true;
}

// IOMobileFramebufferLegacy::get_timing_attributes_gated (27.3 slot 423): the refresh interval range. The family's own (kept with the
// contract off) fills 1/60 s whatever the mode and returns 1, which its callers (setDisplayRefreshProperties, dropDummySwaps_gated)
// test as true. Our version fills the active presentation period as both minimum and maximum and returns the same 1.
IOReturn NativeGopDisplay::get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *attributes, bool fixed) const
{
    if (fPhysical) {
        auto *words = reinterpret_cast<uint64_t *>(attributes);
        if (!words)
            return 0;
        const uint32_t refresh = fDpMode.generation ? fDpMode.mode.refresh16_16 : 60u << 16;
        words[goprefresh::kMinFixed] = words[goprefresh::kMaxFixed] = (1ull << 48) / refresh;
        words[goprefresh::kMinAbs] = words[goprefresh::kMaxAbs] = refreshAbsoluteTime((1000000000ull << 16) / refresh);
        words[goprefresh::kStepFixed] = words[goprefresh::kStepAbs] = 0;
        return 1;
    }
    if (!fRefreshContract)
        return IOMobileFramebufferLegacy::get_timing_attributes_gated(attributes, fixed);
    if (presentationState() == gopmodes::Presentation::quarantined)
        return 0;
    uint64_t *words = reinterpret_cast<uint64_t *>(attributes);
    const uint32_t hz = __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED);
    if (!words || !goprefresh::fixedAttributes(hz, refreshAbsoluteTime, words))
        return 0;
    if (++fTimingAttributeCalls <= 3)
        GOPLOG("get_timing_attributes_gated(fixed %d): %u Hz, min = max %#llx\n", fixed, hz,
               static_cast<unsigned long long>(words[goprefresh::kMinFixed]));
    return 1;
}

uint32_t NativeGopDisplay::chosenTimingID() const
{
    if (fPhysical)
        return fDpMode.generation && fDpMode.timingId ? fDpMode.timingId : pianodp::kFirstExternalTimingId;
    return fDynamicRefresh ? gopmodes::kTimings[__atomic_load_n(&fChosenMode, __ATOMIC_RELAXED)].id : kTimingID;
}

IOReturn NativeGopDisplay::publishInitialMode()
{
    at<uint32_t>(this, kDisplayWidth) = static_cast<uint32_t>(fVideo.v_width);
    at<uint32_t>(this, kDisplayHeight) = static_cast<uint32_t>(fVideo.v_height);
    setProperty("DisplayWidth", fVideo.v_width, 32);
    setProperty("DisplayHeight", fVideo.v_height, 32);
    const bool modePublished = fDynamicRefresh ? setProperty(fModeIDKey, fModeIDs->getObject(0)) :
        setProperty("DPTimingModeId", chosenTimingID(), 32);
    if (!modePublished && (fDpuModeHz || fPhysical))
        return kIOReturnNoResources;
    if (fDpuNightShift)
        nightShiftCall("PianoDpuNightShiftModeSet");
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::setDpMode(unsigned timingID)
{
    using namespace pianodpd;
    if (!fDpMode.generation)
        return timingID == pianodp::kFirstExternalTimingId ? kIOReturnSuccess : kIOReturnBadArgument;
    if (!fHardwareAttached || fModeClosing || isInactive() || !fPlugged || !dpGeneration() || !fSwapTimeline)
        return kIOReturnOffline;
    const auto &table = fSwapTimeline->dpModes;
    const HeadModes modes{table.list, table.count};
    const auto *target = modes.find(timingID);
    if (!target)
        return kIOReturnBadArgument;
    if (timingID == fDpMode.timingId)
        return kIOReturnSuccess;

    // No worker may submit against the old generation between the hardware
    // transaction and the display commit.
    if (!pausePresentation(false))
        return kIOReturnBusy;
    if (fVblankArmed)
        vblankArm(false);
    Request selection{.action = pianodpd::Action::setMode, .generation = dpGeneration(), .timingId = timingID};
    auto *port = dpPort();
    IOReturn status = port ? port->callPlatformFunction(kSubmitFunction, false, &selection, nullptr, nullptr, nullptr)
                           : kIOReturnNotReady;
    const auto &head = selection.head;
    const bool validHead = gopdp::publishable(head) && head.generation > selection.generation;
    const bool applied = status == kIOReturnSuccess && validHead && head.timingId == timingID && head.mode == target->timing;
    const bool restored = status != kIOReturnSuccess && validHead && head.timingId == fDpMode.timingId && head.mode == fDpMode.mode;
    if ((applied || restored) && clearDpFrames() && fDpState.observe(head).plug) {
        setDpGeometry(head);
        if (publishInitialMode() == kIOReturnSuccess && iomfbSetDisplayRefreshProperties(this)) {
            __atomic_store_n(&fDpPitch, gopdp::dotPitch(head.mode.horizontal.active, head.sink.widthMm), __ATOMIC_RELAXED);
            __atomic_store_n(&fDpGeneration, head.generation, __ATOMIC_RELEASE);
        } else {
            removeDpHead();
            status = kIOReturnNoResources;
        }
    } else if (status == kIOReturnSuccess) {
        status = kIOReturnOffline;
    }
    resumePresentation();
    if (fVBL)
        fVBL->setTimeoutMS(1);
    return status;
}

// Selector 0x17 calls the provider directly. Use the family's work loop so
// submissions, completions, power, stop and timer callbacks share the commit.
IOReturn NativeGopDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    if (fPhysical) {
        if (colorID != kColorID)
            return kIOReturnBadArgument;
        if (!fModeWorkLoop)
            return timingID == pianodp::kFirstExternalTimingId ? kIOReturnSuccess : kIOReturnOffline;
        return fModeWorkLoop->runAction([](OSObject *owner, void *timing, void *, void *, void *) {
            return static_cast<NativeGopDisplay *>(owner)->setDpMode(unsigned(uintptr_t(timing)));
        }, this, reinterpret_cast<void *>(uintptr_t(timingID)));
    }
    const auto selection = gopmodes::select(fDynamicRefresh, 0, colorID, timingID, fNativeModes);
    if (selection.action == gopmodes::Action::badColor)
        return kIOReturnBadArgument;
    if (selection.action == gopmodes::Action::badTiming)
        return fDpuModeHz ? kIOReturnUnsupported : kIOReturnBadArgument;
    if (!fDynamicRefresh)
        return publishInitialMode();
    if (!fModeGate || !presentationOnline())
        return kIOReturnOffline;
    IOReturn selected = kIOReturnOffline;
    const IOReturn entered = fModeGate->runAction([](OSObject *owner, void *index, void *reply, void *, void *) {
        auto *display = static_cast<NativeGopDisplay *>(owner);
        *static_cast<IOReturn *>(reply) = gopmodes::serialize(display->fModeActive, display->fModeClosing, IOReturn(kIOReturnOffline),
            [display] { display->fModeGate->commandSleep(&display->fModeActive, THREAD_UNINT); },
            [display] { display->fModeGate->commandWakeup(&display->fModeActive, false); },
            [display, index] { return display->setDynamicMode(unsigned(uintptr_t(index))); });
        return IOReturn(kIOReturnSuccess);
    }, reinterpret_cast<void *>(uintptr_t(selection.index)), &selected);
    return entered == kIOReturnSuccess ? selected : kIOReturnOffline;
}

IOReturn NativeGopDisplay::setDynamicMode(unsigned index)
{
    if (fBuiltin && !fNativeModes) {
        // The fallback pair only changes pacing. The family gate also covers
        // saved selections before panel wake and mode changes with a swap in flight.
        if (fModeClosing || isInactive() || !presentationOnline())
            return kIOReturnOffline;
        if (gopmodes::kTimings[index].hz != fRefreshHz)
            commitDynamicMode(index);
        __atomic_store_n(&fChosenMode, index, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    uint64_t deadline;
    clock_interval_to_deadline(pianodpu::modes::kModeWaitMs, kMillisecondScale, &deadline);
    while (!fModeClosing && !isInactive() && presentationOnline()) {
        // WindowServer restores its saved mode before API power-on. Selecting
        // the already verified rate also cancels an older deferred selection.
        if (fNativeModes && gopmodes::kTimings[index].hz == fRefreshHz) {
            __atomic_store_n(&fChosenMode, index, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        // Before the first power notification, the verified boot scanout is
        // ready for saved-mode selection. Later, wait out any real power edge.
        IOLockLock(fCopyLock);
        const bool ready = fPanelPower.canPresent() && (!fPowerPublished || fPowerPublishedOn);
        IOLockUnlock(fCopyLock);
        if (ready)
            break;
        // AppleInternalDisplay::open restores any saved timing before API
        // power-on. Acknowledge the valid selection now, and let the wake
        // completion commit the latest request before lighting the backlight.
        // Waiting here returns NotReady after 5 s, which WindowServer aborts on.
        if (fNativeModes) {
            __atomic_store_n(&fChosenMode, index, __ATOMIC_RELAXED);
            setProperty("PianoRefreshRefused", uint64_t(0), 32);
            return kIOReturnSuccess;
        }
        if (fModeGate->commandSleep(&fPanelPower, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            return fModeClosing || isInactive() || !presentationOnline() ? kIOReturnOffline : kIOReturnNotReady;
        }
    }
    if (fModeClosing || isInactive() || !presentationOnline())
        return kIOReturnOffline;

    return applyDynamicMode(index);
}

// The powered selector and the wake completion share the hardware transaction.
// In particular, deferred 60/90/144 Hz requests keep the same verification,
// rollback, property publication and error semantics as an online request.
IOReturn NativeGopDisplay::applyDynamicMode(unsigned index)
{
    // Drain the worker without asking it to run a family completion. Keep it
    // parked from the first timing store until the result has been published.
    if (!pausePresentation(true)) {
        disconnectMode(gopmodes::Presentation::quarantined);
        return kIOReturnOffline;
    }
    invalidateCursorHoldImage();
    const bool rearmVblank = (fNativeModes || hardwarePair()) && fVblankArmed;
    if (rearmVblank) vblankArm(false);
    __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
    fTimedPhase.reset();
    const unsigned previousHz = __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED);
    bool held = false;
    __atomic_store_n(&fChosenMode, index, __ATOMIC_RELAXED);
    const IOReturn result = gopmodes::switchMode(index, previousHz, IOReturn(kIOReturnSuccess), IOReturn(kIOReturnAborted),
        IOReturn(kIOReturnOffline), IOReturn(kIOReturnNotReady), [this, previousHz, &held](unsigned hz, unsigned &verified) {
            pianodpu::modes::ModeCall call{.runtime = true, .previousHz = previousHz};
            const IOReturn status = setPianoDpuMode(hz, verified, &call);
            held = call.held;
            return status == kIOReturnBusy ? IOReturn(kIOReturnNotReady) : status;
        }, [this](unsigned selected) { commitDynamicMode(selected); },
        [this](gopmodes::Presentation state) { disconnectMode(state); }, fNativeModes);
    __atomic_store_n(&fChosenMode, gopmodes::indexOf(__atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED)), __ATOMIC_RELAXED);
    if (fNativeModes) {
        // For piano-panel-rate and Piano Monitor: the rate the panel runs, and the asked one it could not take (0: none).
        const unsigned asked = gopmodes::kTimings[index].hz, now = __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED);
        const unsigned refused = asked == now ? 0 : asked;
        setProperty("PianoRefreshHz", now, 32);
        setProperty("PianoRefreshRefused", refused, 32);
        if (refused) IOLog("NativeGopDisplay: the panel stays at %u Hz: %u Hz refused (PianoDpu's log has the reason)\n", now, refused);
    }
    if (presentationOnline()) {
        if (held) holdPanel();   // the old rate is wanted again, and is still to be verified
        else if (rearmVblank && vblankReady()) vblankArm(true);
        resumePresentation();
    }
    return result;
}

// jobDoneAction and fModeGate share the family work loop, so the latest
// deferred selection is serialized with every selector without another wait.
IOReturn NativeGopDisplay::restoreDynamicMode()
{
    if (!fNativeModes || gopmodes::kTimings[fChosenMode].hz == fRefreshHz)
        return kIOReturnSuccess;
    if (fModeClosing || isInactive() || !presentationOnline())
        return kIOReturnOffline;
    return applyDynamicMode(fChosenMode);
}

void NativeGopDisplay::closeModes()
{
    if (!fModeGateAttached)
        return;
    fModeClosing = true;
    fModeGate->commandWakeup(&fSwapTimeline, false);
    fModeGate->commandWakeup(&fModeActive, false);
    fModeGate->commandWakeup(&fPanelPower, false);
}

// PianoDpu could verify neither a new rate nor the old one and holds the flips. The display goes dark but stays attached, and the panel's
// wake is asked for again: it writes the timing and checks it as at a start (PianoDpu's recoverTiming), and a pass ends as every wake does.
// A refusal leaves the display as after a wake that was not sent: dark, and the next display-on asks again. This one request is made here
// because the power key cannot make it: with a dark display PianoPolicy asks for a wake, and to macOS the display is on.
void NativeGopDisplay::holdPanel()
{
    GOPLOG("no refresh rate is verified: the display goes dark and the panel's wake is asked for again\n");
    fPanelHeld = true;
    publishDisplayPower(false);
    if (fBacklightCallout)
        backlightCallout(false);
    IOLockLock(fCopyLock);
    fPanelNeedsWake = fPanelNeedsFull = true;
    fPanelPower.hold();
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
}

void NativeGopDisplay::disconnectMode(gopmodes::Presentation state)
{
    __atomic_store_n(&fPresentation, uint8_t(state), __ATOMIC_RELEASE);
    fVBLDue = 0;
    fVBL->cancelTimeout();
    if (state == gopmodes::Presentation::quarantined) {
        // The symbol exists with the runtime modes. Without them (piano-dpu-modes=0) PianoDpu's own pause holds the flips.
        if (IOService *dpu = fDpuQuarantineSymbol ? dpuService(true) : nullptr) {
            const IOReturn status = dpu->callPlatformFunction(fDpuQuarantineSymbol, false, nullptr, nullptr, nullptr, nullptr);
            if (status != kIOReturnSuccess)
                GOPLOG("M3: PianoDpu quarantine was not acknowledged (%#x)\n", status);
        }
        removeProperty(fModeIDKey);
        removeProperty(fModeRefreshKey);
    }
    publishDisplayPower(false);
    if (fBacklightCallout)
        backlightCallout(false);
    // The external caller can rediscover topology after this notification.
    // The failed request still returns its true status and stays disconnected.
    hotPlug_notify(0);
    GOPLOG("disconnected after %s\n", state == gopmodes::Presentation::quarantined ? "unverified scanout" : "verified rollback");
}

void NativeGopDisplay::commitDynamicMode(unsigned index)
{
    // Both keys were installed before registration. OSDictionary replaces
    // existing values without growing its table. The registry lock covers
    // both replacements and the work-loop gate covers the timer and slot 423.
    const unsigned hz = gopmodes::kTimings[index].hz;
    endScanout(__atomic_load_n(&fGpu, __ATOMIC_ACQUIRE), fExternal);
    if (!fExternal && (!fPowerPublished || fPowerPublishedOn))
        fSwapTimeline->noteRateChange();
    __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
    fTimedPhase.reset();
    runPropertyAction([](OSObject *owner, void *value, void *, void *, void *) {
        auto *display = static_cast<NativeGopDisplay *>(owner);
        const unsigned selected = unsigned(uintptr_t(value));
        auto *properties = display->getPropertyTable();
        properties->setObject(display->fModeIDKey, display->fModeIDs->getObject(selected));
        properties->setObject(display->fModeRefreshKey, display->fModeRefresh->getObject(selected));
        __atomic_store_n(&display->fRefreshHz, gopmodes::kTimings[selected].hz, __ATOMIC_RELAXED);
        return IOReturn(kIOReturnSuccess);
    }, this, reinterpret_cast<void *>(uintptr_t(index)));
    if (fBuiltin) {
        fPresentationPace = {};
        if (softwarePaced() && fVblankArmed)
            vblankArm(false);
    }
    fVBL->cancelTimeout();
    // A parked VBL client can still use this period for its next idle deadline.
    fTimedPeriod = refreshAbsoluteTime(goprefresh::periodNs(hz));
    fVBLDue = gopmodes::modeDeadline(fVBLDue, mach_absolute_time(), fTimedPeriod);
    if (fVBLDue)
        fVBL->wakeAtTime(fVBLDue);
}

// AppleParavirtDisplay: dots per inch from the physical width (IOMobileFramebufferLegacy's reads "dot-pitch" of the AppleARMIODevice,
// which this provider is not), in integer arithmetic.
IOReturn NativeGopDisplay::get_dot_pitch(unsigned int *pitch)
{
    *pitch = fPhysical ? __atomic_load_n(&fDpPitch, __ATOMIC_RELAXED) :
        static_cast<unsigned int>((fVideo.v_width * 2546 + fWidthMM * 50) / (fWidthMM * 100));
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's hooks with nothing to do on a CPU-copied scanout: the swap and its layers need no mapping, there is no
// gamma or color hardware (the family's defaults are unsupported, AppleParavirtDisplay accepts them).
IOReturn NativeGopDisplay::verify_swap(IOMFBSwapIORequest *swap)   // AppleParavirtDisplay returns 1 (IOMobileFramebufferLegacy: 0)
{
    fSwapTimeline->accounting.queue.verify(swap);
    if (!fSubmitted)
        fSwapTimeline->accounting.delivery.start = mach_absolute_time();
    if (!fSubmitted++)
        GOPLOG("first swap submitted\n");
    return 1;
}
IOReturn NativeGopDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::set_display_device(unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}

// The table is opaque and comes without a size, so nothing here reads it: accepted, as AppleParavirtDisplay does. ColorSync's
// curve reaches PianoDpu through set_block 0x34, whose payload has a length.
IOReturn NativeGopDisplay::set_gamma_table(IOMFBGammaTable *) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
// Logged, not applied: IOMFBColorFixedMatrix is not a bare 3x3. macOS 27.3 sends the identity (function 2) as 0 0 0 | 1 0 0 | 0 1 0
// in its first 72 bytes (pad1, 2026-12-27), so a row precedes the matrix and the type is longer than 72 bytes; its size is not known.
// Read as a 3x3 it removed one colour from the panel. Night Shift comes through set_matrix, the ICC matrix through set_block.
IOReturn NativeGopDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *matrix, IOMFBColorMatrixFunction function, unsigned int arg)
{
    if (!fDpuPcc || !matrix || !fSwapTimeline)
        return kIOReturnSuccess;
    uint64_t raw[9];
    memcpy(raw, matrix, sizeof(raw));
    const uint32_t f = static_cast<uint32_t>(function), slot = f % kColorFunctions;
    auto &fColorLast = fSwapTimeline->colorLast;
    fColorCalls++;
    if ((fColorSeen >> slot & 1) && fColorFunction[slot] == f && !memcmp(fColorLast[slot], raw, sizeof(raw)))
        return kIOReturnSuccess;
    fColorSeen |= 1u << slot;
    fColorFunction[slot] = f;
    memcpy(fColorLast[slot], raw, sizeof(raw));
    if (++fColorChanges <= 16 || fColorChanges % 100 == 0)
        GOPLOG("swap_set_color_matrix #%u (call %u): function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | "
              "%016llx %016llx %016llx\n", fColorChanges, fColorCalls, f, arg, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
              raw[8]);
    return kIOReturnSuccess;
}

// ColorSync's ICC block transport (GopColorBlock.h; the REA of 2026-12-02): until now every call inherited the Legacy stub
// (0xE00002C7, kIOReturnUnsupported) and a System Settings profile never reached the panel. With piano-dpu-pcc the two known
// blocks are decoded and handed to the PCC callouts the family already has: 0x33's matrix to PianoDpuColorMatrix (in its own
// function slot, so a swap-path slot is never overwritten and Night Shift's location-9 set_matrix path stays untouched - and
// the worker composes both before a single PCC latch), 0x34's decoded ramp to the diagonal fit. No GC programming.
IOReturn NativeGopDisplay::set_block(task *, unsigned int first, unsigned int second, unsigned long long const *,
                                     unsigned int scalarCount, unsigned char const *payload, unsigned long payloadLen)
{
    const gopblock::Gate g = gopblock::gate(fDpuPcc, first, second, scalarCount, payloadLen, payload != nullptr);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;   // piano-dpu-pcc=0, or a block command the framework does not send
    if (g.slot == 0) {
        const gopblock::MatrixDecode m = gopblock::decodeMatrix(payload, g.size);
        if (!m.ok) {
            GOPLOG("set_block %#x: refused: %s\n", g.id, m.why);
            return kIOReturnBadArgument;
        }
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < gopblock::kMatrixPayloadLen; ++i)
            hash = (hash ^ payload[i]) * 16777619u;
        IOLockLock(fCopyLock);
        if (!fBlocks)
            fBlocks = static_cast<BlockState *>(IOMalloc(sizeof(BlockState)));
        if (!fBlocks) {
            IOLockUnlock(fCopyLock);
            return kIOReturnUnsupported;   // no memory to remember the block: the stub's answer
        }
        BlockState &b = *fBlocks;
        ++b.calls;
        const bool changed = !b.set[0] || hash != b.hash[0];
        const uint32_t calls = b.calls;
        if (changed) {
            b.hash[0] = hash;
            memcpy(b.raw[0], payload, gopblock::kMatrixPayloadLen);
            b.set[0] = true;
            ++b.changes[0];
        }
        const uint32_t changes = b.changes[0];
        IOLockUnlock(fCopyLock);
        IOService *dpu = dpuService(true);
        if (!dpu)
            return kIOReturnNotReady;
        const IOReturn result = dpu->callPlatformFunction("PianoDpuColorMatrix", false, const_cast<uint64_t *>(m.words),
                                                          reinterpret_cast<void *>(uintptr_t(gopblock::kMatrixSlot)), nullptr, nullptr);
        if (changed && (changes <= 8 || changes % 100 == 0))
            [&]() __attribute__((noinline)) {
                GOPLOG("set_block %#x #%u (call %u): %u scalars, 4x4 s15.16 -> 3x3 S31.32 %016llx %016llx %016llx | %016llx %016llx %016llx | "
                       "%016llx %016llx %016llx (%lld %lld %lld | %lld %lld %lld | %lld %lld %lld thousandths), column 4 words non-zero %u; "
                       "PianoDpuColorMatrix slot %u -> %#x\n", g.id, changes, calls, scalarCount, m.words[0], m.words[1], m.words[2],
                       m.words[3], m.words[4], m.words[5], m.words[6], m.words[7], m.words[8], gopcolor::s3132ToMilli(m.words[0]),
                       gopcolor::s3132ToMilli(m.words[1]), gopcolor::s3132ToMilli(m.words[2]), gopcolor::s3132ToMilli(m.words[3]),
                       gopcolor::s3132ToMilli(m.words[4]), gopcolor::s3132ToMilli(m.words[5]), gopcolor::s3132ToMilli(m.words[6]),
                       gopcolor::s3132ToMilli(m.words[7]), gopcolor::s3132ToMilli(m.words[8]), m.offsets, gopblock::kMatrixSlot, result);
            }();
        return result;
    }
    PianoTemporary<gopblock::CurveDecode> curve([&] {
        return gopblock::decodeCurve(payload, g.size);
    });
    if (!curve)
        return kIOReturnNoMemory;
    const auto &c = curve.get();
    if (!c.ok) {
        GOPLOG("set_block %#x: refused: %s\n", g.id, c.why);
        return kIOReturnBadArgument;
    }
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < gopblock::kCurvePayloadLen; ++i)
        hash = (hash ^ payload[i]) * 16777619u;
    IOLockLock(fCopyLock);
    if (!fBlocks)
        fBlocks = static_cast<BlockState *>(IOMalloc(sizeof(BlockState)));
    if (!fBlocks) {
        IOLockUnlock(fCopyLock);
        return kIOReturnUnsupported;   // no memory to remember the block: the stub's answer
    }
    BlockState &b = *fBlocks;
    ++b.calls;
    const bool changed = !b.set[1] || hash != b.hash[1];
    const uint32_t calls = b.calls;
    if (changed) {
        b.hash[1] = hash;
        memcpy(b.raw[1], payload, gopblock::kCurvePayloadLen);
        b.set[1] = true;
        ++b.changes[1];
    }
    const uint32_t changes = b.changes[1];
    IOLockUnlock(fCopyLock);
    IOService *dpu = dpuService(true);
    if (!dpu)
        return kIOReturnNotReady;
    // This decoded buffer has a known size, independent of the opaque gamma-table ABI.
    const unsigned words = gopblock::kGammaWords;
    const IOReturn result = dpu->callPlatformFunction("PianoDpuGammaTable", false, const_cast<uint32_t *>(c.gamma),
                                                      reinterpret_cast<void *>(uintptr_t(words)), nullptr, nullptr);
    if (changed && (changes <= 8 || changes % 100 == 0))
        GOPLOG("set_block %#x #%u (call %u): %u scalars, sub-type %u, 163 s15.16 samples -> %u gamma words%s; "
               "PianoDpuGammaTable -> %#x\n", g.id, changes, calls, scalarCount, c.type, words,
               c.clamped ? " (negatives clamped)" : "", result);
    return result;
}

// The readback of the last accepted block (get_block, slot 333) and its size (get_block_size, slot 339): the same gate, the
// sizes are the transport's fixed ones. Nothing accepted yet answers Unsupported, exactly what the inherited stub answered.
IOReturn NativeGopDisplay::get_block(task *, unsigned int first, unsigned int second, unsigned long long const *,
                                     unsigned int scalarCount, unsigned char *payload, unsigned long payloadLen) const
{
    if (first == gopmodes::kOutModeBlock) {
        // WindowServer asks at each display-on, before the panel is lit (update_power_state_locked [binary, 26C91]). Told the mode it
        // has, it sets none. Unanswered, it sets the preferred one (120 Hz) and goes on showing the user's choice.
        if (!payload || payloadLen < gopmodes::kOutModeSize)
            return kIOReturnBadArgument;
        if (!fPhysical && !presentationOnline())
            return kIOReturnOffline;
        const uint32_t words[gopmodes::kOutModeSize / 4] = {0, kColorID, chosenTimingID()};
        memcpy(payload, words, sizeof words);
        return kIOReturnSuccess;
    }
    const gopblock::Gate g = gopblock::gate(fDpuPcc, first, second, scalarCount, payloadLen, payload != nullptr);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;
    IOLockLock(fCopyLock);
    const bool set = fBlocks && fBlocks->set[g.slot];
    if (set)
        memcpy(payload, fBlocks->raw[g.slot], g.size);
    IOLockUnlock(fCopyLock);
    return set ? kIOReturnSuccess : kIOReturnUnsupported;
}
IOReturn NativeGopDisplay::get_block_size(task *, unsigned int id, unsigned int *size)
{
    const gopblock::Gate g = gopblock::gate(fDpuPcc, id, id, 0, 0, size != nullptr, false);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;
    *size = g.size;
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::nightShiftCall(const char *name, void *value)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(name, false, value, nullptr, nullptr, nullptr) : kIOReturnNotReady;
}

// Each callback is forwarded when M4 is enabled. Deduplication here rate-limits the observer only.
IOReturn NativeGopDisplay::set_matrix(unsigned int location, unsigned long long const (*matrix)[3][3])
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    if (!matrix)
        return fDpuNightShift ? kIOReturnBadArgument : kIOReturnUnsupported;
    uint64_t m[9];
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            m[3 * r + c] = (*matrix)[r][c];
    const uint32_t hash = gopcolor::matrixHash(location, m);
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fMatrixCalls;
    const bool changed = !fMatrixChanges || hash != fMatrixHash;
    if (changed) {
        fMatrixHash = hash;
        ++fMatrixChanges;
    }
    const uint32_t changes = fMatrixChanges;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift && location == gopcolor::kNightShiftLocation
        ? nightShiftCall("PianoDpuNightShiftMatrix", m) : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes)) {
        long long k[9];
        for (unsigned i = 0; i < 9; ++i)
            k[i] = static_cast<long long>(gopcolor::s3132ToMilli(m[i]));
        GOPLOG("set_matrix #%u (call %u): location %u, %s [%lld %lld %lld | %lld %lld %lld | %lld %lld %lld] (thousandths, [out][in]); "
               "raw %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx; result %#x\n",
               changes, calls, location, gopcolor::shapeName(gopcolor::shape(m)), k[0], k[1], k[2], k[3], k[4], k[5], k[6],
               k[7], k[8], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], result);
    }
    return result;
}
IOReturn NativeGopDisplay::setBrightnessCorrection(unsigned int value)
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fCorrectionCalls;
    const bool changed = !fCorrectionChanges || value != fCorrectionLast;
    if (changed) {
        fCorrectionLast = value;
        ++fCorrectionChanges;
    }
    const uint32_t changes = fCorrectionChanges, matrixCalls = fMatrixCalls;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift ? nightShiftCall("PianoDpuNightShiftCorrection", reinterpret_cast<void *>(uintptr_t(value)))
                                           : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes))
        GOPLOG("setBrightnessCorrection #%u (call %u): %#x (%u thousandths, 16.16), matrix calls %u; result %#x\n", changes,
               calls, value, gopcolor::u1616ToMilli(value), matrixCalls, result);
    return result;
}

// The slots IOMobileFramebufferLegacy leaves pure, as AppleParavirtDisplay implements them.
IOReturn NativeGopDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    if (fFrameInfoMode) {
        ++fFrameInfoStats.masks;
        if (fFrameInfoStats.masks <= 3)
            GOPLOG("frame info: type 3 mask %#x selected\n", mask);
    }
    at<uint32_t>(request, kNotifyMask) = mask;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::supported_frame_info(unsigned int index, unsigned int *count, char (*name)[64], unsigned int *flags)
{
    if (fExternal && !fFrameInfoMode)
        return kIOReturnUnsupported;
    __atomic_fetch_add(&fFrameInfoStats.queries, uint64_t(1), __ATOMIC_RELAXED);   // selector 74 can run outside the gate
    return gopframeinfo::enumerate(index, count, name ? *name : nullptr, flags) ? kIOReturnSuccess : kIOReturnBadArgument;
}
#if NATIVE_GOP_IOMFB_ABI == 2
bool NativeGopDisplay::finfo_support_io_shared_queue()
{
    // This driver only builds classic OSAsyncReference64 packets. The family must initialise that reference for every internal mode.
    return fExternal && IOMobileFramebufferLegacy::finfo_support_io_shared_queue();
}
#endif
IOReturn NativeGopDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *request, bool enable)
{
    if (!fExternal && request) {
        at<uint64_t>(request, kNotifyLastTime) = 0;
        if (fRelbufInfo && !enable)
            at<uint32_t>(request, kNotifyMask) = 0;
    }
    return kIOReturnSuccess;
}

// The family calls notify_swap_done_gated synchronously for this swap. Keep its release-buffer context inside that call.
void NativeGopDisplay::completeDisplaySwap_gated(IOMFBSwapIORequest *swap)
{
    const bool builtin = !fExternal && !fPhysical;
    // A cursor present releases no app drawable: it takes no grace debt and cannot re-arm an idle tick.
    const bool cursorOnly = builtin && swap && fSwapTimeline->completingCursor;
    if (fRelbufInfo)
        fRelbufInfoSwap = swap;
    const IOReturn status = swap_complete_gated();
    if (builtin && status == kIOReturnSuccess && !cursorOnly && (!fPowerPublished || fPowerPublishedOn)) {
        auto &completion = fSwapTimeline->completionVbl;
        ++completion.taken;
        if (completion.left && fVblIdle && !fVBLDue)
            ++completion.lt2;   // the previous completion's tick died before both family vsyncs (a regression probe)
        completion.left = goptimed::VblankPhase::kIdleFrames;
        if (fVblIdle) {
            ++completion.idle;
            // The old grace may already be fully disarmed. A completion is a new edge: its own two vsyncs start here.
            fVblIdle = false;
            fVBLDue = 0;
            if (!fVblankArmed && vblankReady())
                vblankArm(true);   // a fully stopped tick has no client to deliver the completion's two vsyncs
        }
    }
    if (fRelbufInfo) {
        fRelbufInfoSwap = nullptr;
        fFrameInfoPending.absoluteLatch = 0;
    }
}

// Swap info goes to clients via do_swap_info_notify_gated unless notifications are held.
void NativeGopDisplay::flushSwapInfo_gated()
{
    const unsigned flushed = fSwapInfo.flush([this](SwapInfo *info) { iomfbSwapInfoDispatch(this, info); });
    if (flushed && !fExternal) {
        __atomic_add_fetch(&gSwapInfoStats.flushed, flushed, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gSwapInfoStats.dispatched, flushed, __ATOMIC_RELAXED);
    }
}

IOReturn NativeGopDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    // Direct clear-up completions bypass both dropSwap and slot 416.
    // Other completions and the synthetic request have no queue token.
    fSwapTimeline->accounting.queue.clear(at<IOMFBSwapIORequest *>(this, kCurrentSwap));
    if (!presentationOnline())
        return kIOReturnOffline;
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    uint64_t absoluteLatch = 0;
    const uint64_t presented = (fFrameInfoMode || fRelbufInfo) ? fFrameInfoPending.take(swapID, fRelbufInfo ? &absoluteLatch : nullptr) : 0;
    if (!swap)
        return kIOReturnUnsupported;
    if (at<uint32_t>(swap, kSwapDropReasons))
        return kIOReturnUnsupported;
#if NATIVE_GOP_IOMFB_ABI == 2
    if (fRelbufInfo && swap == fRelbufInfoSwap && swapID && at<uint32_t>(swap, kSwapID) == swapID) {
        fRelbufInfoSwap = nullptr;
        // QuartzCore may wait for this callback. Use the latch if PianoDpu observed one, or the
        // release time for a copy or reshow. The type-3 presentation timestamp is independent.
        const uint64_t releaseTime = absoluteLatch ? absoluteLatch : mach_absolute_time();
        (void)iomfbRelbufInfoDispatch(this, swapID, releaseTime, releaseTime);
    }
#endif
    if (fFrameInfoMode) {
        if (!presented) {   // not flipped (copied, re-shown, undrawn): no time is made up, the consumer keeps its last reference
            ++fFrameInfoStats.unstamped;
            return kIOReturnNotReady;
        }
        if (!fFrameInfoStats.stamped++)
            GOPLOG("frame info: first swap reported with its latch (swap %u)\n", swapID);
    }
    SwapInfo *info = fSwapInfo.next();
    *info = {swapID, {fFrameInfoMode ? presented : at<uint64_t>(this, kSwapInfoTime), 0,
                     at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
    if (gopswapinfo::held<NATIVE_GOP_IOMFB_ABI>(this)) {
        const bool dropped = fSwapInfo.hold();
        if (!fExternal) {
            __atomic_add_fetch(&gSwapInfoStats.held, 1, __ATOMIC_RELAXED);
            if (dropped)
                __atomic_add_fetch(&gSwapInfoStats.dropped, 1, __ATOMIC_RELAXED);
        }
        return kIOReturnSuccess;
    }
    flushSwapInfo_gated();
    iomfbSwapInfoDispatch(this, info);
    if (!fExternal)
        __atomic_add_fetch(&gSwapInfoStats.dispatched, 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay::do_swap_info_notify_gated: the request's async result is the mask, the swap ID and the words it asks for.
IOReturn NativeGopDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    if (!presentationOnline())
        return kIOReturnOffline;
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    const uint32_t mask = at<uint32_t>(request, kNotifyMask);
    const uint64_t last = at<uint64_t>(request, kNotifyLastTime);
    if (fFrameInfoMode && !(mask & gopframeinfo::kTags))
        return kIOReturnSuccess;
    // A merged job may return several requests with one measured edge.
    // Only feed advancing times to the heartbeat.
    if (fFrameInfoMode && info->words[0] <= last) {
        ++fFrameInfoStats.notAdvancing;
        return kIOReturnSuccess;
    }
    auto &reference = at<io_user_reference_t>(request, kNotifyAsyncReference);
    if (fFrameInfoMode && !gopframeinfo::hasAsyncPort(reference)) {
        ++fFrameInfoStats.noPort;
        return kIOReturnSuccess;
    }
    const auto packet = gopframeinfo::pack(mask, info->swapID, info->words[0], last,
                                           info->words[2], info->words[3], info->words[4]);
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    io_user_reference_t args[2 + 2 * gopframeinfo::kCount];
    for (unsigned i = 0; i < packet.count; ++i)
        args[i] = packet.args[i];
    const IOReturn result = userClientSendAsyncResult(&reference, kIOReturnSuccess, args, packet.count, kIOUserNotifyOptionCanDrop);
    if (fFrameInfoMode) {
        ++fFrameInfoStats.packets;
        auto &delivery = fSwapTimeline->accounting.delivery;
        uint64_t elapsed = 0;
        if (result != kIOReturnSuccess) {
            ++fFrameInfoStats.sendErrors;
            absolutetime_to_nanoseconds(mach_absolute_time() - delivery.start, &elapsed);
        }
        delivery.sent(fFrameInfoStats.packets, result == kIOReturnSuccess, elapsed);
    }
    return result;
}
IOReturn NativeGopDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool NativeGopDisplay::are_timings_enabled() const {return false;}

// UniXNU-piano (2026-11-11): the display's nub, here so the native collection needs no other display kext. IOMobileFramebuffer.framework
// counts the DisplayPortCount of the AppleParavirtGPU services (it matches the class name) when an /arm-io node is compatible
// "paravirtualizedgraphics,gpu" (make-piano-adt.py's /arm-io/gop-display). One display port, as the VM-era nub (UPSTREAM); two with
// D6's arguments.
class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
    bool fDpHead = false;
    IOService *fDpDpu = nullptr;
public:
    using IOService::callPlatformFunction;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    // D6 (piano-dp-fake, DpFake.h): a second display port for NativeGopDisplay's second instance, so WindowServer waits for both.
    const bool fake = fakeFromBootArgs().armed;
    fDpHead = physicalDpFromBootArgs();
    setProperty("DisplayPortCount", fake || fDpHead ? 2ULL : 1ULL, 32);
    registerService();
    IOLog("NativeGopDisplay: AppleParavirtGPU nub on %s, %s\n", provider->getName(),
          fake ? "2 display ports (piano-dp-fake: the second is D6's RAM-backed test display)" :
          fDpHead ? "2 display ports (USB-C DisplayPort)" : "1 display port");
    return true;
}

void AppleParavirtGPU::free()
{
    OSSafeReleaseNULL(fDpDpu);
    IOService::free();
}

// Physical head queries and hotplug subscriptions are forwarded to PianoDpu.
IOReturn AppleParavirtGPU::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    using namespace pianodpd;
    const bool watch = name && name->isEqualTo(kHeadWatchFunction);
    if (!fDpHead || !name || (!watch && !name->isEqualTo(kHeadFunction)))
        return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);

    auto *request = static_cast<Request *>(p1);
    if (!watch && (!request || !valid(*request) || request->action != pianodpd::Action::query))
        return kIOReturnBadArgument;
    auto *dpu = __atomic_load_n(&fDpDpu, __ATOMIC_ACQUIRE);
    if (!dpu) {
        OSDictionary *matching = IOService::serviceMatching(kPianoDpuServiceClass);
        if (matching) {
            auto *found = IOService::copyMatchingService(matching);
            matching->release();
            if (found) {
                if (__atomic_compare_exchange_n(&fDpDpu, &dpu, found, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    dpu = found;
                else
                    found->release();
            }
        }
    }
    if (watch)
        return dpu ? dpu->callPlatformFunction(kHeadWatchFunction, false, p1, p2, nullptr, nullptr) : kIOReturnNotReady;
    request->head = {};
    request->result = Result::offline;
    if (!dpu)
        return kIOReturnSuccess;
    const IOReturn status = dpu->callPlatformFunction(kScanoutFunction, false, request, p2, nullptr, nullptr);
    if (status == kIOReturnUnsupported)
        return kIOReturnSuccess;
    if (status == kIOReturnSuccess && !gopdp::publishable(request->head)) {
        request->head = {};
        request->result = Result::offline;
    }
    return status;
}
