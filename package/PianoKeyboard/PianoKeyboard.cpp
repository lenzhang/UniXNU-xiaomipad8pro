// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoKeyboard: the official Xiaomi Pad 8 Pro keyboard cover (pogo pins; keyboard, consumer keys, touchpad) for macOS 27 on piano
// (SM8750), native at EL1. The cover talks to a Nanosic WN8030 MCU on the tablet (Wn8030Piano.h): I2C client 0x4c on i2c@a98000
// (QUP1 SE6, pins gpio56 SDA / gpio57 SCL), interrupt/data gpio97 (rising edge per frame), reset gpio188 and sleep gpio3 (both active
// low), status gpio95, supplies vreg_l11b_1p8 (vddio) and vreg_l14b_3p3 (dvdd) (boot DT keyboard@4c, nanosic,wn8030-piano). The MCU
// runs from RAM: its boot ROM takes MCU_Upgrade.bin (the stock 303 image, staged by tooling/k27/build-native-piano-keyboard.sh, never
// committed) at every power-up.
//
// One kernel thread does everything, in steps (each logs "PianoKeyboard: step N ..." before it touches anything):
//   1 survey     read only: the six pins' TLMM registers and levels, the hall sensor (gpio80), the two rails' cmd-db addresses,
//                the apps RSC id
//   2 pins       reset and sleep driven low (asserted); the bus pins, gpio97 and gpio95 GPIO inputs
//   3 rails      RPMh active votes through the apps RSC (DRV 2, an idle active TCS): L11B 1.8 V, then L14B 3.3 V (mode, mV, enable),
//                each with PianoA830's DRV-2 owner word held (tag 'KBRD'; a wait for another owner is logged)
//   4 power-on   the bus released to its pull-ups, reset released after 2 ms, 500 ms for the boot ROM, sleep released, 50 ms;
//                boot ROM id 0xc8 in state 0
//   5 firmware   the image's header (state 1), its 101 data blocks (3 ms after each write), verify (state 3), boot
//   6 serving    gpio97 rising for WN8030 frames, both gpio80 edges for the lid. Read the MCU on
//                events and drain in bounded bursts. Wait on one generation for GPIO97, GPIO80 and GPIO95.
// The I2C bus is driven in software (BitI2c.h); the QUP engine is not touched.
//
// The hall sensor: Ubuntu's gpio-keys switch-lid on TLMM gpio80 (GPIO_ACTIVE_LOW: low = cover closed), separate from the MCU's
// connected bit. The shared TLMM summary only wakes the awake worker. Sleep keeps gpio95's existing latch.
//
// Boot arguments (default: native HID devices):
//   piano-keyboard=0            disable the driver
//   piano-keyboard=2            keyboard, consumer control and touchpad HID devices
//   piano-keyboard-stop=N       stop before step N (2: the read-only survey alone)
//   piano-keyboard-halfbit=US   I2C half-bit time (default 2 us; 1..50)        piano-keyboard-poll=MS  edge polling (default 4)
//   piano-keyboard-rails=0      no RPMh votes (the rails as the boot stages left them)
//   piano-keyboard-touchpad=V   the touchpad command's value on attach (default 1; 2: not sent)
//   piano-keyboard-backlight=P  backlight 0..100 sent on attach (default 50: a visible sign that commands reach the cover; >100 none)
//   piano-keyboard-auth=1       answer the cover's authentication to its end (CoverAuth.h): init, offline s3t1 and the token, which the
//                               tablet's own devauth application makes (PianoDevauth.h; started by the first request). 0: requests
//                               are counted and not answered. Default 1, or the unit pack's /chosen/piano-cover-auth
//   piano-keyboard-mouse=0      ignore the MCU's own mouse reports (ID 2; used only while no touchpad report has been seen)
// The touchpad (Wn8030Piano.h Pointer, HidDescriptors.h makeTouchpadDescriptor):
//   piano-keyboard-dpi=N        the pointer resolution declared to macOS, counts per inch (default 400; the pad sends 865 per inch of
//                               finger travel with divide 1, so 400 is 2.2 times a mouse's travel; lower = faster; 120..4000)
//   piano-keyboard-divide=D     touchpad counts per pointer count (default 1)
//   piano-keyboard-scroll=C     touchpad counts of finger travel per wheel count (default 5: ~0.15 mm; higher = slower scrolling)
//   piano-keyboard-scroll-res=R the scroll resolution declared to macOS, counts per inch (default 90; 0: none, macOS's 9)
//   piano-keyboard-scroll-invert=1  scroll against macOS's natural setting (default 0: as a Mac trackpad, content follows fingers)
//   piano-keyboard-gestures=1   three-finger swipes as Control + arrow (Mission Control, App Expose, Spaces); default 1
//   piano-keyboard-tap=0        no tap-to-click (default 1: one finger left, two right, three middle; no drag lock)
//   piano-keyboard-typing=MS    ignore touches that start within MS of a key going down (default 250; 0 off)
//   piano-keyboard-resting=0    count a thumb resting in the pad's bottom fifth (default 1: one that came down there and lies still
//                               beside a finger is not counted, so a press with it is a left click and one finger's motion is not a
//                               scroll; 2026-11-12, decided once per contact since W-582)
//   piano-keyboard-tap-ms=MS    the longest tap (default 220; 180 before 2026-11-12)   piano-keyboard-tap-travel=C  its travel in X
//                               counts (default 150, ~4.4 mm; 85 before)
//   piano-keyboard-tap-veto=0   send a tap even while a finger is on the touch screen (default 1: dropped, PianoTouchClient.h)
//   piano-keyboard-invert=B     bit 0 X, bit 1 Y
// The backlight and polling:
//   piano-keyboard-backlight=P  keyboard backlight 0..100 on attach (default 0: off; over 100: not sent); the cover's
//                               keyboard-brightness keys (consumer 0x79/0x7a/0x7c), if it sends them, step it by 10
//   piano-keyboard-backlight-idle=S  backlight off after S s without a key or touch, back at the next (default 0: never)
//   piano-keyboard-poll=MS      the latch poll while reports flow (default 4)       piano-keyboard-idle-poll=MS  idle (default 30)
//   piano-keyboard-slow-poll=MS detached or closed (default 200); poll only when the corresponding interrupt is unavailable
// Other drivers can watch (IORegistry properties of this service, each change also a kIOMessageServicePropertyChange):
//   piano-keyboard-attached  0/1 connected with a usable pogo link      piano-keyboard-hall    0 closed / 1 open (gpio80)
//   piano-keyboard-link      ok / failed (pogo error) / detached. Both link and attached are absent until the first report.
//   piano-keyboard-retry-count  link-recovery cycles started (0x43 pogo error while the display is lit)
//   piano-keyboard-status    0/1 gpio95 (the MCU's status / wake request line, both edges awake)
//   piano-keyboard-changes   a counter of those changes
// The panel's brightness keys: with piano-backlight-keys=1 the cover's consumer 0x6F/0x70 and Right Ctrl + 1 / 2 step PianoBacklight
// (package/PianoBacklight/PianoBacklightClient.h); the reports still go to macOS.
//   piano-keyboard-fnrow=1      Right Ctrl + 1..0 - = are F1..F12 (Wn8030Piano.h Keys; default 1, 0 keeps the raw row)
//   piano-keyboard-hall=0       do not read gpio80 at all
//   piano-keyboard-hall-sim=1   machdep.piano_keyboard_hall_sim (root writes 0 closed, 1 open, -1 the sensor): a test's cover
//                               (HallSim.h), accepted and published like gpio80's; a system wake gives the cover back to the
//                               sensor. Also machdep.piano_keyboard_touch_inject (CoverInject.h): a script of touches, played as
//                               the touchpad's reports, with or without a cover. Default 0: neither sysctl exists
//   piano-keyboard-lid=1        tell IOPMrootDomain the hall state (kIOPMClamshellClosed/Opened), with clamshell sleep disabled
//                               first (kIOPMDisableClamshell); =2 the same with clamshell sleep allowed (kIOPMEnableClamshell).
//                               Default 0: nothing is sent (native sleep is untested and could hang)
// Power (docs/policy.md 5.4, docs/power.md 4; CoverPower.h, host-tested):
//   piano-keyboard-lid-drop=1   key and touchpad reports dropped while the hall sensor reads closed (Linux's input-off-while-
//                               closed; everything released at the closing). Default 1
//   piano-keyboard-blank=1      the MCU's power follows the display (NativeGopDisplay's piano-display-power): off -> 0x25 = 0 and
//                               the sleep line asserted, no keep-alive, no frame read; on -> the sleep line released, gpio97
//                               awaited, frames drained, 0x25 = 1, LEDs and backlight; gpio95 rising while blanked wakes the MCU
//                               early when the display may wake now (PianoPolicy's answer, else cover open and attached). A system
//                               sleep blanks too; its wake unblanks only with the display on or not known. At the off, and at a system
//                               sleep, a detach or a closing cover, everything held is released to macOS as Origin::driver: delivered,
//                               never a user-activity tickle (releaseAll; 2026-12-10, a dark display must stay dark). Default 1
//   With PianoPolicy, piano-keyboard-lid stays 0 (PianoPolicy tells IOPMrootDomain the clamshell; this driver keeps publishing the
//   hall, the attach bit and gpio95 with a message per change).
// System sleep: in the power tree; off parks the serving thread (no I2C; with piano-keyboard-blank=1 the MCU blanked first), masks
// all awake pins, and sets gpio95's latch for k27 0062's keyboard wake (bit 16) only when an acting PianoPolicy
// says so ("piano-policy-keyboard-wake"), else by the own rule (attached, the cover not read closed); on clears gpio95's latch,
// puts its INTR_CFG back as found, reads the hall again and serves on. Never gpio97 as a wake.
// machdep.piano_keyboard_auth (read only) says where the authentication stands and when the last key came: a cover without a touchpad
// that gets no token stops sending keys (docs/drivers/keyboard.md, issue 28).
// Not done: the backlight/mic LED beyond the boot arguments.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <PianoGpuBoost.h>   // the trackpad's floor before HID delivery (Pointer::gpuBoost), the per-report hint for keys and a mouse
extern "C" void piano_dpu_display_input(void);   // PianoDpu: input ends a still picture's lower rate
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include "Wn8030Piano.h"
#include "BitI2c.h"
#include "HidDescriptors.h"
#include "CoverHid.h"
#include "CoverAttach.h"
#include "TrackpadDelivery.h"
#include "CmdDb.h"
#include "HallSim.h"                                 // machdep.piano_keyboard_hall_sim (piano-keyboard-hall-sim=1)
#include "CoverInject.h"                             // machdep.piano_keyboard_touch_inject (the same argument)
#include "CoverPower.h"                              // the closed-cover gate, gpio95's sleep latch, the MCU following the display
#include "CoverIrq.h"
#include "CoverAuth.h"                                // the cover's authentication rounds
#include "PianoDevauth.h"                            // their token, from the tablet's own devauth application
#include <PianoRpmhVote.h>                           // the rails' votes through the kernel (k27 0205)
#include "../PianoBacklight/PianoBacklightClient.h"  // the panel's brightness keys (piano-backlight-keys=1)
#include "../PianoTouch/PianoTouchClient.h"          // the touch screen's last contact: a cover tap during a screen touch is dropped
#include <IOKit/IOMessage.h>
#include <libkern/c++/OSBoolean.h>
#include <PianoPowerContract.h>
#include <PianoDisplayFollow.h>
#include <PianoPerfInput.h>   // the input boost's event to PianoThermal (2026-11-22)
#include <PianoHidActivity.h>   // the user-activity tickle after a report macOS took: HIDIdleTime, the display's sleep clock (ledger 25)
namespace { pianoperf::InputNotifier gPerfInput; }   // PianoThermal's input boost (PianoPerfInput.h)

using namespace pianokeyboard;

SYSCTL_DECL(_machdep);

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last step reached, negative when it failed there.
volatile int32_t piano_keyboard_stage = 0;
// The MCU image, from out/native-kexts/PianoKeyboard/gen/PianoKeyboardFirmware.c (size 0 when built without it).
extern const uint8_t piano_keyboard_firmware[];
extern const uint64_t piano_keyboard_firmware_size;
}

namespace {

struct Args {
  uint32_t level, stop, halfUs, pollMs, rails, touchpad, backlight, tap, invert, divide, mouse, auth, fnrow, hall, lid;
  uint32_t hallPull, hallActiveLow, hallTrace, hallSim;
  uint32_t dpi, scrollRes, scroll, scrollInvert, gestures, mt, typing, backlightIdle, idlePoll, slowPoll;
  uint32_t blank, lidDrop, resting, tapMs, tapTravel, tapVeto;
  uint32_t hall2;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

// The cover's tap veto (Wn8030Piano.h PointerConfig::tapVeto, piano-keyboard-tap-veto=1): a finger on the touch screen during the tap
// or just before it (PianoTouchClient.h): the screen's touch showing through on the pad, not a tap of its own.
bool screenVeto(void *, uint32_t tapMs) { return pianotouch::screenTouchedDuring(tapMs); }

// The unit pack carries the cover's compatibility policy in /chosen.
uint32_t coverAuthFromDeviceTree()
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen) return 1;
  OSData *policy = OSDynamicCast(OSData, chosen->getProperty("piano-cover-auth"));
  const bool enabled = !policy || (policy->getLength() == 1 && *static_cast<const uint8_t *>(policy->getBytesNoCopy()) == 1);
  chosen->release();
  return enabled;
}

void readArgs()
{
  gArgs.level = bootArg("piano-keyboard", pianoboot::kDefaultKeyboardLevel);
  gArgs.stop = bootArg("piano-keyboard-stop", 0);
  gArgs.halfUs = clampArg(bootArg("piano-keyboard-halfbit", 2), 1, 50);
  gArgs.pollMs = clampArg(bootArg("piano-keyboard-poll", 4), 1, 50);
  gArgs.rails = bootArg("piano-keyboard-rails", 1);
  gArgs.touchpad = bootArg("piano-keyboard-touchpad", 1);
  gArgs.backlight = bootArg("piano-keyboard-backlight", 50);
  gArgs.tap = bootArg("piano-keyboard-tap", 1);
  gArgs.invert = bootArg("piano-keyboard-invert", 0);
  gArgs.divide = clampArg(bootArg("piano-keyboard-divide", 1), 1, 16);
  gArgs.mouse = bootArg("piano-keyboard-mouse", 1);
  gArgs.auth = bootArg("piano-keyboard-auth", coverAuthFromDeviceTree()) == 1;
  gArgs.fnrow = bootArg("piano-keyboard-fnrow", 1);
  gArgs.hall = bootArg("piano-keyboard-hall", 1);
  gArgs.lid = bootArg("piano-keyboard-lid", 0);
  gArgs.hallPull = bootArg("piano-keyboard-hall-pull", 0);
  if (gArgs.hallPull != 1 && gArgs.hallPull != 3) gArgs.hallPull = 0; // 0: preserve DT, 1: down, 3: up
  gArgs.hallActiveLow = bootArg("piano-keyboard-hall-active-low", 1) ? 1 : 0;
  gArgs.hallTrace = bootArg("piano-keyboard-hall-trace", 0);
  gArgs.hallSim = bootArg("piano-keyboard-hall-sim", 0) == 1 ? 1 : 0;
  gArgs.hall2 = bootArg("piano-keyboard-hall2", 0) == 1 ? 1 : 0;   // the table hall's read-only survey (gpio11)
  gArgs.dpi = touchpadDpi(bootArg("piano-keyboard-dpi", kTouchpadDpi));
  gArgs.scrollRes = touchpadScrollResolution(bootArg("piano-keyboard-scroll-res", kTouchpadScrollResolution));
  gArgs.scroll = clampArg(bootArg("piano-keyboard-scroll", 5), 1, 200);
  gArgs.scrollInvert = bootArg("piano-keyboard-scroll-invert", 0);
  gArgs.gestures = bootArg("piano-keyboard-gestures", 1);
  gArgs.mt = bootArg("piano-keyboard-mt", 1);   // the multitouch route (Wn8030Piano.h CoverMt): 0 is the plain wheel fallback
  gArgs.typing = clampArg(bootArg("piano-keyboard-typing", 250), 0, 2000);
  gArgs.resting = bootArg("piano-keyboard-resting", 1);
  gArgs.tapMs = clampArg(bootArg("piano-keyboard-tap-ms", 220), 50, 1000);
  gArgs.tapTravel = clampArg(bootArg("piano-keyboard-tap-travel", 150), 10, 2000);
  gArgs.tapVeto = bootArg("piano-keyboard-tap-veto", 1);
  gArgs.backlightIdle = clampArg(bootArg("piano-keyboard-backlight-idle", 30), 0, 3600);
  gArgs.idlePoll = clampArg(bootArg("piano-keyboard-idle-poll", 30), 1, 200);
  gArgs.slowPoll = clampArg(bootArg("piano-keyboard-slow-poll", 200), 10, 1000);

  gArgs.blank = bootArg("piano-keyboard-blank", 1);
  gArgs.lidDrop = bootArg("piano-keyboard-lid-drop", 1);
}

// The touchpad's report descriptor with the declared resolutions of the boot arguments (made in start()).
TouchpadDescriptor gTouchpad = kTouchpadDefault;

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoKeyboard: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_keyboard_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at step" : "step", value < 0 ? -value : value, what);
}

const char *hex(const uint8_t *p, unsigned n, char *out, size_t size)
{
  size_t used = 0;
  out[0] = 0;
  for (unsigned i = 0; i < n && used + 3 < size; ++i) used += size_t(snprintf(out + used, size - used, "%s%02x", i ? " " : "", p[i]));
  return out;
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// machdep.piano_keyboard_hall_sim (piano-keyboard-hall-sim=1 only): HallSim.h under a lock (the sysctl writer, the serving thread).
HallSim gHallSim;
CoverIrq *gHallWake = nullptr;
IOLock *gHallSimLock = nullptr;
volatile uint32_t gHallPresent = 0;   // gpio80 is read (surveyHall): a simulation needs the hall logic running
struct sysctl_oid gOidHallSim;

const char *coverName(int level) { return level < 0 ? "the sensor" : level ? "open" : "closed"; }

// Reads the requested state (-1 the sensor, 0 closed, 1 open); a root write sets it, the serving thread applies it at its next pass.
int sysctlHallSim(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  IOLockLock(gHallSimLock);
  int v = gHallSim.requested;
  IOLockUnlock(gHallSimLock);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  IOLockLock(gHallSimLock);
  const HallSimSet r = gHallSim.set(gArgs.hallSim != 0, __atomic_load_n(&gHallPresent, __ATOMIC_ACQUIRE) != 0, v);
  const uint32_t sets = gHallSim.sets, refused = gHallSim.refused;
  IOLockUnlock(gHallSimLock);
  if (r == HallSimSet::ok) {
    gHallWake->kick();
    note("hall sim %u: cover %s requested (machdep.piano_keyboard_hall_sim): applied at the serving thread's next pass", sets,
         coverName(v));
    return 0;
  }
  note("hall sim: value %d %s (%u refused)", v, hallSimSetName(r), refused);
  return r == HallSimSet::off ? EPERM : r == HallSimSet::noSensor ? ENODEV : EINVAL;
}

void registerHallSim()
{
  gHallSimLock = IOLockAlloc();
  if (!gHallSimLock) {
    note("piano-keyboard-hall-sim=1: no lock: machdep.piano_keyboard_hall_sim not registered");
    return;
  }
  // Filled in at run time rather than by SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e.
  gOidHallSim.oid_parent = &sysctl__machdep_children;
  gOidHallSim.oid_number = OID_AUTO;
  gOidHallSim.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidHallSim.oid_arg1 = nullptr;
  gOidHallSim.oid_arg2 = 0;
  gOidHallSim.oid_name = "piano_keyboard_hall_sim";
  gOidHallSim.oid_handler = sysctlHallSim;
  gOidHallSim.oid_fmt = "I";
  gOidHallSim.oid_descr = "PianoKeyboard: a simulated cover (0 closed, 1 open, -1 the sensor; root, piano-keyboard-hall-sim=1)";
  gOidHallSim.oid_version = SYSCTL_OID_VERSION;
  gOidHallSim.oid_refcnt = 0;
  sysctl_register_oid(&gOidHallSim);
  note("piano-keyboard-hall-sim=1: machdep.piano_keyboard_hall_sim registered (root writes 0 closed, 1 open, -1 the sensor): a "
       "test's cover, published like gpio80's; a system wake gives the cover back to the sensor");
}

// machdep.piano_keyboard_touch_inject (piano-keyboard-hall-sim=1 only): CoverInject.h's script, parsed by the writer under the lock, taken by
// the serving thread. A read answers with the scripts taken and whether one is being played.
pianotouch::InjectScript gTouchScript;
uint32_t gTouchScripts = 0;
volatile uint32_t gTouchScriptsTaken = 0, gTouchPlaying = 0;
IOLock *gTouchScriptLock = nullptr;
struct sysctl_oid gOidTouchScript;

int sysctlTouchScript(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char line[64];
  snprintf(line, sizeof line, "scripts=%u playing=%u", __atomic_load_n(&gTouchScriptsTaken, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gTouchPlaying, __ATOMIC_ACQUIRE));
  int e = SYSCTL_OUT(req, line, strlen(line) + 1);
  if (e || !req->newptr) return e;
  const size_t length = req->newlen;
  if (!length || length >= pianotouch::kInjectMaxText) return EINVAL;
  char *text = static_cast<char *>(IOMallocZeroData(pianotouch::kInjectMaxText));
  if (!text) return ENOMEM;
  e = SYSCTL_IN(req, text, length);
  unsigned error = 0;
  if (!e) {
    IOLockLock(gTouchScriptLock);
    error = coverInjectParse(text, unsigned(length), gTouchScript);
    if (error) gTouchScript.count = gTouchScript.totalMs = 0;
    else ++gTouchScripts;
    IOLockUnlock(gTouchScriptLock);
    if (error) e = EINVAL;
    else gHallWake->kick();
  }
  IOFreeData(text, pianotouch::kInjectMaxText);
  if (error) note("touch inject: refused at character %u", error);
  return e;
}

void registerTouchScript()
{
  gTouchScriptLock = IOLockAlloc();
  if (!gTouchScriptLock) return;
  gOidTouchScript.oid_parent = &sysctl__machdep_children;   // filled in at run time as gOidHallSim is
  gOidTouchScript.oid_number = OID_AUTO;
  gOidTouchScript.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidTouchScript.oid_name = "piano_keyboard_touch_inject";
  gOidTouchScript.oid_handler = sysctlTouchScript;
  gOidTouchScript.oid_fmt = "A";
  gOidTouchScript.oid_descr = "PianoKeyboard: touchpad reports from a script (CoverInject.h; root, piano-keyboard-hall-sim=1)";
  gOidTouchScript.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidTouchScript);
}

// What a report about a cover that stopped typing needs, in one line of machdep.piano_keyboard_auth: the serving thread's copy, so a
// reader never touches the driver's own state. No UID, challenge or token is in it.
struct AuthLog {
  bool on, attached, running;
  CoverAuth::Counters count;
  CoverAuth::Stage stage;
  uint8_t lastValue;
  uint32_t keys, touches, accel;
  uint64_t attachMs, requestMs, tokenMs, keyMs, accelMs;   // nowMs() times, 0: never
};
AuthLog gAuthLog;
IOLock *gAuthLogLock = nullptr;
struct sysctl_oid gOidAuth;

// Seconds since a time, -1 for never.
int ageS(uint64_t now, uint64_t then) { return !then ? -1 : now < then ? 0 : int((now - then) / 1000); }

unsigned authText(const AuthLog &a, uint64_t now, char *out, size_t size)
{
  const pianodevauth::Status d = pianodevauth::status();
  const int n = snprintf(out, size,
      "auth=%u cover=%u running=%u attached_s=%d requests=%u first=%u unanswered=%u last_value=%#x request_s=%d inits=%u challenges=%u "
      "tokens=%u failed=%u stale=%u stage=\"%s\" token_s=%d keys=%u key_s=%d touches=%u accel=%u accel_s=%d service=\"%s\" step=%s rc=%d "
      "failed_step=%u result=%d scm=%d bridges=%d image=%u callbacks=%u rpmb_reads=%u rpmb_writes_refused=%u rpmb_errors=%u token_ms=%u "
      "queues=%u parked=%u abandoned=%u",
      a.on, a.attached, a.running, ageS(now, a.attachMs), a.count.requests, a.count.first, a.count.unanswered, a.lastValue,
      ageS(now, a.requestMs), a.count.inits, a.count.challenges, a.count.tokens, a.count.failed, a.count.stale, authStageName(a.stage),
      ageS(now, a.tokenMs), a.keys, ageS(now, a.keyMs), a.touches, a.accel, ageS(now, a.accelMs), authServiceName(d.state),
      pianodevauth::stepName(d.step), d.rc, d.failedStep, d.result, d.scm, d.bridges, d.imageBytes, d.callbacks, d.rpmbReads, d.rpmbWrites,
      d.rpmbErrors, d.lastMs, d.queues, d.parked, d.abandoned);
  return n < 0 ? 0 : size_t(n) < size ? unsigned(n) : unsigned(size - 1);
}

int sysctlAuth(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  IOLockLock(gAuthLogLock);
  const AuthLog a = gAuthLog;
  IOLockUnlock(gAuthLogLock);
  char text[900];
  const unsigned n = authText(a, nowMs(), text, sizeof text);
  return SYSCTL_OUT(req, text, n + 1);
}

void registerAuthLog()
{
  gAuthLogLock = IOLockAlloc();
  if (!gAuthLogLock) return;
  gOidAuth.oid_parent = &sysctl__machdep_children;   // filled in at run time as gOidHallSim is
  gOidAuth.oid_number = OID_AUTO;
  gOidAuth.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidAuth.oid_name = "piano_keyboard_auth";
  gOidAuth.oid_handler = sysctlAuth;
  gOidAuth.oid_fmt = "A";
  gOidAuth.oid_descr = "PianoKeyboard: the cover's authentication, its last key and its token service";
  gOidAuth.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidAuth);
}

// Explicit ldr/str, as PianoDwc3 does; a barrier after each store, so a bus line has moved before the half-bit wait starts.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(a) : "memory"); }

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  OSSafeReleaseNULL(r.map);
  r.va = 0;
}

// ------------------------------------------------------------------------------------------------------------- the pins (TLMM)
// TLMM (DT pinctrl@f100000, qcom,sm8750-tlmm): pin n at n * 0x1000: CTL (pull 1:0 (1 down, 3 up), function 5:2, drive 8:6, output
// enable 9, eGPIO present 11 / enable 12), IO (bit 0 in, bit 1 out), INTR_CFG (bit 0 enable, 1 polarity, 3:2 detection (1 edge),
// 4 raw status, 10:8 target), INTR_STATUS (bit 0, cleared with 0). An eGPIO-capable pin is claimed for this processor (bit 12), as
// Linux does when it selects a function (Project-SunUEFI PianoPogoBoard.c, pinctrl-sm8750 as its spec).
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kCtl = 0x0, kIo = 0x4, kIntrCfg = 0x8, kIntrStatus = 0xc;
constexpr uint32_t kPullDown = 1, kPullUp = 3, kOe = 1u << 9, kEgpioPresent = 1u << 11, kEgpioEnable = 1u << 12;

enum PinIndex : unsigned { kSda, kScl, kReset, kSleep, kIrq, kStatus, kPins };
struct Pin {
  const char *name;
  unsigned gpio;
  Region page;
  uint32_t ctl, io, intrCfg;   // as found
};
Pin gPin[kPins] = {
  {"SDA", 56, {}, 0, 0, 0}, {"SCL", 57, {}, 0, 0, 0}, {"reset", 188, {}, 0, 0, 0},
  {"sleep", 3, {}, 0, 0, 0}, {"irq", 97, {}, 0, 0, 0}, {"status", 95, {}, 0, 0, 0},
};
// The hall sensor, read only: never configured, only its CTL/IO/INTR_CFG read.
Pin gHall = {"hall", 80, {}, 0, 0, 0};
// The cover's table hall (sns_oem_hall.json's .table_hall, interrupt 11), read only like the lid hall: a survey behind
// piano-keyboard-hall2=1, its edges logged next to gpio80's state (no behaviour change; no suppression rule until the polarity is recorded).
Pin gHall2 = {"table", 11, {}, 0, 0, 0};
uintptr_t pinVa(PinIndex p) { return gPin[p].page.va; }
uint32_t pinCfg(PinIndex p, uint32_t pull, bool output)
{
  const uint32_t found = gPin[p].ctl;
  return (found & ~(0x3ffu | kEgpioEnable)) | (found & kEgpioPresent ? kEgpioEnable : 0) | pull | (output ? kOe : 0);
}
bool level(PinIndex p) { return rd32(pinVa(p) + kIo) & 1; }
void drive(PinIndex p, bool high) { wr32(pinVa(p) + kIo, high ? 2u : 0u); }

// The bus lines: released = input with the pull-up, low = output enabled with the output value 0 (set once in step 2).
void lineSda(void *, bool release) { wr32(pinVa(kSda) + kCtl, pinCfg(kSda, kPullUp, !release)); }
void lineScl(void *, bool release) { wr32(pinVa(kScl) + kCtl, pinCfg(kScl, kPullUp, !release)); }
bool readSda(void *) { return level(kSda); }
bool readScl(void *) { return level(kScl); }
void delayUs(void *, unsigned us) { IODelay(us); }

// --------------------------------------------------------------------------------------------------------------- RPMh (rails)
// cmd-db at 0x81c60000 + 0x20000 (package/PianoPower/PianoAdsp.cpp, hardware-verified there) for the addresses; the votes go
// through the kernel's RPMh transport (PianoRpmhVote.h, k27 0205).
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbSize = 0x20000;
struct Rail {
  const char *name, *what;
  uint32_t mv, address;
};
Rail gRails[2] = {{"ldob11", "vreg_l11b_1p8 (vddio)", 1800, 0}, {"ldob14", "vreg_l14b_3p3 (dvdd)", 3296, 0}};

bool readRails()
{
  Region db = {};
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  bool ok = copy && mapRegion(db, kCmdDb, kCmdDbSize);
  if (ok) {
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
      const uint32_t w = rd32(db.va + i);
      memcpy(copy + i, &w, 4);
    }
    for (Rail &r : gRails) {
      const int rc = cmdDbFind(copy, kCmdDbSize, r.name, &r.address);
      note("cmd-db: %s (%s) %s %#x", r.name, r.what, rc ? "NOT FOUND, rc" : "at", rc ? unsigned(-rc) : r.address);
      ok = ok && !rc;
    }
  } else {
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
  }
  unmapRegion(db);
  if (copy) IOFreeData(copy, kCmdDbSize);
  return ok;
}

// Mode HPM, the set point, enable: one request.
bool vote(const Rail &r)
{
  const piano_rpmh_cmd cmds[3] = {{r.address + 8, 7, 1}, {r.address, r.mv, 1}, {r.address + 4, 1, 1}};
  const int rc = pianoRpmhVote(cmds, 3);
  note("rails: %s (%s) %u mV, mode 7, enable: %s (%d)", r.name, r.what, r.mv, pianoRpmhResult(rc), rc);
  return rc == 0;
}

}  // namespace

// --------------------------------------------------------------------------------------------------------------- the HID devices
// package/PianoInput's PianoHIDDevice pattern (an IOHIDDevice subclass, UPSTREAM) with what a device says about itself taken from
// HidDescriptors.h; setReport takes the keyboard's LED output report (Caps Lock goes to the MCU).
class PianoKeyboardHID : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoKeyboardHID)

public:
  Kind fKind = Kind::keyboard;
  void (*fLeds)(void *, uint8_t) = nullptr;
  void *fLedsContext = nullptr;
  // A report of the cover's that macOS took was the user's doing: send tickles IOHIDSystem through this, keys and trackpad pointer
  // reports alike (PianoHidActivity.h). releaseAll's reports are delivered through the same device without the tickle.
  pianohid::SystemUserActivity fActivity;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("I2C"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString(deviceInfo(fKind).product); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kProductId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x504b0000u | unsigned(fKind), 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usage, 32); }
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
};

OSDefineMetaClassAndStructors(PianoKeyboardHID, IOHIDDevice)

IOReturn PianoKeyboardHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const bool touchpad = fKind == Kind::touchpad;
  *descriptor = IOBufferMemoryDescriptor::withBytes(touchpad ? gTouchpad.bytes : kCoverKeyboardDescriptor,
                                                    touchpad ? gTouchpad.length : sizeof kCoverKeyboardDescriptor, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn PianoKeyboardHID::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  if (!report || reportType != kIOHIDReportTypeOutput || fKind != Kind::keyboard) return kIOReturnUnsupported;
  uint8_t bytes[2] = {0, 0};
  const IOByteCount length = report->readBytes(0, bytes, sizeof bytes);
  uint8_t leds;
  if (length >= 2 && bytes[0] == kIdKeyboard) leds = bytes[1];                         // the report with its ID
  else if (length == 1 && (options & 0xff) == kIdKeyboard) leds = bytes[0];            // the LED byte alone
  else return kIOReturnUnsupported;
  if (fLeds) fLeds(fLedsContext, leds);
  return kIOReturnSuccess;
}

// ------------------------------------------------------------------------------------------------ the multitouch device
// The cover trackpad as a trackpad of Apple's multitouch family (piano-keyboard-mt=1, Wn8030Piano.h CoverMt): MtHid.h's
// descriptor, identity and feature answers, the surface 9400 x 4200 (the 94 x 42 mm pad in 0.01 mm) and OUR location ID
// 'PKM' (the panel publishes no MT device since 2026-12-24; no real Apple trackpad is ever taken - the
// PianoCoverMultitouch personality in tooling/k27/kext/PianoKeyboard.json matches this location). AppleTopCaseHIDEventDriver's
// AppleMultitouchTrackpadHIDEventDriver takes it (V2 alone drops report 0x02; this subclass turns it into 0x31), builds an
// AppleMultitouchDevice from the answers, and the MultitouchHID plug-in turns CoverMt's frames into gestures (mt2 proved it).
class PianoKeyboardMT : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoKeyboardMT)

public:
  pianotouch::MtSurface fSurface = {kMtCoverSurfaceWidth, kMtCoverSurfaceHeight};   // the cover's, not MtHid.h's square family
  volatile uint8_t fAsked = 0;          // the report a setReport 0x01 asked about
  volatile uint32_t fGets = 0, fSets = 0, fUnknown = 0, fLogged = 0;
  // A finger that lands, lifts or moves in a frame macOS took is the user's doing: sendMt tickles IOHIDSystem through this
  // (PianoHidActivity.h). Its own limiter: this is a second device beside the trackpad's pointer device, which send tickles through its own.
  pianohid::SystemUserActivity fActivity;
  pianohid::ContactActivity<kMtFrameFingers> fContacts;   // sendMt's, on the serving thread
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  OSString *newTransportString() const override { return OSString::withCString("I2C"); }
  OSString *newManufacturerString() const override { return OSString::withCString("Apple Inc."); }
  OSString *newProductString() const override { return OSString::withCString("Piano Keyboard Cover Multitouch"); }
  OSString *newSerialNumberString() const override { return OSString::withCString("PianoKeyboardMT"); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(pianotouch::kMtVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(pianotouch::kMtProductId, 32); }
  OSNumber *newVersionNumber() const override { return OSNumber::withNumber(pianotouch::kMtVersion, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(kMtCoverLocationId, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x02, 32); }
};

OSDefineMetaClassAndStructors(PianoKeyboardMT, IOHIDDevice)

IOReturn PianoKeyboardMT::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  *descriptor = IOBufferMemoryDescriptor::withBytes(pianotouch::kMtDescriptor.bytes, pianotouch::kMtDescriptor.length,
                                                    kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// A feature (or any) report asked for: MtHid.h's answer with the cover's surface; a report this device does not have is
// answered with nothing (success), as the trackpads the answers come from do.
IOReturn PianoKeyboardMT::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  const uint8_t id = uint8_t(options & 0xff);
  uint8_t b[96];
  const unsigned n = pianotouch::mtFeature(id, fAsked, fSurface, b, sizeof b);
  const unsigned room = report ? unsigned(report->getLength()) : 0;
  if (report && n) report->writeBytes(0, b, n < room ? n : room);
  __atomic_add_fetch(&fGets, 1, __ATOMIC_RELAXED);
  if (!n) __atomic_add_fetch(&fUnknown, 1, __ATOMIC_RELAXED);
  if (__atomic_add_fetch(&fLogged, 1, __ATOMIC_RELAXED) <= 64)
    note("mt: getReport type %u id %#04x%s -> %u bytes (buffer %u)", unsigned(reportType), id,
         id == 0x01 ? (fAsked ? " (the size of the asked report)" : " (nothing asked)") : "", n, room);
  return kIOReturnSuccess;
}

IOReturn PianoKeyboardMT::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  const uint8_t id = uint8_t(options & 0xff);
  uint8_t b[8] = {};
  const unsigned len = report ? unsigned(report->getLength()) : 0;
  if (report) report->readBytes(0, b, len < sizeof b ? len : sizeof b);
  if (id == 0x01 && len >= 2) fAsked = b[1];
  __atomic_add_fetch(&fSets, 1, __ATOMIC_RELAXED);
  if (__atomic_add_fetch(&fLogged, 1, __ATOMIC_RELAXED) <= 64)
    note("mt: setReport type %u id %#04x, %u bytes: %02x %02x %02x %02x", unsigned(reportType), id, len, b[0], b[1], b[2], b[3]);
  return kIOReturnSuccess;
}

// --------------------------------------------------------------------------------------------------------------------- the service
class PianoKeyboard : public IOService {
  OSDeclareDefaultStructors(PianoKeyboard)

  PianoKeyboardHID *fHid[2] = {nullptr, nullptr};
  PianoKeyboardMT *fMtHid = nullptr;   // the multitouch device (piano-keyboard-mt=1)
  uint64_t fMtEpochMs = 0;             // the frames' timestamp epoch (publish)
  MtFrameClock fMtClock{};             // paces coalesced frames at >= 6 ms (TrackpadMT.h FrameClock)
  uint64_t mtElapsedMs(uint64_t now) const { return now > fMtEpochMs ? now - fMtEpochMs : 0; }
  uint32_t fMtSent = 0, fMtErrors = 0;
  IONotifier *fPublished = nullptr;
  BitI2c fBus;
  Pointer fPointer;
  TrackpadDelivery fDelivery;
  Keys fKeyFilter;
  Backlight fBacklight;
  PollPlan fPoll;
  uint8_t fLastKeys[kKeyboardBytes] = {kIdKeyboard};
  uint32_t fSwipesSent = 0;
  unsigned fWakeLogs = 0;
  CoverIrq fIrq{};
  uint32_t fIrqWakesAtMinute = 0;
  // the panel's brightness keys, the published state
  pianobacklight::KeyWatch fBrightness;
  uint32_t fStatusChanges = 0, fStateChanges = 0;
  uint8_t fFrame[kFrameBytes];
  uint8_t fWire[kDataWire];
  // serving state (the thread's own)
  bool fAttachKnown = false, fAttached = false, fTouchSeen = false, fEdgeSeen = false, fReadAgain = false, fCaps = false, fStatusLevel = false;
  uint8_t fAttachByte = 0;
  bool fAndroidAttachTrace = false;
  uint64_t fStartMs = 0, fLastReadMs = 0, fKeepaliveMs = 0, fLastTouchMs = 0, fWaitedMs = 0;
  uint32_t fTouchPauses = 0, fTouchPausesBusy = 0;
  uint32_t fReads = 0, fFrames = 0, fEmpty = 0, fReadErrors = 0, fBadFrames = 0, fEdges = 0, fCommands = 0, fCommandErrors = 0;
  uint32_t fKeys = 0, fConsumer = 0, fTouch = 0, fMouse = 0, fVendor = 0, fAccel = 0, fAuth = 0, fAttaches = 0, fSent = 0, fSendErrors = 0;
  uint32_t fKeyReports = 0;
  CoverAuth fRounds;                                          // the cover's authentication
  uint64_t fAttachMs = 0, fLastKeyMs = 0, fLastAccelMs = 0;   // for the log: when the cover came, its last key, its last sample
  uint32_t fConsecutiveErrors = 0, fLevelReads = 0, fIrqHigh = 0, fPolls = 0;
  uint32_t fAcks = 0, fStates = 0, fPointerSent = 0, fSumBad = 0;
  bool fIrqWasLow = false;   // gpio97 low at the last wakeup
  // The hall sensor (gpio80): accepted level (1 open, 0 closed; -1 not read) and pending confirmation.
  int fHall = -1;
  HallDebounce fHallDebounce;
  uint32_t fHallChanges = 0, fHallEdges = 0;
  uint64_t fHallNextMs = 0;
  bool fHallEdge = false;
  bool fLidSetup = false;
  // The table hall's survey (gpio11, piano-keyboard-hall2=1): its edge latch and the edges seen (logged, nothing published).
  bool fHall2Edge = false;
  uint32_t fHall2Edges = 0;
  // machdep.piano_keyboard_touch_inject: the script being played (the next report's time, 0 none)
  uint32_t fScriptSeen = 0;
  uint64_t fScriptStartMs = 0, fScriptDueMs = 0;
  // the LED request from IOHIDFamily's side
  volatile uint32_t fLedRequests = 0, fLedWanted = 0;
  uint32_t fLedSeen = 0;
  // power (CoverPower.h): the closed-cover gate, the MCU following the display, PianoPolicy's and NativeGopDisplay's services
  InputGate fGate;
  CoverPower fCover;
  CoverAttach fSession;
  IOService *fPolicy = nullptr, *fDisplay = nullptr;   // found by class, kept (kexts of the collection never unload)
  IONotifier *fDisplayInterest = nullptr, *fPanelPublished = nullptr;
  volatile uint32_t fDisplayChanged = 0;
  uint64_t fPolicyLookupMs = 0, fDisplayReadMs = 0;
  // system sleep: the serving thread parks between kOff and kOn
  IOLock *fSleepLock = nullptr;
  volatile bool fServing = false;
  bool fSleepWanted = false, fParked = false;
  uint32_t fSleeps = 0, fStatusCfg = 0;

  static void threadMain(void *self, wait_result_t);
  static bool eventServicePublished(void *target, void *refCon, IOService *service, IONotifier *notifier);
  static void ledRequest(void *self, uint8_t leds);
  bool step(int32_t n, const char *what);
  void run();
  void survey();
  bool setupPins();
  bool setupRails();
  bool powerOn();
  bool loadFirmware();
  void armIrq();
  bool publish();
  void serve();
  bool readFrame();
  void dispatch(const Report &r);
  void touched(const uint8_t *report, uint64_t now);
  void liftTick(uint64_t now);
  void coverAttached(uint8_t state);
  bool sendAttachCommands(int light, uint8_t state, const char **attachQuery = nullptr);
  bool sendCommand(const Command &cmd, bool log = false);
  bool sendCommand(uint8_t cmd, uint8_t value, const char *what) { return sendCommand({cmd, value, what}); }
  void authMessage(Vendor v, const Report &r);
  void authDo(CoverAuth::Do what);
  void authTick(uint64_t now);
  void authLog();
  static void authWake(void *self);
  IOReturn send(Kind kind, const uint8_t *bytes, unsigned length, Origin origin = Origin::cover);
  void sendMt(const CoverMtFrame &frame, uint64_t now, Origin origin = Origin::cover);
  void backlight(int value, const char *why);
  void published(const char *what);
  void waitForEdge(uint32_t control, PollMode mode);
  void surveyHall();
  void surveyHall2();
  void armHallEdge();
  void armHallEdge2();
  void pollHall(uint64_t now);
  bool hallChangedOnArm();
  void pollHall2(uint64_t now);
  bool simHall(uint64_t now, bool edge);
  bool hallOnly();
  void waitForResume();
  void lidNotify(bool closed);
  void acceptHall(int level, uint64_t now, const char *when);
  bool policyAnswer(bool *latch, bool *now);
  void readDisplay(uint64_t now);
  void applyCover(CoverPower::Step step, const char *why);
  void blank(const char *why);
  void unblank(const char *why, bool retry = false);
  void sleepPark();
  void kickServe();
  void playTouch(uint64_t now);
  static bool panelPublished(void *target, void *, IOService *, IONotifier *);
  static IOReturn displayInterest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  void releaseAll();
  void releaseTouch();
  void releaseMt();
  IOReturn sendKeys();
  void describe(uint64_t seconds);
  bool romWrite(uint8_t value);
  int romRead();

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoKeyboard, IOService)

IOService *PianoKeyboard::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (gArgs.level < 2 || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoKeyboard::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-keyboard=%u, stop %u, I2C half-bit %u us, poll %u ms, rails %u, touchpad cmd %u, backlight %u, auth %u, "
       "fnrow %u, hall %u (pull %u, %s, trace %u), table hall %u, lid %u, firmware %llu bytes",
       gArgs.level, gArgs.stop, gArgs.halfUs,
       gArgs.pollMs, gArgs.rails, gArgs.touchpad, gArgs.backlight, gArgs.auth, gArgs.fnrow, gArgs.hall, gArgs.hallPull,
       gArgs.hallActiveLow ? "active-low" : "active-high", gArgs.hallTrace, gArgs.hall2, gArgs.lid,
       (unsigned long long)piano_keyboard_firmware_size);
  setProperty("piano-keyboard", gArgs.level, 32);
  PointerConfig pc;
  pc.divide = int32_t(gArgs.divide);
  pc.scrollCounts = int32_t(gArgs.scroll);
  pc.tap = gArgs.tap != 0;
  pc.invertX = gArgs.invert & 1;
  pc.invertY = gArgs.invert & 2;
  pc.scrollInvert = gArgs.scrollInvert != 0;
  pc.gestures = gArgs.gestures != 0;
  pc.mt = gArgs.mt != 0;
  pc.typingMs = gArgs.typing;
  pc.restingThumb = gArgs.resting != 0;
  pc.tapMs = gArgs.tapMs;
  pc.tapTravel = gArgs.tapTravel;
  if (gArgs.tapVeto) pc.tapVeto = screenVeto;
  fPointer.configure(pc);
  fKeyFilter.fnRow = gArgs.fnrow != 0;
  gTouchpad = makeTouchpadDescriptor(gArgs.dpi, gArgs.scrollRes);
  fBacklight.configure(gArgs.backlight, gArgs.backlightIdle * 1000);
  PollConfig poll;
  poll.activeMs = gArgs.pollMs;
  poll.idleMs = gArgs.idlePoll;
  poll.slowMs = gArgs.slowPoll;
  fPoll.configure(poll);
  note("touchpad: %u dpi declared (%u counts per pointer count), scroll %u counts per wheel count at %u per inch%s, %s, taps %s, "
       "typing guard %u ms, three-finger gestures %s; backlight %u%s; poll %u / %u / %u ms (active / idle / detached or closed)",
       gArgs.dpi, gArgs.divide, gArgs.scroll, gArgs.scrollRes, gArgs.scrollRes ? "" : " (none: macOS's 9)",
       gArgs.scrollInvert ? "scrolling inverted" : "natural scrolling", gArgs.tap ? "on" : "off", gArgs.typing,
       gArgs.gestures ? "ON" : "off (recognised for the log only)", gArgs.backlight,
       gArgs.backlightIdle ? ", off when idle" : "", gArgs.pollMs, gArgs.idlePoll, gArgs.slowPoll);
  note("touchpad: a tap at most %u ms and %u counts of travel, %s; a thumb resting in the bottom fifth %s; two fingers pressing "
       "within 45 mm: the right button, else the left", gArgs.tapMs, gArgs.tapTravel,
       gArgs.tapVeto ? "dropped while a finger is on the touch screen" : "sent whatever the touch screen does",
       gArgs.resting ? "not counted while it lies still beside a finger" : "counted (piano-keyboard-resting=0)");
  note("interrupt: gpio97 and gpio80 on TLMM, panel brightness keys %s", pianobacklight::keysEnabled() ? "on" : "off");
  note("multitouch: piano-keyboard-mt=%u (%s): two or more counted fingers go to macOS's own multitouch stack "
       "(AppleTopCaseHIDEventDriver's AppleMultitouchTrackpadHIDEventDriver via the PianoCoverMultitouch personality, "
       "location %#x 'PKM', surface %u x %u): momentum scrolling, pinch, rotate, two-finger-tap secondary click and "
       "three-finger swipes native; one finger and unclaimed taps stay the plain pointer, physical buttons always do%s",
       gArgs.mt, gArgs.mt ? "default on" : "0: the plain wheel + Control+arrow fallback",
       kMtCoverLocationId, kMtCoverSurfaceWidth, kMtCoverSurfaceHeight,
       gArgs.mt ? " (motion, the wheel and Control+arrow are off while claimed)" : "");
  fGate.configure(gArgs.lidDrop != 0);
  setProperty("piano-cover-auth-effective", gArgs.auth, 32);
  fCover.configure(gArgs.blank != 0);
  note("power: piano-keyboard-blank=%u (%s), piano-keyboard-lid-drop=%u (%s); lid %u (%s)", gArgs.blank,
       gArgs.blank ? "the MCU's power follows the display: 0x25 = 0 and the sleep line while it is off" : "the MCU always runs",
       gArgs.lidDrop, gArgs.lidDrop ? "key and touchpad input dropped while the cover is closed" : "input kept with the cover closed",
       gArgs.lid, gArgs.lid ? "this driver tells IOPMrootDomain the clamshell" : "the clamshell is PianoPolicy's (piano-policy-lid=1)");
  if (gArgs.hallSim) {
    gHallWake = &fIrq;
    registerHallSim();
    registerTouchScript();
  }
  registerAuthLog();
  fSleepLock = IOLockAlloc();
  thread_t thread = nullptr;
  if (!fSleepLock || kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
    stage(-1, "kernel_thread_start");
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(thread);
  registerService();
  note("system sleep: in the power tree (%#x): the serving thread parks while suspended; gpio95 latched for the kernel's keyboard "
       "wake only as PianoPolicy says (else cover open and attached)", pianopower::join(this));
  return true;
}

void PianoKeyboard::threadMain(void *self, wait_result_t)
{
  static_cast<PianoKeyboard *>(self)->run();
}

bool PianoKeyboard::step(int32_t n, const char *what)
{
  if (gArgs.stop && uint32_t(n) >= gArgs.stop) {
    note("stopped before step %d (%s): piano-keyboard-stop=%u", n, what, gArgs.stop);
    return false;
  }
  stage(n, what);
  return true;
}

void PianoKeyboard::run()
{
  if (!step(1, "survey (read only): pins, hall sensor, rails, RSC")) return;
  survey();
  armHallEdge();
  armHallEdge2();
  for (;;) {
    const bool served = step(2, "pins: reset/sleep low (asserted), gpio56/57/97/95 GPIO inputs") && setupPins() &&
                        step(3, "rails: RPMh votes L11B 1.8 V then L14B 3.3 V") && setupRails() &&
                        step(4, "power-on: reset released, boot ROM 500 ms, sleep released 50 ms; boot ROM id and state") && powerOn() &&
                        step(5, "firmware: header, data blocks, verify, boot") && loadFirmware() &&
                        step(6, "serving: gpio97 rising interrupt, frames read from register 0x4c");
    setProperty("piano-keyboard-stage", uint64_t(uint32_t(piano_keyboard_stage)), 32);
    if (served) break;
    // No a2 is possible until the MCU boots. Quiesce a partial ROM transfer
    // and wait for fresh placement evidence, never a retry deadline.
    if (piano_keyboard_stage == -4 || piano_keyboard_stage == -5) {
      drive(kSleep, false);
      drive(kReset, false);
    }
    if (!hallOnly()) return;
  }
  armIrq();
  publish();  // keep receiving a2 even when a HID child could not start
  setProperty("piano-keyboard-stage", uint64_t(uint32_t(piano_keyboard_stage)), 32);
  serve();
}

// ------------------------------------------------------------------------------------------------------------- steps 1-5
void PianoKeyboard::survey()
{
  for (Pin &p : gPin) {
    if (!mapRegion(p.page, kTlmm + uint64_t(p.gpio) * 0x1000, 0x10)) {
      note("pins: gpio%u (%s) does not map", p.gpio, p.name);
      continue;
    }
    p.ctl = rd32(p.page.va + kCtl);
    p.io = rd32(p.page.va + kIo);
    p.intrCfg = rd32(p.page.va + kIntrCfg);
    note("pins: gpio%-3u %-6s CTL %08x (function %u, pull %u, drive %u mA, %s%s) IO %08x (in %u, out %u) INTR_CFG %08x STATUS %08x",
         p.gpio, p.name, p.ctl, (p.ctl >> 2) & 15, p.ctl & 3, 2 * (((p.ctl >> 6) & 7) + 1), p.ctl & kOe ? "output" : "input",
         p.ctl & kEgpioPresent ? (p.ctl & kEgpioEnable ? ", eGPIO ours" : ", eGPIO not ours") : "", p.io, p.io & 1, (p.io >> 1) & 1,
         p.intrCfg, rd32(p.page.va + kIntrStatus));
  }
  surveyHall();
  surveyHall2();
  if (gArgs.rails) (void)readRails();
  uint32_t code = 0;
  const int image = imageCheck(piano_keyboard_firmware, uint32_t(piano_keyboard_firmware_size), &code);
  note("firmware: %llu bytes, %s (code %u bytes, %u blocks)", (unsigned long long)piano_keyboard_firmware_size,
       image ? "NOT usable" : "image checks pass", code, (code + kDataChunk - 1) / kDataChunk);
}

// ------------------------------------------------------------------------------------------------------------ the hall sensor
// gpio80, read only. Its CTL tells whether it is a GPIO input (function 0) as the boot stages leave it; the level is read whatever
// the function (TLMM's IO bit 0 is the pad).
void PianoKeyboard::surveyHall()
{
  if (!gArgs.hall) {
    note("hall: gpio80 not read (piano-keyboard-hall=0)");
    return;
  }
  Pin &p = gHall;
  if (!mapRegion(p.page, kTlmm + uint64_t(p.gpio) * 0x1000, 0x10)) {
    note("hall: gpio80 does not map: no hall sensor");
    return;
  }
  p.ctl = rd32(p.page.va + kCtl);
  p.io = rd32(p.page.va + kIo);
  p.intrCfg = rd32(p.page.va + kIntrCfg);
  if (gArgs.hallPull) {
    const uint32_t before = p.ctl;
    const uint32_t after = (before & ~0x3u) | gArgs.hallPull;
    if (after != before) {
      wr32(p.page.va + kCtl, after);
      p.ctl = rd32(p.page.va + kCtl);
      p.io = rd32(p.page.va + kIo);
      note("hall: gpio80 pull override %u: CTL %08x -> %08x (DT pull was %u)", gArgs.hallPull, before, p.ctl, before & 3);
    }
  }
  fHall = int(hallOpenFromRaw(p.io & 1u, gArgs.hallActiveLow));
  fHallDebounce.reset(fHall);
  note("hall: gpio80 CTL %08x (function %u, pull %u, %s) IO %08x INTR_CFG %08x: raw %u, cover %s at start (level %u; Ubuntu DT switch-lid "
       "is GPIO_ACTIVE_LOW: low = closed; edge latch pending)%s",
       p.ctl, (p.ctl >> 2) & 15, p.ctl & 3, p.ctl & kOe ? "output" : "input", p.io, p.intrCfg, p.io & 1,
       fHall ? "open" : "closed", fHall, gArgs.lid ? "" : "; macOS is not told (piano-keyboard-lid=0)");
  setProperty("piano-keyboard-hall", uint64_t(fHall), 32);
  messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-keyboard-hall"));
  fCover.setLidClosed(gArgs.lidDrop != 0 && fHall == 0);
  __atomic_store_n(&gHallPresent, 1u, __ATOMIC_RELEASE);
}

// The cover's table hall (gpio11, sns_oem_hall.json's .table_hall), read only like the lid hall, behind piano-keyboard-hall2=1:
// one survey line at start, every edge logged at the poll with its time and gpio80's state. No property, no rule: the polarity is
// recorded from the fold/unfold log first (the study's tablet check).
void PianoKeyboard::surveyHall2()
{
  if (!gArgs.hall2) {
    note("table hall: gpio11 not read (piano-keyboard-hall2=0)");
    return;
  }
  Pin &p = gHall2;
  if (!mapRegion(p.page, kTlmm + uint64_t(p.gpio) * 0x1000, 0x10)) {
    note("table hall: gpio11 does not map");
    return;
  }
  p.ctl = rd32(p.page.va + kCtl);
  p.io = rd32(p.page.va + kIo);
  p.intrCfg = rd32(p.page.va + kIntrCfg);
  note("table hall: gpio11 CTL %08x (function %u, pull %u, %s) IO %08x (raw %u) INTR_CFG %08x STATUS %08x: read only, edges latched "
       "(the lid hall gpio80 is %s)", p.ctl, (p.ctl >> 2) & 15, p.ctl & 3, p.ctl & kOe ? "output" : "input", p.io, p.io & 1,
       p.intrCfg, rd32(p.page.va + kIntrStatus), fHall < 0 ? "not read" : fHall ? "open" : "closed");
}

// The same edge latch as gpio80's: both edges, the raw status bit, the GIC interrupt left disabled (the apps target is not ours).
void PianoKeyboard::armHallEdge2()
{
  if (!gArgs.hall2 || !gHall2.page.va) return;
  constexpr uint32_t kEnable = 1u << 0, kPolarity = 1u << 1, kDetect = 3u << 2, kRaw = 1u << 4;
  const uint32_t found = gHall2.intrCfg;
  const uint32_t cfg = (found & ~(kEnable | kPolarity | kDetect | kRaw)) | kDetect | kPolarity | kRaw;
  wr32(gHall2.page.va + kIntrStatus, 0);
  wr32(gHall2.page.va + kIntrCfg, cfg);
  fHall2Edge = true;
  note("table hall: gpio11 INTR_CFG %08x -> %08x (both edges, raw status latch, interrupt disabled; pull %u preserved)",
       found, rd32(gHall2.page.va + kIntrCfg), gHall2.ctl & 3);
}

// Every serving pass: a latched edge is logged with its time and the lid hall's state, then cleared. The level itself is not tracked
// (the survey reports what the CTL says the pad is and when it moves; the polarity comes from the fold/unfold log).
void PianoKeyboard::pollHall2(uint64_t now)
{
  if (!fHall2Edge) return;
  const bool edge = (rd32(gHall2.page.va + kIntrStatus) & 1u) != 0;
  if (!edge) return;
  wr32(gHall2.page.va + kIntrStatus, 0);
  ++fHall2Edges;
  note("table hall: gpio11 edge %u (raw %u) %llu ms after start; lid hall gpio80 %s", fHall2Edges, rd32(gHall2.page.va + kIo) & 1u,
       (unsigned long long)(fStartMs && now >= fStartMs ? now - fStartMs : 0), fHall < 0 ? "not read" : fHall ? "open" : "closed");
}

void PianoKeyboard::armHallEdge()
{
  if (!gArgs.hall || !gHall.page.va) return;
  char why[128] = {};
  fHallEdge = true;
  if (!fIrq.open(fIrq.hall, 80, gHall.page.va, pianoirq::tlmm::Trigger::both, why, sizeof why)) {
    note("hall: gpio80 IRQ unavailable (%s), keeping latch checks", why);
    return;
  }
  note("hall: gpio80 both edges on TLMM slot %u, pull %u preserved", fIrq.hall.slot, gHall.ctl & 3);
}

// As in the donor's post-arm sample, catch a level change between
// survey/ack and enable even if no latch survived. Never publish that
// first observation. A real or inferred transition gets the same settle.
bool PianoKeyboard::hallChangedOnArm()
{
  if (!fIrq.hall.live() || fHallDebounce.pending() || (gHallSimLock && gHallSim.applied >= 0)) return false;
  const int level = int(hallOpenFromRaw(rd32(gHall.page.va + kIo) & 1u, gArgs.hallActiveLow));
  if (level == fHall) return false;
  fHallDebounce.sample(fHall, level, true, nowMs());
  return true;
}

// An edge schedules a short confirmation before publishing the level.
void PianoKeyboard::pollHall(uint64_t now)
{
  bool edge = false;
  if (fHallEdge) {
    edge = (rd32(gHall.page.va + kIntrStatus) & 1u) != 0;
    if (edge) {
      fIrq.hall.clear();
      ++fHallEdges;
    }
  }
  if (fHall >= 0 && gHallSimLock && simHall(now, edge)) {
    fHallDebounce.reset(fHall);
    fHallNextMs = now + fPoll.config().hallMs;
    return;
  }
  if (fHall < 0) return;
  if (edge) {
    fHallDebounce.sample(fHall, fHall, true, now);
    return;
  }
  if (fHallDebounce.pending() ? fHallDebounce.waitMs(now, 1) != 0 :
      fHallNextMs && (fIrq.hall.live() || now < fHallNextMs)) return;
  fHallNextMs = now + fPoll.config().hallMs;
  const uint32_t raw = rd32(gHall.page.va + kIo) & 1u;
  const int sample = int(hallOpenFromRaw(raw, gArgs.hallActiveLow));
  if (fHallDebounce.pending() || gArgs.hallTrace)
    note("hall: gpio80 poll raw %u -> %s (edge %u, accepted %s, sample %s)", raw, sample ? "open" : "closed", edge ? 1 : 0,
         fHall ? "open" : "closed", sample ? "open" : "closed");
  const bool confirmingEdge = fHallDebounce.pending();
  if (fHallDebounce.sample(fHall, sample, false, now)) acceptHall(sample, now, confirmingEdge ? " (gpio80 edge confirmed)" : "");
}

// piano-keyboard-hall-sim=1 (HallSim.h): a requested simulated level accepted, or the sensor read again when one ends. True while a
// simulation holds the cover (this pass's real sample is not taken).
bool PianoKeyboard::simHall(uint64_t now, bool edge)
{
  IOLockLock(gHallSimLock);
  const HallSimStep st = gHallSim.step(fHall);
  IOLockUnlock(gHallSimLock);
  if (st.accept >= 0) {
    acceptHall(st.accept, now, " (simulated: machdep.piano_keyboard_hall_sim)");
  } else if (st.readReal) {
    const uint32_t raw = rd32(gHall.page.va + kIo) & 1u;
    const int sample = int(hallOpenFromRaw(raw, gArgs.hallActiveLow));
    fHallDebounce.reset(sample);
    fHallNextMs = now + fPoll.config().hallMs;
    note("hall sim: ended: the sensor again (gpio80 raw %u -> %s; accepted %s)", raw, coverName(sample), coverName(fHall));
    if (sample != fHall) acceptHall(sample, now, " (the sensor again after a simulation)");
  } else if (st.changed) {
    note("hall sim: cover %s: already the accepted level, nothing sent", coverName(fHall));
  }
  if (st.skipReal && edge) note("hall sim: a gpio80 edge while simulated (ignored; raw %u)", rd32(gHall.page.va + kIo) & 1u);
  return st.skipReal;
}

// A new accepted hall level: logged, published (with its message), the clamshell (piano-keyboard-lid), the input gate.
void PianoKeyboard::acceptHall(int level, uint64_t now, const char *when)
{
  fHall = level;
  ++fHallChanges;
  note("hall: cover %s%s (gpio80 %d, change %u, %llu s after start)", fHall ? "open" : "closed", when, fHall, fHallChanges,
       (unsigned long long)(fStartMs ? (now - fStartMs) / 1000 : 0));
  setProperty("piano-keyboard-hall", uint64_t(fHall), 32);
  published("piano-keyboard-hall");
  fCover.setLidClosed(gArgs.lidDrop != 0 && fHall == 0);
  lidNotify(!fHall);
  if (fGate.hall(fHall)) {
    releaseAll();
    note("hall: cover closed: key and touchpad input dropped until it opens (piano-keyboard-lid-drop=1); everything released");
  } else if (fGate.enabled() && fHall && fGate.changes()) {
    note("hall: cover open: input again (%u reports dropped while it was closed)", fGate.droppedNow());
  }
  if (!fHall) applyCover(fCover.coverClosed(now), "cover closed during early wake");
}

// piano-keyboard-lid=1/2 only: the hall state to IOPMrootDomain as a clamshell (an asynchronous power event there). =1 first
// disables clamshell sleep, so a close reports the state without putting the system to sleep; =2 allows it.
void PianoKeyboard::lidNotify(bool closed)
{
  if (!gArgs.lid || fHall < 0) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root) {
    note("hall: no IOPMrootDomain: clamshell %s not sent", closed ? "closed" : "opened");
    return;
  }
  if (!fLidSetup) {
    fLidSetup = true;
    root->receivePowerNotification(gArgs.lid >= 2 ? kIOPMEnableClamshell : kIOPMDisableClamshell);
    note("hall: piano-keyboard-lid=%u: clamshell sleep %s (%s sent)", gArgs.lid, gArgs.lid >= 2 ? "ALLOWED" : "disabled",
         gArgs.lid >= 2 ? "kIOPMEnableClamshell" : "kIOPMDisableClamshell");
  }
  root->receivePowerNotification(closed ? kIOPMClamshellClosed : kIOPMClamshellOpened);
  note("hall: %s sent to IOPMrootDomain", closed ? "kIOPMClamshellClosed" : "kIOPMClamshellOpened");
}

// Park only after the awake TLMM pins have been masked.
void PianoKeyboard::waitForResume()
{
  IOLockLock(fSleepLock);
  fParked = true;
  IOLockWakeup(fSleepLock, &fParked, false);
  while (fSleepWanted) IOLockSleep(fSleepLock, &fSleepWanted, THREAD_UNINT);
  fParked = false;
  IOLockUnlock(fSleepLock);
}

bool PianoKeyboard::hallOnly()
{
  if (fHall < 0) return false;
  note("hall: no keyboard (bring-up stopped at step %d)", piano_keyboard_stage);
  fStartMs = nowMs();
  lidNotify(!fHall);
  __atomic_store_n(&fServing, true, __ATOMIC_RELEASE);
  for (;;) {
    const uint32_t control = fIrq.control.now();
    if (__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) {
      waitForResume();
      fHallNextMs = 0;
      continue;
    }
    const uint64_t now = nowMs();
    const bool wasOpen = fHall == 1;
    pollHall(now);
    pollHall2(now);
    if (piano_keyboard_stage < 0 && !wasOpen && fHall == 1 &&
        !__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) return true;
    const uint32_t wait = fHallDebounce.waitMs(nowMs(), fIrq.hall.live() ? Earliest::forever : fPoll.config().hallMs);
    fIrq.wait(control, wait, false, [&] {
      return __atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE) || hallChangedOnArm();
    });
  }
}

bool PianoKeyboard::setupPins()
{
  for (const Pin &p : gPin)
    if (!p.page.va) {
      stage(-2, "a pin does not map");
      return false;
    }
  // Reset and sleep: output value low first, then output enabled (reset no pull, sleep pull-down: the DT's keyboard-default-state).
  drive(kReset, false);
  drive(kSleep, false);
  wr32(pinVa(kReset) + kCtl, pinCfg(kReset, 0, true));
  wr32(pinVa(kSleep) + kCtl, pinCfg(kSleep, kPullDown, true));
  wr32(pinVa(kStatus) + kCtl, pinCfg(kStatus, 0, false));
  wr32(pinVa(kIrq) + kCtl, pinCfg(kIrq, gPin[kIrq].ctl & 3, false));
  wr32(pinVa(kIrq) + kIntrCfg, gPin[kIrq].intrCfg & ~1u);   // no interrupt to the GIC
  // The bus pins as GPIO inputs without a pull until the rails are up (no current into an unpowered MCU); their output value 0 is
  // what "low" drives later.
  drive(kSda, false);
  drive(kScl, false);
  wr32(pinVa(kScl) + kCtl, pinCfg(kScl, 0, false));
  wr32(pinVa(kSda) + kCtl, pinCfg(kSda, 0, false));
  IODelay(50);
  note("pins: reset %u sleep %u (driven low), SDA %u SCL %u (inputs, no pull yet), irq %u, status %u", level(kReset), level(kSleep),
       level(kSda), level(kScl), level(kIrq), level(kStatus));
  static const LineIo io = {nullptr, lineSda, lineScl, readSda, readScl, delayUs};
  fBus.configure(io, gArgs.halfUs, 20000);
  return true;
}

bool PianoKeyboard::setupRails()
{
  if (!gArgs.rails) {
    note("rails: not voted (piano-keyboard-rails=0)");
    return true;
  }
  if (!gRails[0].address || !gRails[1].address) {
    stage(-3, "rails: no cmd-db address (see the survey)");
    return false;
  }
  for (const Rail &r : gRails)
    if (!vote(r)) {
      stage(-3, "rails: a vote did not complete");
      return false;
    }
  IOSleep(5);
  note("rails: up; bus SDA %u SCL %u, irq %u, status %u", level(kSda), level(kScl), level(kIrq), level(kStatus));
  return true;
}

bool PianoKeyboard::romWrite(uint8_t value)
{
  const uint8_t bytes[2] = {kRegBoot, value};
  const I2c r = fBus.write(kAddress, bytes, 2);
  IOSleep(3);
  if (r != I2c::ok) note("boot ROM: command %#04x: %s", value, i2cName(r));
  return r == I2c::ok;
}
int PianoKeyboard::romRead()
{
  const uint8_t reg = kRegBoot;
  uint8_t v = 0;
  const I2c r = fBus.writeRead(kAddress, &reg, 1, &v, 1);
  if (r != I2c::ok) {
    note("boot ROM: read of register 0x5c: %s", i2cName(r));
    return -1;
  }
  return v;
}

bool PianoKeyboard::powerOn()
{
  lineScl(nullptr, true);   // released: the internal pull-ups on, beside the board's
  lineSda(nullptr, true);
  IOSleep(2);
  drive(kReset, true);
  IOSleep(500);
  drive(kSleep, true);
  IOSleep(50);
  note("power-on: reset %u sleep %u; bus SDA %u SCL %u, irq %u, status %u", level(kReset), level(kSleep), level(kSda), level(kScl),
       level(kIrq), level(kStatus));
  if (!fBus.recover()) note("power-on: the bus does not come free (SDA %u SCL %u)", level(kSda), level(kScl));
  int id = -1, state = -1;
  if (romWrite(kRomId)) id = romRead();
  if (romWrite(kRomState)) state = romRead();
  note("boot ROM: id %#x (want 0xc8), state %d (want 0: idle)", id, state);
  if (id != kBootId) {
    stage(-4, "boot ROM: no id 0xc8 at I2C 0x4c (MCU not powered, not there, or the bus is wrong)");
    return false;
  }
  if (state != kStateIdle) {
    stage(-4, "boot ROM: not idle");
    return false;
  }
  return true;
}

bool PianoKeyboard::loadFirmware()
{
  const uint64_t t0 = nowMs();
  uint32_t code = 0;
  const int checked = imageCheck(piano_keyboard_firmware, uint32_t(piano_keyboard_firmware_size), &code);
  if (checked) {
    note("firmware: image check %d (-1 size, -2 magic, -3 code size, -4 code sum); built without MCU_Upgrade.bin?", checked);
    stage(-5, "firmware: no usable image");
    return false;
  }
  headerCommand(fWire, piano_keyboard_firmware, code);
  I2c r = fBus.write(kAddress, fWire, kHeaderWire);
  IOSleep(3);
  const int header = r == I2c::ok && romWrite(kRomState) ? romRead() : -1;
  note("firmware: header %s, state %d (want 1)", i2cName(r), header);
  if (header != kStateHeader) {
    stage(-5, "firmware: header not taken");
    return false;
  }
  unsigned blocks = 0;
  for (uint32_t offset = 0; offset < code; ++blocks) {
    // After a cold-start failure the Hall worker is already in the power
    // tree. Do not hold its park request behind an entire image transfer.
    if (__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) {
      stage(-5, "firmware: sleep during setup");
      return false;
    }
    const unsigned n = dataCommand(fWire, piano_keyboard_firmware, code, offset);
    r = fBus.write(kAddress, fWire, kDataWire);
    IOSleep(3);
    if (r != I2c::ok) {
      note("firmware: block %u (offset %u): %s at byte %u", blocks, offset, i2cName(r), fBus.failedByte);
      stage(-5, "firmware: a data block failed");
      return false;
    }
    offset += n;
  }
  const bool verify = romWrite(kRomVerify);
  IOSleep(10);
  const int verified = verify && romWrite(kRomState) ? romRead() : -1;
  note("firmware: %u blocks (%u bytes) in %llu ms; verify %s, state %d (want 3)", blocks, code, (unsigned long long)(nowMs() - t0),
       verify ? "sent" : "FAILED", verified);
  if (verified != kStateVerified) {
    stage(-5, "firmware: not verified");
    return false;
  }
  if (!romWrite(kRomBoot)) {
    stage(-5, "firmware: boot command failed");
    return false;
  }
  IOSleep(50);
  note("firmware: booted (%llu ms in all); irq %u, status %u", (unsigned long long)(nowMs() - t0), level(kIrq), level(kStatus));
  return true;
}

// Preserve a pending frame across setup. GPIO95 uses both edges while
// awake and returns to the policy-controlled rising latch for suspend.
void PianoKeyboard::armIrq()
{
  char why[160] = {};
  if (!fIrq.open(fIrq.data, 97, pinVa(kIrq), pianoirq::tlmm::Trigger::rising, why, sizeof why))
    note("serving: gpio97 interrupt unavailable (%s), checking the latch", why);
  // Leave attachment unknown until the first WN8030 verdict. The login window waits for it.
  setProperty("piano-keyboard-retry-count", 0ull, 32);
}

// --------------------------------------------------------------------------------------------------------------- HID (level 2)
bool PianoKeyboard::publish()
{
  for (unsigned k = 0; k < 2; ++k) {
    if (fHid[k]) continue;  // a sibling may already have started
    const Kind kind = k ? Kind::touchpad : Kind::keyboard;
    PianoKeyboardHID *hid = OSTypeAlloc(PianoKeyboardHID);
    if (hid) {
      hid->fKind = kind;
      hid->fLeds = ledRequest;
      hid->fLedsContext = this;
    }
    if (!hid || !hid->init(nullptr)) {
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: init");
      return false;
    }
    hid->setProperty(kIOHIDBuiltInKey, true);
    if (kind == Kind::keyboard) hid->setProperty("AppleVendorSupported", true);
    if (!hid->attach(this)) {
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: attach");
      return false;
    }
    if (!hid->start(this)) {
      hid->detach(this);
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: IOHIDDevice::start");
      return false;
    }
    fHid[k] = hid;
    note("HID device %s: vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor, registry ID %#llx", deviceInfo(kind).product,
         kVendorId, kProductId, deviceInfo(kind).usagePage, deviceInfo(kind).usage,
         k ? gTouchpad.length : unsigned(sizeof kCoverKeyboardDescriptor), hid->getRegistryEntryID());
  }
  if (gArgs.mt && !fMtHid) {
    PianoKeyboardMT *mt = OSTypeAlloc(PianoKeyboardMT);
    if (mt && mt->init(nullptr)) {
      mt->setProperty(kIOHIDBuiltInKey, true);
      if (mt->attach(this) && mt->start(this)) {
        fMtHid = mt;
        fMtEpochMs = nowMs();
        fMtClock.reset();
        note("multitouch device published: vendor %#x product %#x version %#x, location %#x ('PKM'), %u-byte descriptor, "
             "surface %u x %u (0.01 mm), registry ID %#llx: AppleMultitouchDriver takes it (no KC rebuild)",
             pianotouch::kMtVendorId, pianotouch::kMtProductId, pianotouch::kMtVersion, kMtCoverLocationId,
             pianotouch::kMtDescriptor.length, mt->fSurface.width, mt->fSurface.height, mt->getRegistryEntryID());
      } else {
        mt->detach(this);
        OSSafeReleaseNULL(mt);
      }
    } else {
      OSSafeReleaseNULL(mt);
    }
    if (!fMtHid) note("multitouch device: FAILED to publish: continuing with the plain pointer only");
  }
  if (fPublished) return true;
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    fPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, eventServicePublished, this, nullptr);
    matching->release();
  }
  return true;
}

bool PianoKeyboard::eventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (PianoKeyboardHID *hid = OSDynamicCast(PianoKeyboardHID, provider)) {
      note("event service %s published on %s: macOS has it", service->getMetaClass()->getClassName(), deviceInfo(hid->fKind).product);
      break;
    }
  return true;
}

void PianoKeyboard::ledRequest(void *self, uint8_t leds)
{
  PianoKeyboard *k = static_cast<PianoKeyboard *>(self);
  __atomic_store_n(&k->fLedWanted, uint32_t(leds), __ATOMIC_RELEASE);
  __atomic_fetch_add(&k->fLedRequests, 1, __ATOMIC_RELEASE);
  // LED changes wake even an indefinitely parked worker.
  k->kickServe();
}

static pianogpuboost::InputBoostSender gGpuBoost;   // zero-initialised: PianoA830's piano-gpu-boost (PianoGpuBoost.h)

// One report to macOS. origin says whose it is. A report the cover sent is the user's doing: once macOS took it, IOHIDSystem counts
// it as user activity (PianoHidActivity.h). A report releaseAll made (Origin::driver) is delivered the same way and is not counted:
// live on pad2 (2026-12-10, no cover), with every release counted, the tickle reached the root domain 66 and 93 ms after each
// display off, the display came back at once, and `pmset sleepnow` never slept (releaseAll runs at the off, and a device's first
// report always tickles).
IOReturn PianoKeyboard::send(Kind kind, const uint8_t *bytes, unsigned length, Origin origin)
{
  PianoKeyboardHID *hid = fHid[kind == Kind::keyboard ? 0 : 1];
  if (!hid) return kIOReturnNotReady;
  gPerfInput.notify(kind == Kind::keyboard ? pianoperf::kKeyboard : pianoperf::kPointer);
  piano_dpu_display_input();
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  const IOReturn rc = report ? hid->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  ++fSent;
  if (rc == kIOReturnSuccess) {
    if (origin == Origin::cover && kind == Kind::keyboard) gGpuBoost.note();
    if (origin == Origin::cover) hid->fActivity.tickle(hid);   // IOHIDSystem counts the key or the trackpad report as user activity (ledger 25)
  }
  if (rc != kIOReturnSuccess && (++fSendErrors <= 5 || fSendErrors % 1000 == 0))
    note("%s: handleReport %#x (%u failures)", deviceInfo(kind).product, rc, fSendErrors);
  return rc;
}

// One multitouch frame to macOS (MtHid.h's report 0x02), its timestamp in ms since the device's publish epoch (24-bit,
// wrapping ~35 min; PianoTouch's sendMt pattern, the stamp monotonic over the dtMs of an end sequence). Under the default
// piano-keyboard-mt=1 a touch of two or more fingers leaves by here, not by send, one frame per pad report while they are down, moving
// or not: a frame macOS took is user activity when a finger landed, lifted or moved in it (W-186, PianoHidActivity.h), as on the touch
// screen. releaseAll's end sequence leaves by here too, as Origin::driver: delivered, not counted (send).
void PianoKeyboard::sendMt(const CoverMtFrame &frame, uint64_t now, Origin origin)
{
  if (!fMtHid) return;
  const uint64_t stamp = fMtClock.next(mtElapsedMs(now) + frame.dtMs);
  uint8_t b[pianotouch::kMtMaxReport];
  const unsigned len = pianotouch::mtFrame(frame.f, frame.n, frame.button, uint32_t(stamp), b);
  gPerfInput.notify(pianoperf::kPointer);
  piano_dpu_display_input();
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(b, len, kIODirectionNone);
  const IOReturn rc = report ? fMtHid->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  ++fMtSent;
  fDelivery.result(frame, rc == kIOReturnSuccess);
  if (origin == Origin::cover) {
    pianohid::ActivityContact down[kMtFrameFingers];
    unsigned n = 0;
    for (unsigned i = 0; i < frame.n; ++i) {
      const bool start = frame.f[i].state == pianotouch::kMtStateStart;
      if (start || frame.f[i].state == pianotouch::kMtStateTouching) down[n++] = {frame.f[i].id, frame.f[i].x, frame.f[i].y, start};
    }
    if (rc == kIOReturnSuccess)
      fMtHid->fContacts.user(down, n, kMtActivityMoveX, kMtActivityMoveY, [this] { return fMtHid->fActivity.tickle(fMtHid); });
    else fMtHid->fContacts.refused(down, n);
  } else {
    fMtHid->fContacts.driver();   // the fingers' state here ended with it, whether macOS took the report or not
  }
  if (rc != kIOReturnSuccess && (++fMtErrors <= 5 || fMtErrors % 1000 == 0))
    note("mt: handleReport %#x (%u failures)", rc, fMtErrors);
  if (fMtSent <= 40) {
    char line[160] = "";
    size_t used = 0;
    for (unsigned i = 0; i < frame.n && used + 32 < sizeof line; ++i)
      used += size_t(snprintf(line + used, sizeof line - used, " [%u %s %d,%d]", frame.f[i].id,
                              frame.f[i].state == pianotouch::kMtStateStart ? "start"
                              : frame.f[i].state == pianotouch::kMtStateTouching ? "on"
                              : frame.f[i].state == pianotouch::kMtStateLift ? "lift" : "gone",
                              frame.f[i].x, frame.f[i].y));
    note("mt frame %u to macOS: %u bytes, button %u%s", fMtSent, len, frame.button, line);
  }
}

// Everything down is released to macOS: at a display off (piano-keyboard-blank=1), a system sleep, a detach, a closing cover
// (piano-keyboard-lid-drop=1). The reports are this driver's, not the cover's: nobody pressed them, so they go out as Origin::driver,
// delivered and never a user-activity tickle. A key or a touch the cover sends meanwhile goes by send as always and does tickle.
// Host-tested as the kext's own text: package/include/tests/hid_delivery_host.cpp.
void PianoKeyboard::releaseAll()
{
  const uint8_t keyboard[kKeyboardBytes] = {kIdKeyboard}, consumer[kConsumerBytes] = {kIdConsumer};
  const bool keysUp = send(Kind::keyboard, keyboard, sizeof keyboard, Origin::driver) == kIOReturnSuccess;
  const bool mediaUp = send(Kind::keyboard, consumer, sizeof consumer, Origin::driver) == kIOReturnSuccess;
  fKeyFilter.reset(keysUp, mediaUp);
  fBrightness = pianobacklight::KeyWatch();
  memset(fLastKeys + 1, 0, kKeyboardBytes - 1);
  releaseTouch();
}

// A pad-only switch must not lift a held key.
void PianoKeyboard::releaseTouch()
{
  uint8_t pointer[kPointerBytes];
  Pointer::release(pointer);
  send(Kind::touchpad, pointer, sizeof pointer, Origin::driver);
  releaseMt();
  fPointer.reset();
  fLastTouchMs = 0;
}

void PianoKeyboard::releaseMt()
{
  if (!fMtHid) return;
  CoverMtOut mo;
  if (fDelivery.resync) fDelivery.release(&mo);
  else fPointer.mtRelease(&mo);
  const uint64_t now = nowMs();
  if (mo.frameCount) fMtClock.paced(mtElapsedMs(now));
  for (unsigned i = 0; i < mo.frameCount; ++i) {
    sendMt(mo.frames[i], now, Origin::driver);
    if (fDelivery.resync) break;
  }
}

// ------------------------------------------------------------------------------------------------------------------ step 6
bool PianoKeyboard::sendCommand(const Command &cmd, bool log)
{
  uint8_t wire[kCommandWire];
  cmd.encode(wire);
  const I2c r = fBus.write(kAddress, wire, kCommandWire);
  ++fCommands;
  if (r != I2c::ok) ++fCommandErrors;
  // Every LED command is logged (they are rare: attach, Caps Lock); the rest the first 20 and failures.
  if (wire[8] > 1)
    note("command %#04x %s (%u payload bytes): %s", cmd.cmd, cmd.what, wire[8], i2cName(r));
  else if (log || r != I2c::ok || fCommands <= 20 || cmd.cmd == kCmdIndicator || cmd.cmd == kCmdQueryAttach)
    note("command %#04x %s = %u: %s", cmd.cmd, cmd.what, cmd.value, i2cName(r));
  return r == I2c::ok;
}

bool PianoKeyboard::sendAttachCommands(int light, uint8_t state, const char **attachQuery)
{
  const bool android = state == kAndroidAttachState;
  // Keep tracing replies even if the refresh changes the raw attach byte.
  fAndroidAttachTrace |= android;
  Command list[kMaxAttachCommands];
  const unsigned n = attachCommands(fCaps, fSession.pad.command(gArgs.touchpad), light < 0 ? 101u : uint32_t(light), list, state);
  bool sent = true;
  for (unsigned i = 0; i < n; ++i) {
    const bool ok = sendCommand(list[i], android);
    if (attachQuery && list[i].cmd == kCmdQueryAttach) *attachQuery = ok ? "0xa1 = 1 sent" : "0xa1 = 1 write failed";
    sent = sent && ok;
  }
  fSession.complete(state, sent);
  return sent;
}

// An authentication message of the cover. A request's bytes are logged; of an init reply or a challenge only what comes before its
// payload: the UID and the challenge are never logged, nor is the token.
void PianoKeyboard::authMessage(Vendor v, const Report &r)
{
  char line[60];
  const uint64_t now = nowMs();
  ++fAuth;
  if (v == Vendor::authRequest) {
    const uint8_t value = r.bytes[6];
    const CoverAuth::Do next = fRounds.request(value, gArgs.auth, pianodevauth::state(), now);
    const CoverAuth::Counters &c = fRounds.counters();
    if (c.requests <= 40 || c.requests % 20 == 0)
      note("auth request %u (value %#04x, %d s after the cover came, %u without a token): %s: %s", c.requests, value,
           ageS(now, fAttachMs), c.unanswered, gArgs.auth ? authServiceName(pianodevauth::state()) : "not answered, piano-keyboard-auth=0",
           hex(r.bytes, 12, line, sizeof line));
    return authDo(next);
  }
  const uint8_t *payload = authPayload(v, r);
  if (!payload) {
    note("auth: %s in a %u-byte report: too short to answer", vendorName(v), r.length);
    return;
  }
  note("auth: %s from the cover: %s ... (not logged)", v == Vendor::authInit ? "UID" : "challenge", hex(r.bytes, 8, line, sizeof line));
  authDo(v == Vendor::authInit ? fRounds.init(payload, gArgs.auth, pianodevauth::state(), now) : fRounds.challenge(payload, now));
}

void PianoKeyboard::authDo(CoverAuth::Do what)
{
  using Do = CoverAuth::Do;
  uint8_t wire[kCommandWire];
  const char *name = nullptr;
  switch (what) {
  case Do::nothing: return;
  case Do::startService:
    note("auth: the token service starts: %s", pianodevauth::start(&PianoKeyboard::authWake, this) ? "ok" : "FAILED");
    return;
  case Do::askToken:
    if (!pianodevauth::submit(fRounds.round(), fRounds.uid(), fRounds.challenge())) fRounds.fail();
    fRounds.asked();
    return;
  case Do::sendInit: authInit(wire); name = "init"; break;
  case Do::sendS3t1: authS3t1(wire); name = "s3t1"; break;
  case Do::sendToken: return;   // authTick has the token
  }
  const I2c rc = fBus.write(kAddress, wire, kCommandWire);
  ++fCommands;
  if (rc != I2c::ok) {
    ++fCommandErrors;
    fRounds.fail();
  }
  note("auth: %s sent: %s", name, i2cName(rc));
}

// Each pass of the serving thread: the token service's state, its answer, a round that stands still.
void PianoKeyboard::authTick(uint64_t now)
{
  if (fCover.running() && fAttached) authDo(fRounds.service(pianodevauth::state(), now));
  uint32_t round = 0;
  bool ok = false;
  uint8_t token[kAuthBytes];
  if (pianodevauth::take(&round, &ok, token)) {
    const CoverAuth::Do next = fRounds.token(round, ok);
    if (next == CoverAuth::Do::sendToken && !(fAttached && fCover.running())) {
      fRounds.fail();
      note("auth: a token came while the cover sleeps: not sent");
    } else if (next == CoverAuth::Do::sendToken) {
      uint8_t wire[kCommandWire];
      authS5t1(wire, token);
      const I2c rc = fBus.write(kAddress, wire, kCommandWire);
      authWipe(wire, sizeof wire);
      ++fCommands;
      if (rc == I2c::ok) {
        fRounds.tokenSent(nowMs());
      } else {
        ++fCommandErrors;
        fRounds.fail();
      }
      note("auth: token sent: %s (%u so far)", i2cName(rc), fRounds.counters().tokens);
    } else {
      note("auth: %s", ok ? "a token came for a round that is over: not sent" : "no token for this round");
    }
    authWipe(token, sizeof token);
  }
  const CoverAuth::Stage stage = fRounds.stage();
  if (fRounds.tick(now)) note("auth: the round ended at \"%s\" after %u ms without an answer", authStageName(stage), kAuthRoundMs);
  authLog();
}

void PianoKeyboard::authLog()
{
  if (!gAuthLogLock) return;
  const AuthLog a = {gArgs.auth != 0, fAttached, fCover.running(), fRounds.counters(), fRounds.stage(), fRounds.lastValue(), fKeys, fTouch,
                     fAccel, fAttachMs, fRounds.lastRequestMs(), fRounds.lastTokenMs(), fLastKeyMs, fLastAccelMs};
  IOLockLock(gAuthLogLock);
  gAuthLog = a;
  IOLockUnlock(gAuthLogLock);
}

void PianoKeyboard::authWake(void *self) { static_cast<PianoKeyboard *>(self)->kickServe(); }

// A change of a property other drivers watch: the counter, and a property-change message to the service's interested clients.
void PianoKeyboard::published(const char *what)
{
  ++fStateChanges;
  setProperty("piano-keyboard-changes", uint64_t(fStateChanges), 32);
  messageClients(kIOMessageServicePropertyChange, const_cast<char *>(what));
}

// A backlight value from Backlight (-1: nothing to send).
void PianoKeyboard::backlight(int value, const char *why)
{
  if (value < 0 || !fAttached || !fCover.running()) return;   // blanked: the unblank sends the level
  sendCommand(kCmdBacklight, uint8_t(value), why);
}

void PianoKeyboard::coverAttached(uint8_t state)
{
  const bool on = connectedBit(state);
  const bool changed = fCover.observeAttach(state);
  const bool start = fSession.begin(fAttached, state, changed);
  // A failed verdict ends the held set, but bit 0 still owns physical
  // presence. Keep accepting the same valid WN8030 input as Linux.
  if (fGate.attach(on) || (changed && fCover.link() == KeyboardLink::failed)) releaseAll();
  if (changed || !fAttachKnown) {
    fAttachKnown = true;
    const KeyboardLink next = fCover.link();
    setProperty("piano-keyboard-link", linkName(next));
    setProperty("piano-keyboard-attached", uint64_t(next == KeyboardLink::ok), 32);
    published("piano-keyboard-attached");  // observers read both properties at this edge
  }
  if (on && !fAttached) fAttachMs = nowMs();
  fAttached = on;
  if (!on) {
    fRounds.detach();
    fPointer.disconnect();
    fAndroidAttachTrace = false;
  }
  if (!on || fCover.link() == KeyboardLink::failed) {
    fTouchSeen = false;
    fBacklight.detach();
  }
  if (!start) return;
  // Reuse children that started successfully. Never republish them, even
  // after a failed sibling or an a2 refresh in the unblank drain.
  if ((!fHid[0] || !fHid[1] || (gArgs.mt && !fMtHid)) && publish()) {
    stage(6, "serving after HID setup");
    setProperty("piano-keyboard-stage", uint64_t(6), 32);
  }
  fBacklight.detach();
  ++fAttaches;
  sendAttachCommands(fBacklight.attach(nowMs()), state);
  fKeepaliveMs = nowMs() + 12000;
}

bool PianoKeyboard::readFrame()
{
  const uint8_t reg = kRegRuntime;
  ++fReads;
  fLastReadMs = nowMs();
  const I2c r = fBus.writeRead(kAddress, &reg, 1, fFrame, kFrameBytes);
  if (r != I2c::ok) {
    ++fReadErrors;
    if (++fConsecutiveErrors <= 5 || fReadErrors % 100 == 0) note("frame read %u: %s (%u errors)", fReads, i2cName(r), fReadErrors);
    if (r == I2c::busBusy) fBus.recover();
    return false;
  }
  fConsecutiveErrors = 0;
  Report reports[24];
  unsigned count = 0;
  const Frame f = unpackFrame(fFrame, reports, 24, &count);
  if (f == Frame::empty) {
    ++fEmpty;
    return false;
  }
  // The trailer checksum is not a condition (Linux checks none): a mismatch is counted, the first ones logged.
  if (!frameSumOk(fFrame) && (++fSumBad <= 5 || fSumBad % 100 == 0))
    note("frame %u: trailer checksum %#04x, the bytes sum to %#04x (%u mismatches; dispatched anyway)", fReads, fFrame[kFrameBytes - 1],
         sum8(fFrame + 2, kFrameBytes - 3), fSumBad);
  if (f != Frame::reports) {
    if (++fBadFrames <= 20 || fBadFrames % 100 == 0)
      note("frame %u: %s (%u reports before it)", fReads, frameName(f), count);
  }
  ++fFrames;
  for (unsigned i = 0; i < count; ++i) dispatch(reports[i]);
  return f == Frame::reports;
}

IOReturn PianoKeyboard::sendKeys()
{
  IOReturn result = kIOReturnSuccess;
  fKeyFilter.deliver([&](const uint8_t *bytes, unsigned length) {
    const IOReturn rc = send(Kind::keyboard, bytes, length);
    if (rc != kIOReturnSuccess) result = rc;
    return rc == kIOReturnSuccess;
  });
  return result;
}

// A touchpad report, or the lift that waited (null: Pointer::lift), to both HID devices.
void PianoKeyboard::touched(const uint8_t *report, uint64_t now)
{
  uint8_t out[2][kPointerBytes];
  CoverMtOut mo;
  CoverMtOut *const mt = gArgs.mt ? &mo : nullptr;
  const unsigned n = report ? fPointer.touch(report, now, out, mt) : fPointer.lift(out, mt);
  // Before either HID route: the first sample of a touch gives no report at all.
  if (fPointer.gpuBoost(now) && fCover.display() != 0 && !__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE))
    piano_gpu_contact_begin();
  for (unsigned i = 0; i < n; ++i) {
    const IOReturn rc = send(Kind::touchpad, out[i], kPointerBytes);
    if (fHid[1] && ++fPointerSent <= 3) note("pointer report %u to macOS: %s", fPointerSent, rc ? "handleReport FAILED" : "handleReport ok");
  }
  // The claimed frames (two or more counted fingers, through the end sequences) to the multitouch device.
  if (mo.frameCount) fMtClock.paced(mtElapsedMs(now));
  for (unsigned i = 0; i < mo.frameCount; ++i) {
    sendMt(mo.frames[i], now);
    if (fDelivery.resync) break;
  }
  // A three-finger swipe (piano-keyboard-gestures=1): Control + the arrow through the keyboard device.
  const Swipe swipe = fPointer.takeSwipe();
  if (swipe != Swipe::none) {
    uint8_t keys[4][kKeyboardBytes];
    const unsigned k = fKeyFilter.shortcut(swipeUsage(swipe), keys);
    IOReturn rc = kIOReturnSuccess;
    for (unsigned i = 0; i < k; ++i) {
      const IOReturn one = send(Kind::keyboard, keys[i], kKeyboardBytes);
      if (one != kIOReturnSuccess) rc = one;
    }
    if (++fSwipesSent <= 50 || fSwipesSent % 20 == 0)
      note("gesture %u: three-finger swipe %s: %s", fSwipesSent, swipeName(swipe), rc ? "handleReport FAILED" : "sent");
  }
  Gesture g;
  if (fPointer.takeGesture(&g)) {   // every one: a problem report carries these lines, and a false click is one touch among hundreds (W-618)
    char gap[80] = "";
    if (g.gaps)
      snprintf(gap, sizeof gap, ", %u empty report%s bridged (%u ms, count %u, flags %02x %02x %02x)", g.gaps, g.gaps == 1 ? "" : "s",
               g.gapMs, g.gapCount, g.gapFlags[0], g.gapFlags[1], g.gapFlags[2]);
    note("touch gesture %u: %u finger%s, %u ms, (%d,%d) -> (%d,%d), travel %u, %u moves, %u scrolls%s%s%s%s%s%s%s%s%s",
         fPointer.gestures(), g.most, g.most == 1 ? "" : "s", g.ms, g.x0, g.y0, g.x1, g.y1, g.travel, g.moves, g.scrolls,
         !g.pressed ? "" : g.pressButton == 2 ? ", pressed (right)" : ", pressed (left)",
         g.tap == 1 ? ", TAP (left click)" : g.tap == 2 ? ", TAP (right click)" : g.tap == 4 ? ", TAP (middle click)" : "",
         g.dragged ? ", a drag after a tap" : "", g.vetoed ? ", tap dropped (a finger on the screen)" : "",
         g.rested ? ", a resting thumb left out" : "", g.typing ? ", ignored (typing)" : "",
         g.swipe != Swipe::none ? ", three-finger swipe " : "", g.swipe != Swipe::none ? swipeName(g.swipe) : "", gap);
  }
}

// The fingers have been away long enough: that was the lift.
void PianoKeyboard::liftTick(uint64_t now)
{
  if (fPointer.liftDue() && now >= fPointer.liftDue()) touched(nullptr, now);
}

void PianoKeyboard::dispatch(const Report &r)
{
  char line[220];
  switch (r.id) {
  case kIdKeyboard: {
    ++fKeys;
    fLastKeyMs = nowMs();
    if (!fGate.pass()) return;   // the cover closed (piano-keyboard-lid-drop=1)
    const uint64_t now = nowMs();
    const bool rollover = fKeyFilter.filter(r.bytes);
    if (!rollover) {
      if (Keys::newKey(fLastKeys, r.bytes)) fPointer.keyTyped(now);   // the typing guard
      if (pianobacklight::keysEnabled()) pianobacklight::step(fBrightness.keyboard(r.bytes), "the cover");   // raw usages
      memcpy(fLastKeys, r.bytes, kKeyboardBytes);
    }
    backlight(fBacklight.input(now), "backlight (a key after idle)");
    const IOReturn rc = sendKeys();
    if (!fAndroidAttachTrace && (fKeys <= 3 || fKeys % 100 == 0))
      note("key report %u to macOS: %s", fKeys, rc ? "handleReport FAILED" : "handleReport ok");
    if (fAndroidAttachTrace && fHid[0])
      note("key report to macOS %u: %s (%#x)", ++fKeyReports, rc ? "handleReport FAILED" : "handleReport ok", rc);
    return;
  }
  case kIdConsumer: {
    ++fConsumer;
    if (!fGate.pass()) return;
    if (fKeyFilter.consumer(le16(r.bytes + 1))) {
      const uint16_t usage = fKeyFilter.consumerUsage();
      backlight(fBacklight.consumer(usage, nowMs()), "backlight (keyboard-brightness key)");
      if (pianobacklight::keysEnabled()) pianobacklight::step(fBrightness.consumer(usage), "the cover");
    }
    const IOReturn rc = sendKeys();
    if (fConsumer <= 20)
      note("consumer %u: %s", fConsumer, rc ? "handleReport FAILED" : "handleReport ok");
    return;
  }
  case kIdTouchpad: {
    ++fTouch;
    if (!fScriptDueMs && (!fGate.pass() || fSession.pad.userDisabled)) return;   // a test's script needs no cover
    if (!fTouchSeen) note("touchpad detected (first report 0x19): a cover with a touchpad");
    fTouchSeen = true;
    const uint64_t now = nowMs();
    liftTick(now);
    // A pause within a touch is either quiet on the line or a worker that was away from it.
    if (fLastTouchMs && fPointer.occupied()) {
      const uint64_t gap = now - fLastTouchMs;
      if (gap >= 40) {
        ++fTouchPauses;
        fTouchPausesBusy += 2 * fWaitedMs < gap;
        setProperty("TouchpadPauses", uint64_t(fTouchPauses), 32);
        setProperty("TouchpadPausesWorkerBusy", uint64_t(fTouchPausesBusy), 32);
      }
    }
    fLastTouchMs = now;
    if (fDelivery.resync) {
      releaseMt();
      if (fDelivery.resync) return;
      fPointer.mtRestart();
    }
    backlight(fBacklight.input(now), "backlight (a touch after idle)");
    touched(r.bytes, now);
    return;
  }
  case kIdMouse: {
    ++fMouse;
    if (!fGate.pass()) return;
    if (!gArgs.mouse || fTouchSeen || fSession.pad.userDisabled) return;
    uint8_t out[kPointerBytes];
    Pointer::mouse(r.bytes, out);
    if (fPointer.mouseGpuBoost(out, nowMs()) && fCover.display() != 0 && !__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE))
      piano_gpu_contact_begin();
    send(Kind::touchpad, out, kPointerBytes);
    return;
  }
  default: break;
  }
  int attached = -1;
  const Vendor v = vendorKind(r, &attached);
  ++fVendor;
  if (v == Vendor::attach) {
    fAttachByte = r.bytes[9];
    const KeyboardLink link = keyboardLink(fAttachByte);
    if (link != fCover.link() || connectedBit(fAttachByte) != fAttached)
      note("attach message: MCU connected byte %#04x (connected bit %u; SW_TABLET_MODE %u; bit 1 %u), link %s: %s",
           fAttachByte, connectedBit(fAttachByte), tabletMode(fAttachByte), (fAttachByte >> 1) & 1, linkName(link),
           hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
    coverAttached(fAttachByte);
  } else if (v == Vendor::accel) {
    fLastAccelMs = nowMs();
    if (++fAccel <= 3 || fAccel % 500 == 0) note("accelerometer %u: %s", fAccel, hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
  } else if (v == Vendor::authRequest || v == Vendor::authInit || v == Vendor::authChallenge) {
    authMessage(v, r);
  } else if (v == Vendor::ack) {
    if (++fAcks <= 12 || fAcks % 100 == 0 || fAndroidAttachTrace)
      note("command ack %u: command %#04x status %u", fAcks, r.bytes[6], r.bytes[7]);
  } else if (v == Vendor::state) {
    if (fAttached && r.bytes[4] == kCmdTouchpad && r.bytes[5] && fSession.pad.onState(r.bytes[6]))
      releaseTouch();
    if (++fStates <= 12 || fStates % 100 == 0 || fAndroidAttachTrace)
      note("command state %u: command %#04x = %02x", fStates, r.bytes[4], r.bytes[6]);
  } else if (r.length > 4 && r.bytes[4] == kAuthS5t1) {   // the cover's answer to the token: its bytes are nobody's business
    note("auth: the cover answered the token (%u bytes, not logged)", r.length);
  } else if (fAndroidAttachTrace) {
    const char *reply = versionReply(r);
    note("%s reply: %u bytes: %s", reply ? reply : "vendor", r.length, hex(r.bytes, r.length, line, sizeof line));
  } else if (fVendor <= 30) {
    note("vendor %#04x (%s): %s", r.id, vendorName(v), hex(r.bytes, r.length < 24 ? r.length : 24, line, sizeof line));
  }
}

// Deadlines are absolute. A busy lid or LED must not postpone the MCU's
// keepalive, an outstanding read or the 5/20 ms Hall observations.
void PianoKeyboard::waitForEdge(uint32_t control, PollMode mode)
{
  const uint64_t now = nowMs();
  const bool running = fCover.running();
  if (running && fReadAgain && fConsecutiveErrors < 50) return;
  Earliest due{};
  if (fCover.enabled() || fCover.retryPending()) due.add(fDisplayReadMs);
  if (running && fAttached) {
    due.add(fKeepaliveMs);
    due.add(fBacklight.deadline());
    due.add(fRounds.deadline());
  }
  due.add(fCover.deadline());
  due.add(fScriptDueMs);
  due.add(fPointer.liftDue());
  if (fHall >= 0 && !fIrq.hall.live() && !fHallDebounce.pending()) due.add(fHallNextMs);
  if (!fIrq.status.live()) due.add(now + fPoll.config().hallMs);
  const bool recovering = fConsecutiveErrors >= 50;
  if (running) {
    if (!fIrq.data.live() && !recovering) due.add(now + fPoll.sleepMs(mode));
    if (fConsecutiveErrors) due.add(fLastReadMs + (recovering ? 1000 : fPoll.readEveryMs(mode)));
  }
  const uint32_t ms = fHallDebounce.waitMs(now, due.waitMs(now));
  fIrq.wait(control, ms, running && !recovering, [&] {
    return __atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE) ||
           (running && !recovering && fIrqWasLow && level(kIrq)) ||
           level(kStatus) != fStatusLevel || hallChangedOnArm();
  });
  fWaitedMs = nowMs() - now;
}

// The next report of a test's script (CoverInject.h), one every kInjectFrameMs, the last one with every finger up.
void PianoKeyboard::playTouch(uint64_t now)
{
  if (!gTouchScriptLock) return;
  IOLockLock(gTouchScriptLock);
  if (fScriptSeen != gTouchScripts) {
    fScriptSeen = gTouchScripts;
    fScriptStartMs = fScriptDueMs = now;
    __atomic_store_n(&gTouchPlaying, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gTouchScriptsTaken, fScriptSeen, __ATOMIC_RELEASE);
  }
  if (!fScriptDueMs || now < fScriptDueMs) {
    IOLockUnlock(gTouchScriptLock);
    return;
  }
  Report r = {};
  r.id = kIdTouchpad;
  r.length = kTouchpadBytes;
  const uint32_t t = uint32_t(now - fScriptStartMs);
  uint8_t bytes[kTouchpadBytes];
  coverInjectReport(gTouchScript, t, bytes);
  r.bytes = bytes;
  const bool last = t >= gTouchScript.totalMs;
  IOLockUnlock(gTouchScriptLock);
  dispatch(r);
  fScriptDueMs = last ? 0 : now + kInjectFrameMs;
  if (last) __atomic_store_n(&gTouchPlaying, 0u, __ATOMIC_RELEASE);
}

void PianoKeyboard::serve()
{
  fStartMs = nowMs();
  fLastReadMs = fStartMs;
  fReadAgain = level(kIrq);  // a frame can predate our first arm
  uint64_t nextDescribe = 15000;
  char why[160] = {};
  if (!fIrq.open(fIrq.status, 95, pinVa(kStatus), pianoirq::tlmm::Trigger::both, why, sizeof why))
    note("serving: gpio95 interrupt unavailable (%s), checking status", why);
  fStatusLevel = level(kStatus);
  setProperty("piano-keyboard-status", uint64_t(fStatusLevel), 32);
  note("awake TLMM interrupts: data %u hall %u status %u", fIrq.data.live(), fIrq.hall.live(), fIrq.status.live());
  __atomic_store_n(&fDisplayChanged, 1u, __ATOMIC_RELEASE);
  note("serving: reports go to macOS");
  lidNotify(!fHall);
  if (fGate.hall(fHall)) note("hall: the cover is closed at start: key and touchpad input dropped until it opens (piano-keyboard-lid-drop=1)");
  __atomic_store_n(&fServing, true, __ATOMIC_RELEASE);
  for (;;) {
    const uint32_t control = fIrq.control.now();
    if (__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) {   // a system sleep: parked until the wake
      sleepPark();
      continue;
    }
    const uint64_t now = nowMs();
    pollHall(now);
    pollHall2(now);
    if (fCover.enabled() || fCover.retryPending()) {   // retries require a known lit display, even with blank=0
      if (__atomic_exchange_n(&fDisplayChanged, 0u, __ATOMIC_ACQ_REL) ||
          (fDisplayReadMs && now >= fDisplayReadMs)) readDisplay(now);
      applyCover(fCover.tick(now), "the display stayed off after the early wake");
    }
    const bool edge = fIrq.data.latched();
    if (edge) {
      fIrq.data.clear();
      if (!fEdgeSeen) note("first gpio97 edge after %llu ms", (unsigned long long)(now - fStartMs));
      fEdgeSeen = true;
      ++fEdges;
      fPoll.activity(now);
    }
    const PollMode before = fPoll.mode(now, fAttached, fHall == 0 || !fCover.running());
    // Drain coalesced frames. A low-to-high level across arm also
    // covers a frame that predates the rising-edge latch.
    ++fPolls;
    const bool high = level(kIrq);
    if (high) ++fIrqHigh;
    const bool levelDue = !edge && !fReadAgain && high && fIrqWasLow;
    fIrqWasLow = !high;
    if (levelDue) ++fLevelReads;
    const bool recovering = fConsecutiveErrors >= 50;
    const uint64_t sinceRead = nowMs() - fLastReadMs;
    const bool due = recovering ? sinceRead >= 1000 :
        edge || levelDue || fReadAgain ||
        ((!fIrq.data.live() || fConsecutiveErrors) &&
         sinceRead >= (fEdgeSeen || fIrq.data.live() ? fPoll.readEveryMs(before) : 100u));
    unsigned burst = 0;
    if (due && !fCover.running()) {   // blanked: the MCU sleeps, nothing is read (an edge is dropped)
      fReadAgain = false;
      fLastReadMs = now;
    } else if (due) {
      do fReadAgain = readFrame();
      while (fReadAgain && ++burst < 8);
      if (fReadAgain || burst) fPoll.activity(now);   // reports came
    }
    if (fCover.retryPending()) {
      const uint64_t retryNow = nowMs();
      // A panel change can arrive during the frame drain. Confirm the light at
      // each hardware deadline without an extra registry read on every poll.
      if (fCover.retryDue(retryNow) || (!fCover.enabled() && !fCover.deadline())) readDisplay(retryNow);
      if (!__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) {
        const uint32_t retriesBefore = fCover.retries();
        applyCover(fCover.retryTick(retryNow), "pogo link retry");
        if (fCover.retries() != retriesBefore) {
          setProperty("piano-keyboard-retry-count", uint64_t(fCover.retries()), 32);
          note("pogo link retry %u: 0x43 link %s, display lit", fCover.retries(), linkName(fCover.link()));
        }
      }
    }
    if (fIrq.status.latched()) fIrq.status.clear();
    const bool status = level(kStatus);
    if (status != fStatusLevel) {
      fStatusLevel = status;
      if (++fStatusChanges <= 50 || fStatusChanges % 100 == 0)
        note("status gpio95 now %u (change %u, %s)", status, fStatusChanges, fAttached ? "attached" : "no cover");
      setProperty("piano-keyboard-status", uint64_t(status), 32);
      published("piano-keyboard-status");
      if (status && !fCover.running()) {   // the MCU's wake request while blanked: wake it early if the display may wake now
        bool latch = false, wake = false;
        const bool answered = policyAnswer(&latch, &wake);
        const bool allowed = wakeNow(answered, wake, fHall, fAttached);
        if (fCover.earlyWakes() < 50 || !allowed) note("status gpio95 rising while blanked: %s (%s)", allowed ? "the MCU wakes" : "the MCU stays asleep",
                                                       answered ? "PianoPolicy's answer" : "own rule: cover open and attached");
        applyCover(fCover.wakeRequest(allowed, nowMs()), "gpio95 rising, the display may wake");
      }
    }
    const uint32_t requests = __atomic_load_n(&fLedRequests, __ATOMIC_ACQUIRE);
    if (requests != fLedSeen) {
      fLedSeen = requests;
      const uint32_t leds = __atomic_load_n(&fLedWanted, __ATOMIC_ACQUIRE);
      const bool caps = leds & kLedCapsLock;
      if (requests <= 20 || requests % 50 == 0)
        note("LED request %u from macOS: %#04x (Caps Lock %s)%s", requests, leds, caps ? "on" : "off",
             caps == fCaps ? ", no change" : fAttached && fCover.running() ? "" : ", sent when the cover runs again");
      if (caps != fCaps) {
        fCaps = caps;
        if (fAttached && fCover.running()) sendCommand(kCmdIndicator, caps ? kLedCapsOn : kLedCapsOff, "caps lock LED");   // else at the unblank
      }
    }
    if (fAttached && fCover.running() && now >= fKeepaliveMs) {
      sendCommand(kCmdKeyboardPower, 1, "keyboard power (every 12 s)");
      fKeepaliveMs = now + 12000;
    }
    playTouch(nowMs());
    liftTick(nowMs());
    backlight(fBacklight.tick(nowMs()), "backlight (idle: off)");
    authTick(nowMs());
    const uint64_t elapsed = now - fStartMs;
    if (elapsed >= nextDescribe) {
      describe(elapsed / 1000);
      nextDescribe = nextDescribe < 60000 ? nextDescribe + 15000 : nextDescribe < 120000 ? nextDescribe + 30000 : nextDescribe + 300000;
    }
    const PollMode mode = fPoll.mode(nowMs(), fAttached, fHall == 0 || !fCover.running());
    fPoll.wake(now, mode);
    PollPlan::Minute minute;
    if (fPoll.takeMinute(&minute) && (++fWakeLogs <= 5 || fWakeLogs % 10 == 0))
      note("idle: %u wakes in %u s, %u TLMM, %u reads, %u frames, data IRQ %u",
           minute.wakes, minute.ms / 1000, fIrq.entries - fIrqWakesAtMinute, fReads, fFrames, fIrq.data.live());
    if (minute.wakes) fIrqWakesAtMinute = fIrq.entries;
    waitForEdge(control, mode);
  }
}

// An acting PianoPolicy's answer (docs/policy.md 5.4): latch (arm gpio95 for a system sleep) and now (gpio95 may wake the display
// now). False without one (absent, or at level 1: decisions only): then the own rule. Looked up by class every 2 s until found.
bool PianoKeyboard::policyAnswer(bool *latch, bool *now)
{
  const uint64_t t = nowMs();
  if (!fPolicy && t >= fPolicyLookupMs) {
    fPolicyLookupMs = t + 2000;
    OSDictionary *match = IOService::serviceMatching("PianoPolicy");
    fPolicy = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (fPolicy) note("PianoPolicy found: its \"piano-policy-keyboard-wake\" decides gpio95's latch and the early MCU wake when it acts");
  }
  if (!fPolicy) return false;
  OSObject *o = fPolicy->copyProperty("piano-policy");
  OSNumber *level = OSDynamicCast(OSNumber, o);
  const bool acting = level && level->unsigned32BitValue() >= 2;
  OSSafeReleaseNULL(o);
  if (!acting) return false;
  bool l = false, n = false;
  if (fPolicy->callPlatformFunction("piano-policy-keyboard-wake", false, &l, &n, nullptr, nullptr) != kIOReturnSuccess) return false;
  *latch = l;
  *now = n;
  return true;
}

// NativeGopDisplay's message (any context, inside its gated power change): only noted for the serving thread.
IOReturn PianoKeyboard::displayInterest(void *target, void *, UInt32 type, IOService *, void *arg, vm_size_t)
{
  if (type != kIOMessageServicePropertyChange) return kIOReturnUnsupported;
  if (!arg || strcmp(static_cast<const char *>(arg), pianodisplay::kPowerKey)) return kIOReturnSuccess;
  PianoKeyboard *k = static_cast<PianoKeyboard *>(target);
  __atomic_store_n(&k->fDisplayChanged, 1u, __ATOMIC_RELEASE);
  k->kickServe();
  return kIOReturnSuccess;
}

// Both wait modes must accept a kick, including the 1 s read-error backoff.
void PianoKeyboard::kickServe()
{
  fIrq.kick();
}

bool PianoKeyboard::panelPublished(void *target, void *, IOService *, IONotifier *)
{
  auto *keyboard = static_cast<PianoKeyboard *>(target);
  __atomic_store_n(&keyboard->fDisplayChanged, 1u, __ATOMIC_RELEASE);
  keyboard->kickServe();
  return true;
}

// Register before sampling. Only a missing notification path needs the
// existing display discovery interval.
void PianoKeyboard::readDisplay(uint64_t now)
{
  fDisplayReadMs = now + 2000;
  if (!fDisplay) {
    if (!fPanelPublished) {
      if (OSDictionary *match = IOService::serviceMatching("NativeGopDisplay")) {
        fPanelPublished = IOService::addMatchingNotification(gIOPublishNotification, match, panelPublished, this, nullptr);
        match->release();
      }
    }
    fDisplay = pianodisplay::copyPanel();
    if (fDisplay) {
      fDisplayInterest = fDisplay->registerInterest(gIOGeneralInterest, &PianoKeyboard::displayInterest, this, nullptr);
      note("found NativeGopDisplay: the MCU's power follows its piano-display-power%s", fDisplayInterest ? " (and its messages)" : "");
    }
  }
  if ((!fDisplay && fPanelPublished) || (fDisplayInterest && pianodisplay::marked(fDisplay))) fDisplayReadMs = 0;
  const int state = pianodisplay::readState(fDisplay);
  applyCover(fCover.display(state, now), state == 1 ? "display on" : state == 0 ? "display off" : "display not known");
}

void PianoKeyboard::applyCover(CoverPower::Step step, const char *why)
{
  if (CoverPower::releasesInput(step)) releaseAll();
  if (step == CoverPower::Step::blank) blank(why);
  else if (step == CoverPower::Step::unblank) unblank(why);
  else if (step == CoverPower::Step::retryUnblank) unblank(why, true);
}

// Ubuntu's panel blank (the stock offsets): keyboard power 0x25 = 0, then the sleep line (gpio3, active low) asserted.
void PianoKeyboard::blank(const char *why)
{
  const bool sent = sendCommand(kCmdKeyboardPower, 0, "keyboard power off (blank)");
  drive(kSleep, false);
  note("blank %u (%s): keyboard power 0x25 = 0 %s, sleep line asserted; no keep-alive and no frame read until the unblank",
       fCover.blanks(), why, sent ? "sent" : "NOT acknowledged");
}

// Ubuntu's unblank: the sleep line released, gpio97 high awaited (<= 100 ms, 1 ms polls, 5 ms more if it had to wait), the pending
// frames drained (dispatched as always: a key that woke it reaches macOS), then the attach command sequence, including the
// attach-state query and Android commands after keyboard power 0x25 = 1 for the 0x43 variant.
void PianoKeyboard::unblank(const char *why, bool retry)
{
  drive(kSleep, true);
  const unsigned waited = ReadyWait::run([] { return level(kIrq); }, [](unsigned ms) { IOSleep(ms); });
  const uint32_t before = fAttaches;
  unsigned drained = 0;
  while (drained < 8 && readFrame()) ++drained;
  fReadAgain = drained == 8;
  if (fAttached && before != fAttaches) return;  // a2 already restored this session
  if (retry) {
    // The drain may have delivered a detach or a good a2. Leave that edge alone.
    if (fCover.retryPending() && !__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE) && pianodisplay::readState(fDisplay) == 1) {
      sendCommand(kCmdKeyboardPower, 1, "keyboard power on (link retry)");
      sendCommand(kCmdQueryAttach, 1, "refresh cover attach state (link retry)");
      fKeepaliveMs = nowMs() + 12000;
    }
    return;
  }
  bool sent = true;
  const char *attachQuery = "skipped";
  if (fAttached) {
    fBacklight.detach();
    sent = sendAttachCommands(fBacklight.attach(nowMs()), fAttachByte, &attachQuery);
  } else {
    sent = sendCommand(kCmdKeyboardPower, 1, "keyboard power on (unblank)");
  }
  fKeepaliveMs = nowMs() + 12000;
  fPoll.activity(nowMs());
  note("unblank %u (%s): sleep line released, gpio97 %s, %u frames drained, keyboard power 0x25 = 1 %s%s, attach-state query %s", fCover.unblanks(), why,
       waited > ReadyWait::kMaxMs ? "NOT high after 100 ms" : waited ? "high after a wait" : "high at once", drained,
       sent ? "sent" : "NOT acknowledged", fAttached ? " (with the LEDs and the backlight)" : "", attachQuery);
}

// docs/power.md 4, on the serving thread (the bus and the pins are its): off's steps, parked until on, on's steps.
void PianoKeyboard::sleepPark()
{
  const uint32_t n = ++fSleeps;
  pollHall(nowMs());
  const CoverPower::Step sleepStep = fCover.sleep(true, nowMs());
  applyCover(sleepStep, "system sleep");
  if (sleepStep == CoverPower::Step::unblank) releaseAll();   // the low phase ended with the MCU awake, input still held
  if (fIrq.hall.ok) fIrq.hall.mask();
  fIrq.data.mask();
  fIrq.status.mask();
  bool latch = false, wake = false;
  const bool answered = policyAnswer(&latch, &wake);
  const LatchDecision d = latchDecision(true, answered, latch, fHall, fAttached);
  const uintptr_t status = pinVa(kStatus);
  fStatusCfg = rd32(status + kIntrCfg);
  wr32(status + kIntrCfg, latchCfg(fStatusCfg, false));
  wr32(status + kIntrStatus, 0);
  unsigned postArmStatus = 0, ackedStatus = 0;
  if (d.arm) {
    wr32(status + kIntrCfg, latchCfg(fStatusCfg, true));
    postArmStatus = rd32(status + kIntrStatus) & 1u;
    wr32(status + kIntrStatus, 0);   // ack the INTR_CFG change (pinctrl-msm.c:1186-1187)
    ackedStatus = rd32(status + kIntrStatus) & 1u;
    if (ackedStatus) {
      wr32(status + kIntrStatus, 0);   // one bounded re-ack if the spurious latch reappears
      ackedStatus = rd32(status + kIntrStatus) & 1u;
    }
  }
  note("sleep %u: scanning stopped, MCU %s; gpio95 latch %s (%s): INTR_CFG %08x -> %08x; post-arm status %u -> acked %u", n,
       fCover.running() ? "running (piano-keyboard-blank=0)" : "blanked", d.arm ? "ARMED" : "off", d.why, fStatusCfg,
       rd32(status + kIntrCfg), postArmStatus, ackedStatus);
  waitForResume();
  // the wake: gpio95's latch read and cleared, its configuration as found, the hall and the display read again
  const bool latched = rd32(status + kIntrStatus) & 1;
  wr32(status + kIntrCfg, latchCfg(fStatusCfg, false));
  wr32(status + kIntrStatus, 0);
  wr32(status + kIntrCfg, fStatusCfg);
  fStatusLevel = level(kStatus);
  setProperty("piano-keyboard-status", uint64_t(fStatusLevel), 32);  // baseline, never a new awake rise
  const uint64_t now = nowMs();
  if (fHall >= 0) {
    if (gHallSimLock) {
      IOLockLock(gHallSimLock);
      const bool was = gHallSim.clearAtWake();
      IOLockUnlock(gHallSimLock);
      if (was) note("hall sim: cleared by the wake: the sensor owns the cover again");
    }
    // A lid can still be moving at resume. Reconcile it through the
    // same settled path as an awake edge before changing the gate.
    fHallDebounce.sample(fHall, fHall, true, now);
  }
  if (fCover.enabled() || fCover.retryPending()) {
    readDisplay(now);
  }
  applyCover(fCover.sleep(false, now), "system wake, the display on or not known");
  fIrqWasLow = !level(kIrq);
  fReadAgain = fCover.running() && (fReadAgain || !fIrqWasLow);
  fLastReadMs = now;
  fPoll.activity(now);
  note("wake %u: serving again; gpio95 %s while suspended, now %u; cover %s; MCU %s", n, latched ? "rose" : "did not rise",
       level(kStatus), fHall < 0 ? "not read" : fHall ? "open" : "closed", fCover.running() ? "running" : "blanked (the display is off)");
}

// off: the control kick ends even an untimed wait (900 ms acknowledgement bound); before serving (or with the bring-up stopped) nothing of ours is
// powered. on: asynchronous, the thread does the rest.
IOReturn PianoKeyboard::setPowerState(unsigned long state, IOService *)
{
  if (!fSleepLock || !__atomic_load_n(&fServing, __ATOMIC_ACQUIRE)) return pianopower::kAckNow;
  IOLockLock(fSleepLock);
  if (state == pianopower::kOff) {
    if (!fSleepWanted) {
      __atomic_store_n(&fSleepWanted, true, __ATOMIC_RELEASE);
      IOLockUnlock(fSleepLock);
      kickServe();
      IOLockLock(fSleepLock);
      uint64_t deadline = 0;
      clock_interval_to_deadline(900, kMillisecondScale, &deadline);
      while (!fParked && IOLockSleepDeadline(fSleepLock, &fParked, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
      }
    }
    const bool parked = fParked;
    IOLockUnlock(fSleepLock);
    if (!parked) note("sleep: the serving thread did not park within 900 ms (it parks at its next pass)");
    return pianopower::kAckNow;
  }
  if (fSleepWanted) {
    __atomic_store_n(&fSleepWanted, false, __ATOMIC_RELEASE);
    IOLockWakeup(fSleepLock, &fSleepWanted, false);
  }
  IOLockUnlock(fSleepLock);
  return pianopower::kAckNow;
}

void PianoKeyboard::describe(uint64_t seconds)
{
  // Two lines: the console cuts a line near 255 characters (attend4's alive line lost its reports-to-macOS field).
  note("alive at %llu s: %s, %u reads (%u frames, %u empty, %u errors, %u bad, %u checksum mismatches), %u edges%s, %u level reads, "
       "irq high in %u of %u polls; irq %u status %u; hall %s; poll %s", seconds, fAttached ? "attached" : "no cover", fReads, fFrames,
       fEmpty, fReadErrors, fBadFrames, fSumBad, fEdges, fEdgeSeen ? "" : " (none yet)", fLevelReads, fIrqHigh,
       fPolls, level(kIrq), level(kStatus), fHall < 0 ? "not read" : fHall ? "open" : "closed",
       pollModeName(fPoll.mode(nowMs(), fAttached, fHall == 0 || !fCover.running())));
  note("alive at %llu s: keys %u (%u rollovers), consumer %u, touch %u (gestures %u, taps %u, vetoed %u, swipes %u/%u), mouse %u, "
       "vendor %u (accel %u, auth %u, acks %u), attaches %u; commands %u (%u failed), reports to macOS %u (%u failed), LED requests %u",
       seconds, fKeys, fKeyFilter.rollovers(), fConsumer, fTouch, fPointer.gestures(), fPointer.taps(),
       fPointer.vetoes(), fPointer.swipes(), fSwipesSent, fMouse, fVendor, fAccel, fAuth, fAcks, fAttaches, fCommands, fCommandErrors,
       fSent, fSendErrors, unsigned(__atomic_load_n(&fLedRequests, __ATOMIC_ACQUIRE)));
  const CoverAuth::Counters &c = fRounds.counters();
  const uint64_t now = nowMs();
  // -1: never. A cover that no longer types while its accelerometer goes on, after about eight requests without a token, is locked.
  note("alive at %llu s: cover auth %s: %u requests (%u without a token), %u tokens, %u failed; service %s; seconds since the attach %d, "
       "request %d, token %d, key %d, accelerometer %d", seconds, gArgs.auth ? "on" : "off", c.requests, c.unanswered, c.tokens, c.failed,
       authServiceName(pianodevauth::state()), ageS(now, fAttachMs), ageS(now, fRounds.lastRequestMs()), ageS(now, fRounds.lastTokenMs()),
       ageS(now, fLastKeyMs), ageS(now, fLastAccelMs));
  if (fHallEdge)
    note("hall: gpio80 edge-latched polls %u (both edges, GPIO_ACTIVE_LOW; %u accepted level changes)", fHallEdges, fHallChanges);
  if (fGate.enabled() || fCover.enabled() || fSleeps)
    note("power at %llu s: input %s (%u reports dropped while closed); MCU %s (%u blanks, %u unblanks, %u early wakes, %u timed out); "
         "%u system sleeps", seconds, fGate.closed() ? "DROPPED (cover closed)" : "passed", fGate.dropped(),
         fCover.running() ? "running" : "blanked", fCover.blanks(), fCover.unblanks(), fCover.earlyWakes(), fCover.earlyTimeouts(), fSleeps);
}
