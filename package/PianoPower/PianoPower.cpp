// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoPower: battery and charging for macOS 27 on piano (SM8750), native at EL1. Design and test plan: docs/drivers/charging.md.
//
// The charger (the buck stage of the PMIH010x PMIC) belongs to the audio DSP's firmware; this processor reads it over SPMI and writes
// only its watchdog (below). The DSP is not running when our UEFI hands over, and without it the PMIC charges on whatever configuration
// the boot stages left (this side also writes the charging enable command: ChargerEnable.h). So there are two levels:
//   piano-power=1  Every 30 s one report on the console: the battery from its two fuel gauges (voltage, current, state of charge,
//                  temperature), the USB-C port from the charger PMIC's Type-C block (attached, a source's Rp), the charger watchdog
//                  and state, the DSP's state from SMEM. The DSP is not started; the only writes are the charger watchdog's (pet, and
//                  the bite's charging stop cleared: piano-power-wdog below), the SPMI observer channel's command and the four gauge
//                  pins' TLMM configuration (taken as GPIOs for the read, then given back).
//   piano-power=2  the same, and the charger: the DSP is started (its images from modem_a, PAS) with GLINK and the IPC router's service
//                  locator, then the charger properties are read every 5 s and the conservative policy of PianoMca.c is applied: input
//                  current limit by charger type (at most 1.5 A at 5 V), charge current 1.0 A through 48 degC then -0.3 A/degC from
//                  49 degC (0.5 A floor, or without a temperature), the charger's enable bit set if it is clear, back to the firmware's own 100 mA / 500 mA on
//                  detach. USB-C port notifications are acknowledged (and handed, read only, to the port-event clients:
//                  PortEvents.c, PianoDp). Nothing else is written.
// The charger watchdog (ChargerWdog.h, docs/drivers/charging-policy.md §18), at both levels: the boot stages leave the charger PMIC's
// BARK/BITE watchdog armed with "a bite disables charging", and nothing pets it natively: the charger stops at about 40 s of every
// boot. piano-power-wdog=2 (default) pets it every quarter of its bark time (4-15 s) from this thread and clears that one bit (MISC
// +0x53 bit 7, read-modify-write, read back), as Linux's SCHG host driver does; =1 pets only; =0 reads and logs only. Every write is
// logged with its before/after values; the battery limits (float, currents, JEITA, safety timer) are not written. 2026-11-12 dev14:
// the watchdog read off (not armed) at a boot that started with the charger already disabled.
// The charging enable command (ChargerEnable.h, charging-policy.md §19), at both levels until the DSP runs: piano-power-chgen=1
// (default) sets CHGR +0x42 bit 0 again when it reads clear while CHGR_CFG2 says the command decides, the charger reads disabled, a
// source is on the port and both packs are below 4350 mV, not full, -9 to below 48 C (at most five a boot); =2 also pulses an enable that
// reads on (bit 0 cleared 2 s, then set; three a boot, two minutes apart); =0 reads only. Every change of CHGR's and MISC's registers
// between two reports is logged ("chgr: changed since"), and a change of the enable command that is not ours says so.
// The charger complex (ChargerFix.h, charging-policy.md §20), at both levels: its seven blocks' configuration logged at start, all of
// them read and diffed with every report, their status every 2 s for the first piano-power-chgwatch seconds (180; 0 none) and after
// each recovery step (the stop's moment), and the picture in the IORegistry (PianoCharger, PianoChargerText, PianoChargerChanges);
// read only. piano-power-chgfix=1 (level 1; default 0) restarts a charger that reads DISABLED with its enable command on: the
// command pulsed (2 s), then AICL restarted (MISC +0x44); =2 also suspends the USB input for 1 s (USBIN +0x40); each step judged by
// the next reading, six attempts a boot, every write read back and logged, no limit written.
// Further boot arguments: piano-power-period=S (report interval, 30; without the argument the log has the reports of the first 5
// minutes and then one every 10 minutes), piano-power-gauge=0 (no gauge reads),
// piano-power-write=0 (level 2 without the charger writes: the DSP runs on its own defaults), piano-power-hv=1 (level 2 also asks a PD
// source with a fixed 9 V PDO for 9 V and then allows 1.6 A), piano-power-fw=DIR (the DSP's images as DIR/adsp.mbn and
// DIR/adsp_dtb.mbn instead of modem_a). Every step logs "PianoPower: ...".
// piano-power-b4pd=1 is the attended, opt-in first B4 step: it selects ChargePolicy, enables fixed-PDO/PPS requests and permits the
// HVDCP3 0x2011=9000 request. It never changes the ADSP lifecycle; level 2's existing start/ready path remains the sole owner.
// At both levels the PMIC RTC is read with every report from the first one after IOBSD is published (RtcReadout.h,
// docs/drivers/rtc.md): its count, enable bit and the date with the offset of piano-rtc-offset=N or else the SDAM cell. Read only;
// the kernel's calendar from it is k27 0060 (piano-rtc=1).
// piano-power-policy=1 (level 2; default 0 keeps the built-in policy above exactly): ChargePolicy.c decides the charger writes instead
// (ChargeLink.h, docs/drivers/charging-policy.md §8): after charger_pd is up and the board configuration is through; the class rows
// (CDP 900 mA), the charge current derated by the warmest battery temperature (the firmware's, the gauges', PianoThermal's battery
// thermistor), the connector and charger thermistors' holds, re-sent on a new generation and after a wake, the sleep and shutdown
// handovers; piano-power-rp=1 uses the Type-C Rp current as the 5 V ceiling up to piano-power-rp-max (3000 mA), with firmware
// AICL and a stepped VBUS fallback (piano-power-ramp=0 uses the legacy 1600 mA cap); piano-power-health=1
// stop at 80 %, resume at 75 % (piano-power-health-stop=N, -resume=N) with the charging-hold assertion. PianoPower then joins the
// power tree. A charger write's answer is awaited piano-power-write-ms (3000; reads 1 s) and one that comes later is still taken.
// With the policy, piano-power-kick=1 (the default; 0 leaves it out) restarts a charger that keeps both packs at 0 mA while the input
// has current to spare (0x2003 = 0, 5 s, then 1; charging-policy.md §17), and every report ends with a `charging:` balance line
// (input, battery, the system by difference) at every level.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "SpmiObserver.h"
#include "PonHistory.h"
#include "ChargerPmic.h"
#include "ChargerWdog.h"
#include "ChargerEnable.h"
#include "ChargerFix.h"
#include "Gauge.h"
#include "ChargePumpImpl.h"
#include "ReverseVbus.h"
#include "PenCharger/PenPower.h"   // the pen transmitter's rail (full-coil-1227)
#include "FirmwareSource.h"
#include "ChargePumpMca.h"
#include "ChargePumpStatus.h"
#include <sys/random.h>     // read_random: the MiPPS challenge and key index   // the pump session (charge/cp-sess): gates, PPS ramp, CC/CV, the exits   // the SC8541 charge pump driver (ChargePump.h), on pack A's bus
#include <sys/sysctl.h>
#include "GaugeAlerts.h"
#include "GaugeOwner.h"
#include "PianoBattery.h"
#include "PianoPowerHid.h"
#include "AcDebounce.h"        // the published external power's debounce and root domain mirror (piano-power-ps-acdebounce/-acsync)
#include "ChargerData.h"       // ChargerData's reasons from the policy (PianoBattery.cpp)
#include "CriticalBattery.h"   // the orderly shutdown at critical battery (piano-power-crit; k27 0088)
#include "BatteryEmergency.h"
#include "Servreg.h"
#include "RtcReadout.h"
#include <PianoPowerContract.h>
#include <PianoBoardTemps.h>
extern "C" {
#include "PianoAdsp.h"
#include "AdspHealth.h"
#include "PianoMca.h"
#include "PianoFwSets.h"   // the firmware known sets (piano-fwset; the MCA ids and the MiPPS gate)
#include "PortEvents.h"
}
#include "UsbcObservation.h"
#include "UsbcRelay.h"   // the USB-C owners for one client kext (package/include/PianoUsbcContract.h, PianoUsbcRelay.cpp)
#include <PianoUsbcArbiter.h>   // the connector plan (the wake-on-plug edge; PianoUsbcRelay.cpp is the same kext's side)
#include "ChargeLink.h"
#include "ChargeHistory.h"
#include "SmcChargeLimit.h"
#include "ChargeControls.h"     // who may set the charge limit and the test hold
#include "ChargeLog.h"
#include "ChargeOffer.h"
#include "ChargeState.h"  // the effective charge state text (machdep.piano_power_charge; c17.3 governance)
#include "WakeOnPlug.h"   // wake-on-plug (piano-power-wake-on-plug, machdep.piano_power_wake_on_plug; owner UX 2026-12-01)
#include "ChargeContract.h"
#include "ChargeMipps.h"            // MiPPS: the engine and its private key file
#include "PianoPowerMippsFile.h"    // generated by build-native-piano-power.sh: PIANO_POWER_MIPPS_FILE 1 with the private pin
#include <PianoFirmware.h>          // the key file: pinned (private build) or the user's own from the ESP (public build)
#if PIANO_POWER_MIPPS_FILE
#include "PianoPowerFirmwarePins.h"
#endif

using namespace pianopower;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last start stage reached, negative when it failed there.
volatile int32_t piano_power_stage = 0;
}

namespace {

struct Args {
  uint32_t level, period, gauge, write, hv, b4pd, unsuspend, ps, psFloor, psInject, board, ucsi, pdoMca;
  bool periodGiven;                      // piano-power-period came from the boot line: every report goes to the log (reportNote)
  bool pdoCanon;                         // piano-power-pdo-canon=1: a firmware list out of source order by its fixed objects
  bool psGuard, psFields, psHealth;
  bool psAcSync, psAcDebounce;           // AcDebounce.h: the root domain's AC mirror, the online flag's drop debounce
  uint32_t policy, rp, health, healthStop, healthResume;
  uint32_t ramp, rpMax, writeMs, kick, ownBus;
  uint32_t wdog, chgen, chgfix, chgwatch;
  uint32_t hvOrder, hvCaps, qc, fvHot;   // charge/pd1 (charging-policy.md §21), each 0 by default
  uint32_t stockTable;                  // piano-power-stock-table (20261130 charge-parity): v1.6.5's stock tables, default 0
  uint32_t hvParity;                    // piano-power-hv-parity (20261130 charge-parity): no 15 s wait before the fixed 9 V ask
  uint32_t pauseArmed;                  // piano-power-pause=1: arms machdep.piano_power_pause (the charge pause, default off)
  uint32_t awake;                       // piano-power-awake (20261130 charge-parity): the attach-based charging hold
  bool wakeOnPlug;                      // piano-power-wake-on-plug (2026-12-01 owner UX): default 1, live machdep.piano_power_wake_on_plug
  bool reverseVbus;
  bool sourceLease;                      // the USB host source lease from the firmware's VBUS (FirmwareSource.h): policy, writes,
                                         // board, UCSI and the own-bus guard on; no switch. reverseVbus = our own SC8541 writes.
  bool healthGiven;                      // piano-power-health came from the boot line (the owner rule: it never does)
  bool mipps;                            // the firmware set carries the MiPPS property ids (ChargeMipps.h), and a proof can come
  bool hasRtcOffset;
  bool rtcStore;                         // piano-rtc-store, 1 by default: keepRtcCell writes the SDAM offset cell
  bool ponHistory;
  uint32_t rtcOffset;
  uint32_t crit, critPct, critMv, critPeriod, critGrace;   // piano-power-crit* (CriticalBattery.h), 2 / act by default
  bool critTest;                                           // piano-power-crit-test=1: the simulated readings (RAM tests only)
};
Args gArgs;

// MiPPS's keys (ChargeMipps.h): read once from the private file through its PRIVATE pin, kept in kernel memory only, never logged.
PianoMippsKeys gMippsKeys;        // the keys (mippsLoadKeys), the engine's (serviceMipps)
char gMippsText[200] = "not run yet";
PianoMipps gMipps;                // the engine (ChargeMipps.h) and its transport: globals (PianoPower's instance is at its size cap)
PianoMcaAux gMippsAux;
bool gMippsActive = false, gMippsWasAttached = false;
uint32_t gMippsAttachSeq = 0, gMippsTriedSeq = 0, gMippsUps = 0;
uint32_t gMippsLink = 0, gMippsReenters = 0;
uint32_t gMippsAttempts = 0;      // authentications started this attach (RCA A6: at most PIANO_MIPPS_MAX_TRIES_PER_ATTACH)
uint8_t gMippsExhausted = 0;      // no further exchange on this attach (piano_mipps_again)
uint32_t gMippsGone = 0;          // exchanges in a row that ended with the source gone; 5 s without a source start the count again
uint64_t gMippsSourceMs = 0;      // a source was last seen
uint32_t gMippsTurnSeq = 0;       // the attach whose exchange has its turn before ordinary PD, and since when (mippsFirstTurn)
uint64_t gMippsTurnMs = 0;
constexpr uint64_t kMippsTurnMs = 10000;
uint64_t gMippsStartMs = 0;       // the last exchange's start
uint64_t gMippsAttachMs = 0;
uint64_t gMippsWakeMs = 0;
uint32_t gPdosLineHash = 0, gPdosLines = 0;
bool gCpFirst = false;            // charge/mipps2: the pump starts from this 5 V (the buck holds its 9 V request)
// charge/mipps2 (cp-first2: the dmesg ring wrapped and the MiPPS lines were lost; McaPDO1-7 read 0 after the swap back): what the
// registry keeps for a later read. The last non-empty 0x21011 list seen and the one before it (replaced only by another non-empty
// list, so a detach or a non-PD source does not wipe them), the last PD RDO that did not decode, and the MiPPS result with its time.
uint32_t gPdoLast[7][3] = {}, gPdoPrev[7][3] = {}, gPdoLastN = 0, gPdoPrevN = 0, gPdoLastOdd = 0, gPdoLastAttach = 0, gPdoLists = 0;
uint64_t gPdoLastMs = 0;
pianopower::ChargeOffers gOffers;   // the lists of this attachment, and the last changes (ChargeOffer.h)
uint32_t gRdoUnmappedLast = 0, gRdoUnmappedClass = 0, gRdoUnmappedCount = 0;
uint64_t gRdoUnmappedMs = 0;
uint32_t gMippsRuns = 0, gMippsResultSeen = 0, gMippsLastError = 0, gMippsLastVerified = 0, gMippsLastAdapter = 0;
uint64_t gMippsDoneMs = 0;
uint32_t gLadderRefusedPps = 0;   // charge/mipps2: pump PPS words refused for naming no advertised APDO
uint8_t gLadderLogged = 0xff, gLadderRefusedLogged = 0;   // the last ladder stage and refusal count logged   // charge/mipps2: the last logged 0x21011 list (logMcaEvents)

// A 0x21011 list as text: "5000/3000,3600-11000/5000" (mV/mA), "-" when empty.
void pdosText(char *buf, size_t cap, const uint32_t (*pdo)[3], uint32_t count)
{
  size_t used = 0;
  strlcpy(buf, "-", cap);
  for (uint32_t i = 0; i < count && i < 7 && used < cap; ++i) {
    const char *const comma = i ? "," : "";
    const int n = pdo[i][0] == pdo[i][1] ? snprintf(buf + used, cap - used, "%s%u/%u", comma, pdo[i][1], pdo[i][2]) :
                                           snprintf(buf + used, cap - used, "%s%u-%u/%u", comma, pdo[i][0], pdo[i][1], pdo[i][2]);
    if (n <= 0) break;
    used += size_t(n);
  }
}

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void readArgs()
{
  gArgs.level = bootArg("piano-power", pianoboot::kDefaultPowerLevel);
  gArgs.ponHistory = bootArg("piano-pon-history", 0) == 1;
  gArgs.period = bootArg("piano-power-period", 0);
  gArgs.periodGiven = gArgs.period != 0;
  if (!gArgs.period) gArgs.period = 30;
  if (gArgs.period < 5) gArgs.period = 5;
  if (gArgs.period > 3600) gArgs.period = 3600;
  gArgs.gauge = bootArg("piano-power-gauge", 1);
  gArgs.write = bootArg("piano-power-write", 1);
  gArgs.hv = bootArg("piano-power-hv", 1);
  if (gArgs.hv > 2) gArgs.hv = 0;
  gArgs.b4pd = bootArg("piano-power-b4pd", 0) == 1;
  gArgs.policy = bootArg("piano-power-policy", 1);
  if (gArgs.b4pd) { gArgs.policy = 1; gArgs.hv = 2; }
  gArgs.unsuspend = bootArg("piano-power-unsuspend", 0);
  gArgs.board = bootArg("piano-power-board", 1);   // the stock board configuration at level 2 with writes (PianoMca.h)
  gArgs.ucsi = bootArg("piano-power-ucsi", 1);     // policy: periodic/event status observer; otherwise legacy per-generation probe
  // policy + observer: a PD sink snapshot takes its source list from the charger firmware (0x21011) when the PPM offers no PDO
  // details (this tablet's UCSI 1.1 PPM: bmOptionalFeatures 0); without it no PD source ever gets a contract (ChargeContract.h)
  gArgs.pdoMca = bootArg("piano-power-pdo-mca", 1);
  // piano-power-pdo-canon: with it, a 0x21011 list that is not in source object order (APDOs first, fixed objects above 9 V left
  // out: the only APDO list seen on this tablet) is read by its fixed objects in voltage order (ChargeContract.h
  // piano_contract_firmware_canon) instead of refused, so fixed 5 V / 9 V contracts validate; APDO objects still never do
  gArgs.pdoCanon = gArgs.pdoMca && bootArg("piano-power-pdo-canon", 1) == 1;
  // Stock buck charging in the strict session (policy=1):
  // the other 9 V object when the mode's own is missing, the stock 9 V rows, QC2/QC3 9 V, and the 48 degC warm float with its hold
  gArgs.hvOrder = bootArg("piano-power-hv-order", 1) == 1;
  gArgs.hvCaps = bootArg("piano-power-hv-caps", 1) == 1;
  gArgs.qc = bootArg("piano-power-qc", 1) == 1;
  gArgs.fvHot = bootArg("piano-power-fv-hot", 1) == 1;
  // Stock current tables (xiaomi_mca.c): the FLOAT/unknown 5 V
  // input row 1000 mA, the JEITA charge-current rows instead of the -300 mA/degC ramp, the hot/cold charging stops without the
  // health mode, the cold float 4500 mV (ChargePolicy.h cfg.stock_table)
  gArgs.stockTable = bootArg("piano-power-stock-table", 1) == 1;
  // charge-parity: the fixed 9 V ask on the first qualifying pass (v1.6.5 has no attach wait), off by default
  gArgs.hvParity = bootArg("piano-power-hv-parity", 1) == 1;
  // charge-parity: the charge pause (v1.6.5's charge_behaviour inhibit-charge): charging off, the charger powering the system
  // at its contract. The boot argument arms the live switch; it is off until machdep.piano_power_pause is set.
  gArgs.pauseArmed = bootArg("piano-power-pause", 1) == 1;
  // charge-parity: the charging hold is attach-based like v1.6.5's wake source (any charger but an SDP/CDP computer port),
  // instead of only inside the battery-health mode
  gArgs.awake = bootArg("piano-power-awake", 1) == 1;
  // owner UX 2026-12-01: plugging external power while the display is dark lights the display. Default on; live switch
  // machdep.piano_power_wake_on_plug; the rules are WakeOnPlug.h (host-tested).
  gArgs.wakeOnPlug = bootArg("piano-power-wake-on-plug", 1) == 1;
  gArgs.reverseVbus = bootArg("piano-power-reverse-vbus", 0) == 1;
  gArgs.mipps = true;
  gArgs.ps = bootArg("piano-power-ps", 1);            // the battery for macOS (PianoBattery.cpp)
  gArgs.psFields = gArgs.ps && bootArg("piano-power-ps-fields", 1) == 1;  // read-only cycle, health and time reporting
  gArgs.psHealth = gArgs.psFields && bootArg("piano-power-ps-health", 1) == 1; // 27.3 logical-pack health input
  gArgs.psFloor = bootArg("piano-power-ps-floor", 0); // the lowest percentage shown on battery (BatteryMap.h)
  if (gArgs.psFloor > 50) gArgs.psFloor = 50;
  gArgs.psInject = bootArg("piano-power-ps-inject", 0); // deterministic bad first publisher cycles for CHGUI A/B
  gArgs.psGuard = bootArg("piano-power-ps-guard", 1) != 0; // keep the plausibility gate on unless explicitly testing the bug
  gArgs.psAcSync = gArgs.ps && bootArg("piano-power-ps-acsync", 1) != 0;          // IOPMrootDomain AC adaptor mirror (AcDebounce.h)
  gArgs.psAcDebounce = gArgs.ps && bootArg("piano-power-ps-acdebounce", 1) != 0;  // PD/PPS renegotiation blips (AcDebounce.h)
  // The orderly shutdown at critical battery (CriticalBattery.h; needs piano-power-ps=1 for its readings): 0 off, 1 everything but
  // the shutdown request (logged "would"), 2 act. Limits and mode are live (machdep.piano_power_crit*).
  gArgs.crit = bootArg("piano-power-crit", 2);
  if (gArgs.crit > 2) gArgs.crit = 0;
  gArgs.critPct = bootArg("piano-power-crit-pct", 3);
  if (!pianopower::critPctValid(int(gArgs.critPct))) gArgs.critPct = 3;
  gArgs.critMv = bootArg("piano-power-crit-mv", 3350);
  if (!pianopower::critMvValid(int(gArgs.critMv))) gArgs.critMv = 3350;
  gArgs.critPeriod = bootArg("piano-power-crit-period", 1800);   // the battery check while asleep (k27 0088) at the soonest (critAsleepPeriod), 0 none
  if (gArgs.critPeriod && (gArgs.critPeriod < 60 || gArgs.critPeriod > 86400)) gArgs.critPeriod = 1800;
  gArgs.critGrace = bootArg("piano-power-crit-grace", 60);       // before the kernel's own halt (powerd's shutdown first)
  if (gArgs.critGrace < 10 || gArgs.critGrace > 600) gArgs.critGrace = 60;
  gArgs.critTest = bootArg("piano-power-crit-test", 0) == 1;
  gArgs.rp = bootArg("piano-power-rp", 1);                  // the Type-C Rp current as the 5 V input ceiling
  gArgs.health = bootArg("piano-power-health", 0);          // with it: stop charging at 80 %, resume at 75 %
  { uint32_t healthRaw = 0;
    gArgs.healthGiven = PE_parse_boot_argn("piano-power-health", &healthRaw, sizeof healthRaw);
    if (gArgs.healthGiven) gArgs.health = healthRaw; }
  gArgs.healthStop = bootArg("piano-power-health-stop", 80);
  gArgs.healthResume = bootArg("piano-power-health-resume", 75);
  // With Rp enabled, firmware AICL or a stepped fallback uses the advertised current up to piano-power-rp-max.
  // piano-power-ramp=0 selects the legacy 1600 mA cap.
  gArgs.ramp = bootArg("piano-power-ramp", 1);
  gArgs.rpMax = bootArg("piano-power-rp-max", PIANO_CHG_RP_ABS_MAX);
  if (gArgs.rpMax < 1500) gArgs.rpMax = 1500;
  if (gArgs.rpMax > PIANO_CHG_RP_ABS_MAX) gArgs.rpMax = PIANO_CHG_RP_ABS_MAX;
  // how long a charger write's answer is awaited (reads: 1 s); 2026-11-12 the firmware answered limit writes after 1 s and applied them
  gArgs.writeMs = bootArg("piano-power-write-ms", 3000);
  if (gArgs.writeMs < 1000) gArgs.writeMs = 1000;
  if (gArgs.writeMs > 5000) gArgs.writeMs = 5000;
  // with the policy: the charging restart (ChargePolicy cfg.kick, charging-policy.md §17): 0x2003 = 0 then 1 when the packs stay at
  // 0 mA with input to spare; piano-power-kick=0 leaves it out
  gArgs.kick = bootArg("piano-power-kick", 1);
  // with the policy (usb-host.md section 6.4, Q17; default 0): our own VBUS (the DSP's boost for a USB device on the port: UCSI says we
  // are the provider, or the PMIC sees a sink's Rd and no Rp) is no source for ChargePolicy (decided as nothing attached) nor for the
  // battery's power source (no "on power" from the bus voltage alone). Require a USB host level that can manage the port.
  const uint32_t usbHostLevel = bootArg("piano-usbhost", pianoboot::kDefaultUsbHostLevel);
  gArgs.ownBus = usbHostLevel >= 3 && usbHostLevel <= 6 && bootArg("piano-power-own-bus", 1) == 1;
  // the charger PMIC's BARK/BITE watchdog (ChargerWdog.h, charging-policy.md §18): 0 read and log only, 1 pet it, 2 (default) pet it
  // and clear "a bite disables charging" (MISC +0x53 bit 7), as Linux's host driver for the SCHG family does
  gArgs.wdog = bootArg("piano-power-wdog", 2);
  if (gArgs.wdog > 2) gArgs.wdog = 2;
  // the charging enable command (ChargerEnable.h, charging-policy.md §19): 0 read and log only, 1 (default) set CHGR +0x42 bit 0 when
  // it reads clear with the charger disabled under command control (the battery below its limits, a source on the port), 2 also
  // pulse an enable that reads on while the charger reads disabled (bit 0 cleared for 2 s, then set)
  gArgs.chgen = bootArg("piano-power-chgen", 1);
  if (gArgs.chgen > 2) gArgs.chgen = 2;
  // the recovery of a charger that reads DISABLED with its enable command on (ChargerFix.h, charging-policy.md §20), level 1 only:
  // 0 (default) none, 1 step A (the enable command pulsed) then B (AICL restarted), 2 also C (the USB input suspended 1 s)
  gArgs.chgfix = bootArg("piano-power-chgfix", 0);
  if (gArgs.chgfix > 2) gArgs.chgfix = 2;
  // the 2 s watch of the charger's state from PianoPower's start, in seconds (0: none; read only)
  gArgs.chgwatch = bootArg("piano-power-chgwatch", 180);
  if (gArgs.chgwatch > 1800) gArgs.chgwatch = 1800;
  gArgs.rtcOffset = 0;
  gArgs.hasRtcOffset = PE_parse_boot_argn("piano-rtc-offset", &gArgs.rtcOffset, sizeof gArgs.rtcOffset);
  // the SDAM offset cell follows the clock (keepRtcCell, docs/drivers/rtc.md §10): 1 (default) on, 0 never written
  gArgs.rtcStore = bootArg("piano-rtc-store", 1) != 0;
  // The firmware known set this boot runs against (firmware/known-sets/, boot arg piano-fwset=os3|os4, default os3): the MCA
  // property ids and the MiPPS gate come from it (PianoMca.c maps through piano_fwset_active at every send and answer).
  char fwset[12] = {};
  PE_parse_boot_argn("piano-fwset", fwset, sizeof fwset - 1);
  piano_fwset_use(fwset);
  const PianoFwSet *fw = piano_fwset_active();
  if (gArgs.mipps && !piano_fwset_mipps(fw)) {
    gArgs.mipps = false;
    snprintf(gMippsText, sizeof gMippsText, "refused (set %s carries no MiPPS ids; plain PD only)", fw->id);
    note("MiPPS: %s", gMippsText);
  }
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoPower: %s\n", line);
}

// The report's own lines (report()), fourteen every 30 s: all of them for the first 5 minutes, then every 10 minutes. A test that asks
// for a period (piano-power-period) or for a verbose log has each one.
bool gReportShown = true;
uint64_t gReportShownMs = 0;
void reportNote(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void reportNote(const char *fmt, ...)
{
  if (!gReportShown) return;
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoPower: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_power_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Elapsed event history includes suspend. Charging policy deadlines stay on uptime.
uint64_t sessionTimeMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
  return ns / 1000000;
}

// Explicit ldr/str, as PianoDwc3 does: every store from a general register.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }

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

// ------------------------------------------------------------------------------------------------------------ SPMI (read only)
Region gCore, gCnfg, gObsv;
uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }
const Io gIo = {nullptr, ioRd, ioWr, ioDelay};

// The three write channels PianoPower maps: the charger MISC APID's (the watchdog, ChargerWdog.h; ChargerFix.h's AICL restart), the
// CHGR APID's (the charging enable command, ChargerEnable.h) and the USBIN APID's (ChargerFix.h's input suspend, piano-power-chgfix
// only), each only when its gates pass (chnls 0x0C500000 + 0x1000 * APID, data +0x10, command +0x00 with opcode 0, status +0x08:
// the arbiter v7 owner-channel write PianoDwc3 and PianoTorch make). The classes' allowlists decide what goes through; this only
// refuses an APID without a mapped channel.
constexpr uint64_t kSpmiChnls = 0x0c500000;
constexpr uint32_t kChnlStride = 0x1000;   // the channel's registers: PianoSpmi.h
struct Chnl {
  Region page;
  int apid;
};
constexpr unsigned kChnlSlots = 4;
// [0] MISC's, [1] CHGR's, [2] USBIN's, [3] the SID 0 SDAM's (its offset cell 0x72 only: keepRtcCell)
Chnl gChnls[kChnlSlots] = {{{nullptr, 0}, -1}, {{nullptr, 0}, -1}, {{nullptr, 0}, -1}, {{nullptr, 0}, -1}};
constexpr unsigned kSdamSlot = 3;
bool mapChnl(unsigned slot, int apid)
{
  if (slot >= kChnlSlots || apid < 0) return false;
  if (gChnls[slot].page.va) return gChnls[slot].apid == apid;   // mapped already (one APID a slot)
  if (!mapRegion(gChnls[slot].page, kSpmiChnls + uint64_t(kChnlStride) * uint32_t(apid), 0x20)) return false;
  gChnls[slot].apid = apid;
  return true;
}
bool chnlWrite(void *, int apid, uint8_t reg, uint8_t value, uint32_t *status)
{
  const Chnl *c = nullptr;
  for (const Chnl &k : gChnls)
    if (apid >= 0 && k.apid == apid && k.page.va) c = &k;
  if (!c) return false;
  // The transaction is PianoSpmi.h's, under the SPMI lock every kext shares (the data, the command and the poll in one hold).
  const uintptr_t va = c->page.va;
  uint32_t st = 0;
  const pianospmi::Result r = pianospmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) { wr32(va + off, v); },
                                               [](unsigned us) { IODelay(us); }, reg, &value, 1, &st);
  if (status) *status = st;
  return r == pianospmi::Result::ok;
}
const SpmiWriter gWriter = {nullptr, chnlWrite};

// The SDAM offset cell (PIANO_RTC_SDAM_OFFSET, 4 bytes LE) over slot kSdamSlot's owner channel, under the SPMI lock; nothing else
// of the SDAM is ever written here (k27 0057/0063/0080 own its restart-reason byte 0x48).
bool sdamCellWrite(int apid, uint32_t cell, uint32_t *status)
{
  if (!mapChnl(kSdamSlot, apid)) return false;
  const uintptr_t va = gChnls[kSdamSlot].page.va;
  const uint8_t b[4] = {uint8_t(cell), uint8_t(cell >> 8), uint8_t(cell >> 16), uint8_t(cell >> 24)};
  uint32_t st = 0;
  const pianospmi::Result r = pianospmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) { wr32(va + off, v); },
                                               [](unsigned us) { IODelay(us); }, PIANO_RTC_SDAM_OFFSET, b, 4, &st);
  if (status) *status = st;
  return r == pianospmi::Result::ok;
}

// ------------------------------------------------------------------------------------------------- the gauges' pins (TLMM)
// TLMM (DT pinctrl@f100000): pin n's configuration at n * 0x1000 (pull 1:0, function 5:2, drive 8:6, output enable 9), its input
// (bit 0) and output (bit 1) at +4 (UniXNU-sheng TouchBoard.h). For the read a pin is a GPIO with the pull-up on, its output value
// 0: a line is released (output disabled) or driven low (output enabled). The bits above 9 stay as they were.
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kTlmmStride = 0x1000, kTlmmPullUp = 3, kTlmmOe = 1u << 9;

struct Pin {
  unsigned gpio;
  Region page;
  uint32_t saved;
};
struct GaugeBus {
  const char *name;   // as the log calls it
  const char *where;  // the DT node
  Pin sda, scl;
};
GaugeBus gBuses[2] = {
    {"A", "i2c@a94000 qup1_se5", {52, {}, 0}, {53, {}, 0}},
    {"B", "i2c@88c000 qup2_se3", {12, {}, 0}, {13, {}, 0}},
};

uint32_t gpioCfg(const Pin &p, bool drive) { return (p.saved & ~0x3ffu) | kTlmmPullUp | (drive ? kTlmmOe : 0); }
bool mapPin(Pin &p) { return mapRegion(p.page, kTlmm + uint64_t(p.gpio) * kTlmmStride, 8); }
void takePin(Pin &p)
{
  p.saved = rd32(p.page.va);
  wr32(p.page.va + 4, 0);                  // output value 0, used only while the output is enabled
  wr32(p.page.va, gpioCfg(p, false));      // a GPIO, released
}
void givePin(Pin &p) { wr32(p.page.va, p.saved); }

void busSda(void *ctx, bool release) { Pin &p = static_cast<GaugeBus *>(ctx)->sda; wr32(p.page.va, gpioCfg(p, !release)); }
void busScl(void *ctx, bool release) { Pin &p = static_cast<GaugeBus *>(ctx)->scl; wr32(p.page.va, gpioCfg(p, !release)); }
bool busReadSda(void *ctx) { return rd32(static_cast<GaugeBus *>(ctx)->sda.page.va + 4) & 1; }
bool busReadScl(void *ctx) { return rd32(static_cast<GaugeBus *>(ctx)->scl.page.va + 4) & 1; }
void busDelay(void *, unsigned us) { IODelay(us); }

// The SC8541 driver once its device id has been read (probeCp): its kick and guard go ahead of any transaction on pack A's bus.
pianopower::Sc8541 *gCpHook = nullptr;   // the driver itself (allocated by probeCp: PianoPower's instance is at its 16 KiB limit)
uint32_t gCpFaults = 0;                  // every fault bit seen this boot (published)
void cpHookFn(void *ctx, I2cBus &bus) { static_cast<pianopower::Sc8541 *>(ctx)->beforeBusTransaction(bus); }
uint64_t cpNowMs(void *) { return nowMs(); }
// machdep.piano_power_pdo_canon: piano-power-pdo-canon live (0/1, root; only with piano-power-pdo-mca), so one boot answers both
// readings of an out-of-order firmware list (an A/B on replug). The worker applies it before each firmware list offer.
int gPdoCanon = 0;
bool gPdoCanonAllowed = false;
int pdoCanonSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = __atomic_load_n(&gPdoCanon, __ATOMIC_ACQUIRE);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if ((v != 0 && v != 1) || (v && !gPdoCanonAllowed)) return EINVAL;
  __atomic_store_n(&gPdoCanon, v, __ATOMIC_RELEASE);
  return 0;
}
struct sysctl_oid gPdoCanonOid;
bool gPdoCanonRegistered = false;
// machdep.piano_power_pause: the charge pause (v1.6.5's charge_behaviour inhibit-charge), root, armed by piano-power-pause=1.
// Applied by the worker to the policy's config each pass; the pump session refuses to run while it is set.
int gPause = 0;
bool gPauseAllowed = false;
int pauseSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = __atomic_load_n(&gPause, __ATOMIC_ACQUIRE);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if ((v != 0 && v != 1) || (v && !gPauseAllowed)) return EINVAL;
  __atomic_store_n(&gPause, v, __ATOMIC_RELEASE);
  return 0;
}
struct sysctl_oid gPauseOid;
bool gPauseRegistered = false;

// machdep.piano_power_wake_on_plug: the display wake on an external-power attach (owner UX 2026-12-01; WakeOnPlug.h), default 1
// (piano-power-wake-on-plug=0 for off). The worker reads it every pass; the edges, the display and cover checks and the 10 s
// rate limit are WakeOnPlug.h's, host-tested. Registered with the charger's other live switches (level 2, startCharger).
int gWakeOnPlug = 1;
int wakeOnPlugSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = __atomic_load_n(&gWakeOnPlug, __ATOMIC_ACQUIRE);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  __atomic_store_n(&gWakeOnPlug, v, __ATOMIC_RELEASE);
  return 0;
}
struct sysctl_oid gWakeOnPlugOid;
bool gWakeOnPlugRegistered = false;

// The battery publication's gauge half (GaugeOwner.h). Globals: PianoPower's instance is at its size cap; PianoPower's thread only.
pianopower::GaugeOwner gGaugeOwner;
pianopower::ChargingShown gChargingShown;
pianopower::GaugeShown gGaugeShown = pianopower::GaugeShown::complete;   // the last one, for the log
uint32_t gPackCalendarSec = 0;                                          // when fPack was sampled (0: the calendar was not up)

// ---- the orderly shutdown at critical battery (CriticalBattery.h; docs/drivers/charging.md "Critical battery") ----
// Globals: PianoPower's instance is at its size cap. The watch runs on PianoPower's thread (critStep, from each battery publication);
// the sysctls only read it or set the live values below.
pianopower::CritWatch gCrit;
int gCritMode = 0, gCritPct = 3, gCritMv = 3350;              // machdep.piano_power_crit, _pct, _mv
int gCritSimPct = -1, gCritSimMv = -1, gCritSimBattery = 0;   // machdep.piano_power_crit_sim_* (piano-power-crit-test=1 only)
uint32_t gCritPeriodSent = ~0u;                                // the battery check last given to the kernel (~0: never)
IOReturn gCritSchedAnswer = kIOReturnSuccess;                 // its answer
bool gCritSchedTold = false;                                   // the kernel was told at least once
IOPMDriverAssertionID gCritHoldId = 0;
bool gCritHoldOn = false;
uint32_t gCritLastPct = 0, gCritLastMv = 0;
bool gCritLastKnown = false, gCritLastExternal = false, gCritSimSeen = false;
const char *gCritLastWhy = "no reading yet";
uint64_t gCritLastLogMs = 0;
char gCritWhy[120] = "";
enum : int { kCritOidMode, kCritOidPct, kCritOidMv, kCritOidSimPct, kCritOidSimMv, kCritOidSimBattery, kCritOidState, kCritOids };
struct sysctl_oid gCritOid[kCritOids];
bool gCritRegistered = false;

int critIntSysctl(struct sysctl_oid *oidp, void *, int which, struct sysctl_req *req)
{
  int *const slot[] = {&gCritMode, &gCritPct, &gCritMv, &gCritSimPct, &gCritSimMv, &gCritSimBattery};
  if (which < 0 || which >= kCritOidState) return EINVAL;
  int v = __atomic_load_n(slot[which], __ATOMIC_ACQUIRE);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  bool ok = false;
  switch (which) {
    case kCritOidMode: ok = v >= 0 && v <= 2; break;
    case kCritOidPct: ok = pianopower::critPctValid(v); break;
    case kCritOidMv: ok = pianopower::critMvValid(v); break;
    case kCritOidSimPct: if (!gArgs.critTest) return EPERM; ok = v >= -1 && v <= 100; break;
    case kCritOidSimMv: if (!gArgs.critTest) return EPERM; ok = v == -1 || (v >= 2500 && v <= 4600); break;
    case kCritOidSimBattery: if (!gArgs.critTest) return EPERM; ok = v == 0 || v == 1; break;
  }
  if (!ok) return EINVAL;
  __atomic_store_n(slot[which], v, __ATOMIC_RELEASE);
  return 0;
}

int critStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char buf[640];
  const int mode = __atomic_load_n(&gCritMode, __ATOMIC_ACQUIRE);
  const pianopower::CritPhase ph = gCrit.phase();
  snprintf(buf, sizeof buf,
           "mode %d (%s); limits %d %% / %d mV (band +2 %% / +100 mV), confirm 60 s and 3 readings; last reading: %s, %u %%, %u mV, "
           "%s; %s; phase %s, held %s, readings %u, below %llu ms; episodes %u, asks %u, cancels %u; battery check %u s (kernel "
           "%s); grace %u s; simulation %s (pct %d, mV %d, battery %d)\n",
           mode, mode == 2 ? "acts" : mode == 1 ? "would: everything but the shutdown request" : "off", __atomic_load_n(&gCritPct, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gCritMv, __ATOMIC_ACQUIRE), gCritLastKnown ? "known" : "none", gCritLastPct, gCritLastMv,
           gCritLastExternal ? "on external power" : "on battery", gCritLastWhy,
           ph == pianopower::CritPhase::asked ? "asked" : ph == pianopower::CritPhase::below ? "below" : "idle",
           gCrit.holding() ? "yes" : "no", gCrit.readings(), (unsigned long long)gCrit.belowMs(sessionTimeMs()), gCrit.episodes(),
           gCrit.asks(), gCrit.cancels(), gCritPeriodSent == ~0u ? 0u : gCritPeriodSent,
           !gCritSchedTold ? "not told" : gCritSchedAnswer == kIOReturnSuccess ? "took it" : gCritSchedAnswer ==
           kIOReturnUnsupported ? "has no scheduled wakes (piano-sleep-sched=1, k27 0088)" : "refused it", gArgs.critGrace,
           gArgs.critTest ? "allowed (piano-power-crit-test=1)" : "off", __atomic_load_n(&gCritSimPct, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gCritSimMv, __ATOMIC_ACQUIRE), __atomic_load_n(&gCritSimBattery, __ATOMIC_ACQUIRE));
  return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

void critRegister()
{
  if (gCritRegistered) return;
  static const struct { const char *name, *descr; } kOids[kCritOids] = {
    {"piano_power_crit", "PianoPower: the orderly shutdown at critical battery: 0 off, 1 everything but the request, 2 act (root)"},
    {"piano_power_crit_pct", "PianoPower: critical battery charge limit, 0..20 % (0: none; root)"},
    {"piano_power_crit_mv", "PianoPower: critical battery lower-pack voltage limit, 0 or 3000..3700 mV (root)"},
    {"piano_power_crit_sim_pct", "PianoPower: a simulated charge -1 / 0..100 (piano-power-crit-test=1 only; root)"},
    {"piano_power_crit_sim_mv", "PianoPower: a simulated pack voltage -1 / 2500..4600 mV (piano-power-crit-test=1 only; root)"},
    {"piano_power_crit_sim_battery", "PianoPower: 1 treats external power as battery (piano-power-crit-test=1 only; root)"},
    {"piano_power_crit_state", "PianoPower: the critical battery watch: limits, last reading, phase, counters"},
  };
  for (int i = 0; i < kCritOids; ++i) {
    struct sysctl_oid &o = gCritOid[i];
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = i == kCritOidState ? int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_OID2 | CTLFLAG_LOCKED)
                                    : int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = i;
    o.oid_name = kOids[i].name;
    o.oid_handler = i == kCritOidState ? critStateSysctl : critIntSysctl;
    o.oid_fmt = i == kCritOidState ? "A" : "I";
    o.oid_descr = kOids[i].descr;
    o.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
  }
  gCritRegistered = true;
}

// machdep.piano_power_charge: the effective charge state (ChargeState.h; c17.3 governance — the verify reads
// the state, not the boot line).
struct sysctl_oid gChargeOid;
IOLock *gChargeLogLock;
char gBuckText[2][7168], gPsText[512];   // a line that finds no room here goes to the log every time
char gMcaIdsText[128] = "not asked yet";   // mcaIdsText at the last link-up (logMcaEvents)
uint32_t gMcaIdsLink;
unsigned gBuckPublished;
int chargeStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  constexpr size_t capacity = 128 + 16 + sizeof gMcaIdsText + sizeof gBuckText[0] + sizeof gPsText;
  if (!req->oldptr) return SYSCTL_OUT(req, nullptr, capacity);
  char *buf = static_cast<char *>(IOMallocData(capacity));
  if (!buf) return ENOMEM;
  piano_charge_state_text(buf, 128, int(gArgs.healthGiven), gArgs.health);
  if (gChargeLogLock) {
    IOLockLock(gChargeLogLock);
    strlcat(buf, "usb-c-ids: ", capacity);
    strlcat(buf, gMcaIdsText, capacity);
    strlcat(buf, "\n", capacity);
    strlcat(buf, gBuckText[gBuckPublished], capacity);
    strlcat(buf, gPsText, capacity);
    IOLockUnlock(gChargeLogLock);
  }
  const int err = SYSCTL_OUT(req, buf, strlen(buf) + 1);
  IOFreeData(buf, capacity);
  return err;
}

void chargeRegister()
{
  if (gChargeOid.oid_parent) return;
  gChargeLogLock = IOLockAlloc();
  gChargeOid.oid_parent = &sysctl__machdep_children;
  gChargeOid.oid_number = OID_AUTO;
  gChargeOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_OID2 | CTLFLAG_LOCKED);
  gChargeOid.oid_arg1 = nullptr;
  gChargeOid.oid_name = "piano_power_charge";
  gChargeOid.oid_handler = chargeStateSysctl;
  gChargeOid.oid_fmt = "A";
  gChargeOid.oid_descr = "PianoPower: the effective charge state: health limit, full charge and the float, each with its source";
  gChargeOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gChargeOid);
}
struct SourcePower {
  ReverseVbus gate;                      // our own SC8541 writes (piano-power-reverse-vbus only)
  FirmwareSource fw;                     // the permit: the firmware's VBUS witnesses (FirmwareSource.h)
  uint32_t link = 0, dropped = 0, retired = 0, permit = 0, ticket = 0, generation = 0;
  uint64_t notifyAt = 0, boostChangeAt = 0, expires = 0, confirmBy = 0;
  uint64_t boostAt = 0, gateAt = 0, pluginAt = 0, penAt = 0, dryAt = 0;
  uint64_t busAt = 0, ibusAt = 0, modeAt = 0, snkSrcAt = 0;   // the firmware witness readings' answers
  uint32_t notifySeq = 0;
  uint8_t notifyCc = 0;
  FwSourceWhy lastWhy = FwSourceWhy::noRequest;
  uint32_t loggedTicket = 0;
  bool on = false, revoked = false, wet = false, outstanding = false;

  void invalidate(uint32_t newLink)
  {
    link = newLink;
    on = false;
    revoked |= ticket != 0;
    boostAt = gateAt = pluginAt = penAt = dryAt = boostChangeAt = 0;
    busAt = ibusAt = modeAt = snkSrcAt = 0;
  }
};
SourcePower gSourcePower;

// The pump session (ChargePumpSession.h) is allocated with the driver (probeCp).
struct CpSession {
  PianoCpState st{};
  PianoCpPlan plan{};
  PianoCpSys sys{};
  piano_cp_in drv{};
  uint32_t attachSeq = 0, renewSeq = 0, faultsCarry = 0;
  bool wasAttached = false;
  bool ppsPending = false;        // the session's PPS word queued and not answered
  uint32_t ppsWord = 0, ppsTaken = 0;
  uint32_t buckCycle = 0;
  uint64_t busReadMs = 0, attachMs = 0, revokedAuthMs = 0;
  const char *missingShown = nullptr;   // the missing part of an unverified session's proof last logged
  uint64_t sessionStartMs = 0;    // chgalign B2: this session's EV_START; the post-start verified re-read is newer than it
  uint32_t budgetMa = 0;          // the budget the log last showed (each step up/down logs once)
  CpMcaObservation mca;
  CpMcaPpsAck ppsAck;
  bool proved = false;            // the last pass saw this attach's proof, passed or ordinary PD: gCpFirst answers for it
  uint8_t turnGate = PIANO_CPS_GATE_OPEN;   // the gate that gave the source to the buck, on which attach, and how long the pump's turn had lasted
  uint32_t turnSeq = 0, turnMs = 0;
  uint64_t stopAskedMs = 0;       // the driver was told to stop and has not proved it yet
  uint32_t stopProofMs = 0;       // how long the last proof took
  uint64_t reqMs = 0, nextMs = 0, packsMs = 0, boardMs = 0, powerLogMs = 0;
  uint8_t limitLogged = 0;        // the limit that line named
  GaugeReading packs[2];
  uint64_t packOkMs[2] = {};    // each pack's last good reading
  piano_board_temps board{};    // PianoThermal's last round, read by the session's own clock (not the policy's snapshot)
  bool boardOk = false;
  PortState port{};             // the charger PMIC's Type-C block, read with it
  bool portOk = false;
  uint8_t trip[PIANO_CP_STAT_BYTES] = {};   // the chip's registers 0x13..0x1c at the last end that came with a protection flag
};
CpSession *gCpSess = nullptr;

// The ADSP thread never touches the charger worker's codec or the gauge
// bus. Serialize the last send check and enqueue with a foldback pause.
// ADSP callbacks run outside the client queue lock (PianoAdsp.cpp).
PianoMcaOfferWatch gOffer{};
IOLock *gOfferLock = nullptr;
PianoAdspChannel *gOfferChannel = nullptr;
uint32_t gWatching = 0;
// What the transport was seen to take, for PianoCharge (publishVotes): milliseconds on this side of GLINK, not at the charger.
struct TransportTimes {
  uint32_t portMs, portMaxMs;                            // the last answered port request, the slowest
  uint64_t offerAt, foldedAt, zeroAt, ackAt, readAt;     // the offer read in flight; the last foldback and its zero input limit
  uint32_t offerMs, offerMaxMs, folds;
  uint64_t noticeAt, stopAt;                             // the firmware's word of another list, the pump told to stop for the last foldback
  uint32_t notices;
} gTimes;                                                // the offer's under gOfferLock, the port's the worker's own
void watchOffer(PianoAdspChannel *channel, uint32_t word)
{
  if (!gOfferLock) return;
  IOLockLock(gOfferLock);
  const bool start = word && !gOffer.word;
  piano_mca_watch_set(&gOffer, word);
  gOfferChannel = channel;
  __atomic_store_n(&gWatching, word != 0, __ATOMIC_RELEASE);
  IOLockUnlock(gOfferLock);
  if (start) piano_adsp_wake();
}
// The offer the running session stands on was withdrawn or replaced.
inline bool offerFolded()
{
  if (!__atomic_load_n(&gWatching, __ATOMIC_ACQUIRE)) return false;
  IOLockLock(gOfferLock);
  const bool folded = gOffer.folded;
  IOLockUnlock(gOfferLock);
  return folded;
}
uint32_t gSourceWarm = 0;          // the charger's own temperature flag as last notified: 1 normal, 2 warning, 3 over (0: never)
constexpr size_t kPumpText = 704;   // ChargePumpStatus.h's line

GaugeReading readBus(GaugeBus &b, bool readTimes = false)
{
  takePin(b.scl);
  takePin(b.sda);
  IODelay(20);
  const I2cIo io = {&b, busSda, busScl, busReadSda, busReadScl, busDelay};
  I2cBus bus(io);
  if (&b == &gBuses[0] && gCpHook && !gSourcePower.gate.ownsHardware()) bus.setHook(cpHookFn, gCpHook);
  GaugeReading g = readGauge(bus, readTimes);
  givePin(b.sda);
  givePin(b.scl);
  if (g.wordRereads)
    IOLog("PianoPower: GaugeWordReobserveV1 pack=%s first=%#x/%u tried=%#x credible=%#x reads=%u final-valid=%u soc=%d mv=%d error=%u failed=%#x\n",
          b.name, g.firstRetryCommand, g.firstRetryValue, g.wordRetryMask, g.wordRetryValid, g.wordRereads,
          unsigned(g.ok), g.socPct, g.voltageMv, unsigned(g.error), g.failedCommand);
  return g;
}

}  // namespace

extern "C" uint32_t piano_power_offer_poll(void)
{
  if (!__atomic_load_n(&gWatching, __ATOMIC_ACQUIRE)) return 0;
  uint8_t packet[PIANO_MCA_REQUEST_BYTES];
  IOLockLock(gOfferLock);
  const uint64_t now = nowMs();
  const uint32_t n = piano_mca_watch_next(&gOffer, now, packet);
  if (n && piano_adsp_send(gOfferChannel, packet, n)) {
    gOffer.pending = 0;
    gOffer.due_ms = now + 10;
  } else if (n) {
    gTimes.offerAt = now;
    if (gOffer.folded && !gTimes.zeroAt) gTimes.zeroAt = now;
  }
  const uint32_t delay = !gOffer.word || gOffer.paused ? 0 :
                         gOffer.due_ms > now ? uint32_t(gOffer.due_ms - now) : 10;
  IOLockUnlock(gOfferLock);
  return delay;
}

// This kext's one SPMI lock, on the shared words with its tag (PianoSpmi.h declares it: under -fapple-kext the header's `inline`
// variable was a private copy in every translation unit, so the kext's counts would have been split between them).
constinit PianoSpmiLock piano_spmi_kext_lock = piano_spmi_kext_lock_init();

// ------------------------------------------------------------------------------------------------------------ the service
class PianoPower : public IOService {
  OSDeclareDefaultStructors(PianoPower)

  // SPMI
  Arbiter fArbiter;
  ChargerLayout fCharger;
  bool fSpmi = false;
  ChargerWdog fWdog;   // the charger's watchdog (ChargerWdog.h)
  ChargerEnable fChgEn;   // the charging enable command (ChargerEnable.h)
  RtcReading fRtc;
  bool fRtcProbed = false;
  bool fPdosLine = false;   // the PD source's PDO list has been logged this charger generation (logMcaEvents)
  // gauges
  bool fGauges = false;
  ChargeLog fLog;
  GaugeReading fPack[2];
  PackReading fBattery;
  pianopower::BatteryHeat fHeat;   // the battery's temperature from all its sensors (BatteryHeat.h); this kext's worker alone
  uint32_t fHeatCycle = 0;
  bool fDesignNoted = false;
  pianopower::PowerMean fInputMean, fBatteryMean;
  // the DSP and its charger properties (level 2)
  PianoMca fMca;
  PianoChargeContract fContract{};
  uint8_t fContractLoggedStage = 0xff;
  uint32_t fContractLogCount = 0;
  uint64_t fContractRefresh = 0;
  // piano-power-pdo-mca: the firmware list offered, and the contracts it made, each logged on change (bounded)
  uint8_t fPdoOfferLogs = 0, fPdoOfferLoggedN = 0xff, fPdoContractLogs = 0, fPdoContractLoggedValid = 0xff;
  uint32_t fPdoContractLoggedRdo = 0;
  IOLock *fConfigLock = nullptr;
  struct ChargeRequest {uint32_t enabled, stop, resume, mode, inhibit, revision; SmcChargeLimit chls{}; bool keepInhibit;} fConfigRequest{};
  SmcChargeState fChls{};  // worker only, mirrored as one OSNumber for selector 2
  uint64_t fChlsShown = ~uint64_t(0);
  bool fConfigPending = false;
  uint32_t fConfigRevision = 0;
  // the native 27.3 ship-limit surface (20261201-smc-battery): queueShipLimit maps the one-number form into the same request,
  // shipLimitSet mirrors the applied state on this node for the AppleSMC stand-in's 'BSEC'/'BSCL'/'BSEI' keys (change-detected).
  uint8_t fShipShown = 0xff;       // the scalars last shown: bit0 enabled, bit1 hold (0xff: never)
  uint32_t fShipStopShown = ~0u;
  IOReturn queueShipLimit(uint32_t raw, SmcChargeLimit chls = {});
  void shipLimitSet(bool enabled, uint32_t stop, bool hold);
  uint64_t fInhibitUntil = 0;
  int32_t fConfigError = 0;
  uint32_t fStatusSeq = 0;
  uint8_t fCpCtrl = 0;
  bool fCpCtrlHeld = false;         // this sample's control-byte read failed; fCpCtrl is a reading younger than GaugeAlerts::kKeepMs
  void serviceCp(uint64_t now);
  void serviceSource(uint64_t now);
  void servicePen(uint64_t now);
  // A USB loan or the pen's rail has the port: the charging policy, MiPPS and the pump stand down.
  bool portHeld() const { return fMca.source_blocks_writes || pianopen::penPowerDirty(); }
  // G3 (P7): the settle view the reverse gate and the observation's POWER_SETTLED flag share: no codec write, MiPPS work,
  // enable pulse or charger fix in flight, and no pump session or pump switch holding the source.
  void sourceSettleView(bool &settled, bool &forward) const;
  bool chargingSettled() const;
  void runCpSession(uint64_t now, I2cBus &bus);
  void pumpText(char *buf, size_t cap) const;
  int32_t pumpInputMw() const;
  void serviceMipps(uint64_t now);
  const char *mippsWait(uint64_t now) const;
  bool mippsEligibleNow(uint64_t now) const;
  bool mippsFirstTurn(uint64_t now) const;
  void mippsText(char *buf, size_t cap, uint64_t now) const;
  bool mippsResultCurrent() const;
  bool mippsExchangeCurrent() const;
  bool mippsFailedCurrent() const;
  bool cpAnswered(uint64_t now);
  void filterCpWrites(uint64_t now);
  bool cpMcaAuthCurrent() const;
  bool cpStandardCurrent(uint64_t now, bool *unavailable = nullptr, bool holding = false, bool buck = false) const;
  bool buckStandardCurrent(uint64_t now) const;
  bool cpMcaAuthPending(uint64_t now) const;
  void probeCp();
  GaugeAlerts fAlerts;
  uint32_t fSafetyValid = 0;
  uint64_t fSafetyMs = 0;
  bool fHandoverFault = false;   // latched diagnostic for sleep or shutdown handover timeouts
  void applyChargeRequest(uint64_t now);
  void sampleSafety(uint64_t now, I2cBus *cpBus = nullptr);
  ChargeHistory fHistory{};
  uint64_t fPackContinuousMs = 0;
  void recordCharge(const LinkView &v, const LinkOutcome &o);
  void publishLastCharge();
  void publishCharge(uint64_t now, const piano_board_temps *board);
  void publishVotes(OSDictionary *d);
  void followOffers(uint64_t now, int32_t inMw);
  void sourceListsText(char *text, size_t size, uint64_t now) const;

  PianoAdspChannel *fChannel = nullptr;
  IOSimpleLock *fRingLock = nullptr;
  static constexpr unsigned kRing = 8;
  // Keep the full receive ring outside the IOService's 16 KiB typed-allocation limit.
  struct McaRing {struct {uint32_t length; uint8_t data[PIANO_ADSP_MAX_MESSAGE]; uint64_t receivedMs; uint32_t panEpoch;} entries[kRing];};
  McaRing *fRing = nullptr;
  unsigned fRingHead = 0, fRingCount = 0;
  uint32_t fDropped = 0;
  volatile uint32_t fLinkUp = 0, fLinkChanged = 0;
  bool fLinkLost = false; // under fRingLock: the channel went away, however briefly
  uint32_t fPanEpoch = 0, fPanDrained = 0, fPanSleep = 0; // epoch: the link the owner was heard on
  bool fPanLost = false; // under fRingLock
  uint32_t fPanSeq[PIANO_MCA_PAN_PORTS]{}, fPanSentSeq = 0;
  uint64_t fPanAt[PIANO_MCA_PAN_PORTS]{}, fPanSentAt = 0;
  void cancelPan();
  void requeuePan(bool enable);
  bool fWasUp = false;
  // the charger_pd gate (serviceMca): the channel's state, since when, whether the 60 s fallback was taken, the generation linked
  bool fChannelUp = false, fGateTimedOut = false;
  uint64_t fChannelSinceMs = 0;
  uint32_t fPdUpsLinked = 0;
  uint64_t fCycleStarted = 0;
  uint64_t fRequestDue = 0, fPanDue = 0, fUcsiDue = 0, fCycleDue = 0, fReadyWarnDue = 0;
  uint32_t fUcsiNotesLogged = 0;
  uint32_t fIgnoredSeen = 0, fIgnoredLogged = 0;   // the charger answers that matched no request: the first 8 are logged
  uint32_t fNotifyLogged = 0;                       // charger notifications logged (the OTG ones always; others the first 256)
  uint64_t fStartMs = 0;

  bool probeSpmi();
  void mippsLoadKeys();
  void surveyChargerBlocks();
  void startWdog();
  void wdogWriteLine(const char *what, const WdogWrite &r);
  void wdogLine(char *line, size_t size, uint64_t t);
  void startChgen(const WdogView &v);
  void chgenWriteLine(uint64_t t, const ChgEnWrite &r);
  void chgenStep(uint64_t t, const PortState *p, char *why, size_t whySize);
  char fChgenWhy[96] = "";   // the last report's reason for no enable write while the charger read disabled
  ChgEnInputs chgenInputs(const PortState *p);
  // The charger complex (ChargerFix.h, charging-policy.md §20): its snapshot with every report, the 2 s watch of its state, the
  // recovery (piano-power-chgfix), and the picture in the IORegistry (PianoCharger, PianoChargerText, PianoChargerChanges).
  ChargerComplex fCx;
  ChargerWatch fWatch;
  ChargerFix fFix;
  CxSnapshot fCxLast;
  bool fCxHave = false;
  bool fUsbInDisagree = false;   // publishBattery logged the firmware-online vs USBIN-plugin disagreement (chg-stuck); edge-triggered
  static constexpr unsigned kChanges = 8;
  char fChanges[kChanges][300] = {};
  unsigned fChangesNext = 0, fChangesCount = 0;
  void startFix();
  void fixPoll(uint64_t now);
  void fixEventLine(uint64_t now, const FixEvent &ev);
  void watchLine(const CxTransition &x);
  void keepChange(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
  void publishCharger();
  void readRtcLine(char *line, size_t size);
  void keepRtcCell(uint64_t t);
  uint32_t fRtcCellWrites = 0, fRtcCellFailures = 0;
  void surveyAdsp();
  void probeGauges();
  void sampleGauges(bool readTimes = false);
  void heatPacks(GaugeReading *packs, uint64_t now);
  void powerText(char *text, size_t size, uint64_t now, int32_t inMw, int32_t batMw);
  void heatLine(char *text, size_t size) const;
  void heatOthers(const piano_board_temps &board, bool ok, uint32_t boardAge, uint64_t now);
  void givePacks();
  void report();
  void reportComplex(uint64_t t);   // the charger complex's snapshot and line, off report()'s frame
  void startCharger();
  void serviceMca(uint64_t now);
  void stepQuiet(uint64_t now);
  // Raised per link of the codec until it is configured; the DSP's other clients (PianoAdspContract.h) see it per charger generation.
  PowerQuiet fQuiet = {};
  uint32_t fRelinks = 0;   // links of fMca to a firmware that ran on: a cable change, #18
  static constexpr uint32_t kQuietCapMs = 60000;
  void pumpMca(uint64_t now);
  void pumpCharger(uint64_t now);
  uint32_t fSendRefusals = 0;   // charger requests the send queue refused in a row
  void logMcaEvents();
  void logMcaNotification(const uint8_t *data, uint32_t length);
  void offerFirmwarePdos(bool cycleComplete);
  void logFirmwareContract();
  void mcaLine(char *line, size_t size);
  void diagLine(char *line, size_t size);
  void diagPortLine(char *line, size_t size, bool board);
  void publishBattery(uint64_t t, const PortState *port);
  void critStep(const BatteryValues *v);   // the critical battery watch, one battery publication (CriticalBattery.h)
  void critHold(bool on);
  void run();
  // piano-dark-idle bit 3 (2026-11-29, include/PianoDarkIdle.h): the policy thread's 200 ms floor is pianodark::kChargerMs (1 s) while the
  // display is dark. The transitions run in the callback (a word and a wake-up of the thread's wait on `this`), so the lit report needs no
  // thread turn. Plug events, link changes and config writes wake the thread whatever the floor.
  pianopower::DarkIdle fDark;
  uint32_t fDarkOn = 0;
  static void darkChanged(void *self);
  static void thread(void *self, wait_result_t);
  static void channelState(void *context, int up);
  static void channelReceive(void *context, const uint8_t *data, uint32_t length);

  // piano-power-policy=1 (ChargeLink.h): ChargePolicy decides the charger writes. All of it runs on the thread; setPowerState and
  // systemWillShutdown only raise the asks below and wait for (or are acknowledged by) the thread.
  bool fPolicyOn = false, fPolicyEnded = false;
  uint8_t fCableState = 0xff;
  uint64_t fCablePoll = 0;
  bool fOwnBusLogged = false;   // the last decision's plan.own_bus as logged (piano-power-own-bus)
  ChargeLink fLink;
  uint64_t fPackMs = 0;                       // when the packs were last read (the decisions take them for 3 periods)
  uint32_t fPsPublishCycles = 0;              // publisher cycles, including deterministic ps-inject A/B cycles
  PianoAcDebounce fAcDebounce{};              // piano-power-ps-acdebounce (AcDebounce.h): the published external power
  uint64_t fAcRecheckDue = 0;                 // a pending drop's next observation (0: none)
  void debounceExternal(BatteryValues &v, const PackReading &published, int gone, uint64_t t);
  IOService *fThermal = nullptr;              // PianoThermal, for its board temperatures (looked up every 10 s until found)
  uint64_t fThermalLookupMs = 0;
  bool fThermalNoted = false;
  uint32_t fBoardStateShown = ~0u, fBoardValidShown = ~0u;
  uint64_t fPdUpMs = 0;                       // when charger_pd was seen coming up (the charger thermistor counts from then)
  uint64_t fChargerEarlyNotedMs = ~0ull;      // the fPdUpMs whose too-early charger reading was logged
  uint32_t fPdUpsSeen = 0;
  bool fPdWasUp = false;
  IOPMDriverAssertionID fHoldId = 0;
  bool fHoldOn = false, fHoldFailed = false;
  volatile uint32_t fShutdownAsk = 0, fShutdownDone = 0;
  bool fShutdownSeen = false;
  SleepHandover fHandover;
  SleepReports fSleepReports;   // no report between the sleep handover's acknowledgement and the wake (ChargeLink.h)
  pianopower::GaugeCadence fGaugeCadence;   // the 5 s pack sample on this thread (ChargeLink.h; W-033 A5), no timer of its own
  uint64_t fShutdownUntil = 0;
  void stepPolicy(uint64_t now);
  // wake-on-plug (owner UX 2026-12-01, WakeOnPlug.h): plugging an external source with the display dark requests a display wake.
  // The rules (gate, edges, rate limit) are host-tested in WakeOnPlug.h; this supplies the live gate, the two attach edges, the
  // dark word of the display's dark-idle block, PianoKeyboard's cover, and the awake state, and makes the request through
  // IOPMrootDomain::requestUserActive - the API macOS itself uses (powerd's user active; the display lights).
  pianopower::WopState fWop;
  bool fWopPlanConsumer = false;    // the last pass's connector plan: connected as a power consumer
  bool fWopAttachedBeforeSleep = false;  // external power at the sleep handover; a real detach clears it
  uint32_t fWopEntryAsked = 0;           // the sleep request whose cancel was asked for a plug (wopCancelsSleep)
  bool fWopDisplayLogged = false;   // the no-dark-word log, once
  void wakeOnPlug(int edge);
  void plugAtSleepEntry(const char *edge);   // external power on the way into sleep: the sleep is cancelled
  void logPolicy(const LinkOutcome &o, uint64_t now);
  void policyLine(char *line, size_t size);
  void inputLine(char *line, size_t size);
  void chargingLine(char *line, size_t size);
  bool boardTemps(piano_board_temps &t, uint64_t now);
  void setHold(bool on);
  void relinkMca(uint64_t now, const char *why);
  bool policyAsked();

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void free() override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
  void systemWillShutdown(IOOptionBits specifier) override;
};

OSDefineMetaClassAndStructors(PianoPower, IOService)

IOService *PianoPower::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if ((!gArgs.level && !gArgs.ponHistory) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoPower::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  chargeRegister();   // machdep.piano_power_charge: the effective state (ChargeState.h), the verify's surface
  if (!gArgs.level) {
    note("start: PON history only; charger/gauges/ADSP untouched");
    probeSpmi();
    registerService();
    return true;
  }
  note("start: piano-power=%u period %u s, gauges %s; %s", gArgs.level, gArgs.period, gArgs.gauge ? "on" : "off",
       gArgs.level >= 2 ? "level 2: the DSP's charger firmware is started and its charger properties are managed"
                        : gArgs.chgfix ? "level 1: the DSP is not started; the only PMIC writes are the charger watchdog's "
                                         "(piano-power-wdog), the charging enable command's (piano-power-chgen) and the recovery's "
                                         "(piano-power-chgfix)"
                        : gArgs.wdog || gArgs.chgen ? "level 1: the DSP is not started; the only PMIC writes are the charger watchdog's "
                                                      "(piano-power-wdog) and the charging enable command's (piano-power-chgen)"
                                                    : "level 1: read only (no PMIC register written, the DSP is not started)");
  fPolicyOn = gArgs.level >= 2 && gArgs.policy != 0;
  gArgs.sourceLease = fPolicyOn && gArgs.write && gArgs.board && gArgs.ucsi && gArgs.ownBus;
  gArgs.reverseVbus = gArgs.reverseVbus && gArgs.sourceLease;
  if (gArgs.level >= 2 && !fPolicyOn)
    note("level 2 policy: %s%s", gArgs.write ? "input limit by charger type (<= 1.5 A at 5 V), charge current 1.0 A in 15-48 C"
                                             : "no charger writes (piano-power-write=0): the DSP keeps its own 100 mA input limit",
         gArgs.write && gArgs.hv ? ", 9 V from a PD source's fixed PDO (piano-power-hv=1, then <= 1.6 A)" : "");
  if (gArgs.level >= 2 && gArgs.write && gArgs.unsuspend && !fPolicyOn)
    note("piano-power-unsuspend=1: the input-suspend flag (0x2019) is written to 0 when it reads non-zero (never to 1)");
  if (fPolicyOn) {
    note("piano-power-policy=1: ChargePolicy decides the charger writes%s, after msm/adsp/charger_pd is up and the board "
         "configuration is through: default 5 V input limits SDP 500, CDP 900, DCP 1500 mA; battery current follows the "
         "charging profile and temperature; an over-heated connector (stock's rule) stops charging at "
         "100 mA input; re-sent on a new charger generation and after a wake",
         gArgs.write ? "" : " for the log only (piano-power-write=0: nothing is sent)");
    if (gArgs.b4pd)
      note("piano-power-b4pd=1: fixed PD 0x21018=9000, PPS 0x21017=(9000/20)<<16|(mA/50), and QC3 0x2011=9000 are opt-in; QC3 input <=1600 mA; warm-cell FCC derating starts at 48 C");
    if (gArgs.rp && gArgs.ramp)
      note("piano-power-rp=1 piano-power-ramp=1: firmware AICL scans up to the source ceiling, %u mA at most for Type-C Rp. The VBUS fallback tests 100 mA steps and backs off below 4.5 V",
           gArgs.rpMax);
    else
      note("piano-power-rp=%u: %s", gArgs.rp ? 1u : 0u,
           gArgs.rp ? "a source without PD that advertises 1.5 or 3.0 A on its Rp gets that as its 5 V input limit, at most 1600 mA; "
                      "a bus sag below 4.5 V under it ends the trust for the attachment (piano-power-ramp=0)"
                    : "the Type-C Rp current is not trusted: the class rows (a CDP gets 900 mA whatever its Rp says)");
    note("charger writes: an answer is awaited %u ms (reads 1000 ms); one that comes later is still taken and logged", gArgs.writeMs);
    note("piano-power-kick=%u: %s", gArgs.kick && gArgs.write ? 1u : 0u,
         gArgs.kick && gArgs.write
             ? "the charging restart: when both packs read within 30 mA of 0 on two readings 20 s apart while the bus has 150 mA or "
               "more to spare under its limit (below 95 %, 30 mV under the float voltage, the firmware's own enable 1), "
               "0x2003 = 0 then 1 and the charge current again; three per attach, 2 min apart"
             : "no charging restart (0x2003 is written 0 only by battery health)");
    note("piano-power-health=%u%s; piano-power-hv=%u%s", gArgs.health ? 1u : 0u,
         gArgs.health ? ": charging stops at the stop charge (piano-power-health-stop, 80 %) and resumes at the resume charge "
                        "(-resume, 75 %), the higher pack's, with a charging hold against idle sleep below the stop"
                      : (gArgs.kick && gArgs.write ? " (battery health off: 0x2003 = 0 only within a charging restart)"
                                                   : " (battery health off: 0x2003 is never written 0)"),
         gArgs.hv, !gArgs.hv ? "" : gArgs.hvCaps ? " (9 V after contract and current-barrier checks)" : " (9 V asked from a PD source 15 s after attach)");
    note("cp: %s", gCpSess && gCpHook ? "SC8541 runs on eligible PPS, including third-party sources"
                                      : "no SC8541: every source stays on the buck");
    if (gArgs.unsuspend) note("piano-power-unsuspend=1 is the built-in policy's: not used with piano-power-policy=1");
    note("piano-power-pdo-mca=%u: %s [PianoPdoFirmwareV1]", gArgs.pdoMca && gArgs.ucsi ? 1u : 0u,
         gArgs.pdoMca && gArgs.ucsi
             ? "a PD sink status without UCSI source PDOs takes the charger firmware's source list (0x21011, PD state SNK_Ready, "
               "vSafe5V first, fixed ascending before PPS) with a second agreeing status read; RDO, opmode and role stay UCSI's"
             : "a PD contract needs UCSI source PDOs (this PPM offers none: PD sources stay without a contract)");
    if (gArgs.pdoCanon)
      note("piano-power-pdo-canon=1 [PianoPdoCanonV1]: a firmware list out of source order is read by its fixed objects in voltage "
           "order (vSafe5V lowest; APDO objects never decode): fixed 5 V / 9 V contracts on such a list");
    note("charge/pd1 [PianoFastChargeV1]: piano-power-hv-order=%u piano-power-hv-caps=%u piano-power-qc=%u piano-power-fv-hot=%u "
         "(order: mode 1 the fixed 9 V PDO else an APDO, mode 2 the APDO else the PDO; caps: 9 V PD/PPS up to 3000 mA buck input, "
         "battery CC/CV to 4480 mV; QC3 1600/3500, QC2 1200/2600 mA, QC FCC <= 2 x ICL; fv-hot: 4060 mV "
         "from 48 C, held at that float; all within the strict session's gates)", gArgs.hvOrder, gArgs.hvCaps, gArgs.qc, gArgs.fvHot);
    if (gArgs.ownBus)
      note("piano-power-own-bus=1: sourced VBUS is excluded from charging policy and AC reporting [PianoOwnBusGuardV1]");
  }
  if (gArgs.ps)
    note("piano-power-ps=1: the battery is published to macOS as AppleSmartBattery (IOPMPowerSource) from the gauges and the "
         "Type-C state, refreshed every %u s%s%s%s", gArgs.period, gArgs.psFloor ? "; the percentage shown on battery stays at least " : "",
         gArgs.psFloor ? "the floor (piano-power-ps-floor)" : "",
         gArgs.psInject ? (gArgs.psGuard ? "; ps-inject is guarded" : "; ps-inject guard DISABLED (bug reproduction)") : "");
  if (gArgs.ps)
    note("piano-power-ps-acsync=%u piano-power-ps-acdebounce=%u [PianoAcSyncV1]: ChargerData (IsCharging, NotChargingReason, "
         "SlowChargingReason) on the battery; IOPMrootDomain told the AC adaptor at the first publication and on each edge; "
         "a drop of the online flag without a UCSI disconnect published after %u observations %u ms apart (an attach at once)",
         gArgs.psAcSync, gArgs.psAcDebounce, PIANO_AC_CONFIRMS, PIANO_AC_MIN_STEP_MS);
  if (gArgs.ps) {
    __atomic_store_n(&gCritMode, int(gArgs.crit), __ATOMIC_RELEASE);
    __atomic_store_n(&gCritPct, int(gArgs.critPct), __ATOMIC_RELEASE);
    __atomic_store_n(&gCritMv, int(gArgs.critMv), __ATOMIC_RELEASE);
    critRegister();
    note("piano-power-crit=%u: the orderly shutdown at critical battery %s: on battery at or below %u %% or the lower pack at or "
         "below %u mV for 60 s and 3 readings (never on external power), then IOPMrootDomain's \"piano-critical-shutdown\" (powerd's "
         "shutdown, the kernel's halt %u s later); asleep on battery a dark wake every %u s to look (k27 0088, piano-sleep-sched=1); "
         "live: machdep.piano_power_crit, _pct, _mv, _state%s", gArgs.crit,
         gArgs.crit == 2 ? "acts" : gArgs.crit == 1 ? "would (no request sent)" : "is off", gArgs.critPct, gArgs.critMv, gArgs.critGrace,
         gArgs.critPeriod, gArgs.critTest ? "; piano-power-crit-test=1: SIMULATED readings allowed (machdep.piano_power_crit_sim_*)" : "");
  }
  if (gArgs.psInject)
    note("piano-power-ps-inject=%u: first cycle gets garbage FullChargeCapacity, second gets zero remaining capacity; later cycles are real",
         gArgs.psInject);
  if (gArgs.level >= 2)
    note("power: wake-on-plug=%u [PianoWakeOnPlugV1]: an external source attached with the display dark requests a display wake "
         "(IOPMrootDomain::requestUserActive: powerd's user active, the display lights; the same API PianoPolicy uses for the "
         "cover and the power key). Attach edges only (the charge link's source attach, the connector plan's consumer edge), a "
         "detach never, at most one request per 10 s (a flapping cable), never while the system sleeps (there the charger "
         "attach is already a wake source: piano-sleep-wake bit 4 USB-C, unchanged), never with the display lit or unknown, and "
         "never with the keyboard cover closed; live: machdep.piano_power_wake_on_plug", gArgs.wakeOnPlug ? 1u : 0u);
  setProperty("piano-power", gArgs.level, 32);
  if (fPolicyOn) shipLimitSet(false, 80, false);   // the AppleSMC stand-in's read-back exists from boot (applied: off, 80/75)
  if (gArgs.level >= 2) fRing = IOMallocType(McaRing);
  fRingLock = IOSimpleLockAlloc();
  fConfigLock = IOLockAlloc();
  gOfferLock = fConfigLock;  // never held across a policy step or a bus transaction
  if (gArgs.level >= 2) piano_usbc_arbiter_start();   // machdep.piano_usbc.*: the connector plan and the live switches
  setProperty("PianoChargeBuild", "PianoBuckContractV1");
  note("buck: PianoBuckContractV1 status=PianoBuckStatusV2 alerts=PianoBuckAlertsV5 stage-A ICL=1600 FCC=1500 FV=4400");
  thread_t t = nullptr;
  if (!fConfigLock || !fRingLock || (gArgs.level >= 2 && !fRing) || kernel_thread_start(&PianoPower::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(t);
  setProperty("IOPlatformWakeAction", 80000u, 32);   // after PianoA830's votes (100000), before any driver's kOn
  registerService();
  pianohid::publish<PianoPowerHidService>(this, pianopower::kBatteryHidSensors);
  // With the policy the charger is handed over before a system sleep and told everything again after it (docs/power.md §4), and a
  // stop of ours is lifted at shutdown: setPowerState and systemWillShutdown need the power tree.
  if (fPolicyOn) {
    const IOReturn r = pianopower::join(this);
    note("policy: joined the power tree (%#x): sleep hands the charger over, a wake sends everything again", r);
  }
  return true;
}

void PianoPower::free()
{
  if (fRing) IOFreeType(fRing, McaRing);
  IOService::free();
}

// The two forms, their values and who may send each: ChargeControls.h. Runs in the caller's thread, also when
// AppleSmartBattery or the AppleSMC stand-in forwards the limit, so current_task() is the caller. Hardware writes remain
// in the worker and pass both existing policy and codec allowlists.
IOReturn PianoPower::setProperties(OSObject *properties)
{
  if (!fPolicyOn || !fConfigLock || !gArgs.write) return kIOReturnUnsupported;
  OSDictionary *d = OSDynamicCast(OSDictionary, properties);
  if (!d) return kIOReturnBadArgument;
  pianopower::ControlRequest r;
  r.keys = d->getCount();
  const auto number = [&](OSObject *o, uint64_t &value) {
    OSNumber *n = OSDynamicCast(OSNumber, o);
    if (n) value = n->unsigned64BitValue();
    else r.numbers = false;
  };
  SmcChargeLimit chls{};
  bool chlsForm = false, badChls = false;
  if (OSObject *o = d->getObject(pianopower::kLimitKey)) {
    r.limit = true;
    number(o, r.limitValue);
  } else if (OSObject *o = d->getObject("PianoCHLS")) {
    // The two-byte CHLS form (20261201-smc-battery): the same limit as one packed number.
    r.limit = true;
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
      const auto pair = unpackSmcChargeState(n->unsigned64BitValue());
      r.limitValue = pair.limit;
      if (validSmcChargeLimit(pair.limit)) {
        chls = {true, pair.limit, pair.flags};
        chlsForm = true;
      } else {
        badChls = true;
      }
    } else {
      r.numbers = false;
    }
  }
  for (unsigned i = 0; i < pianopower::kTransactionKeys; ++i)
    if (OSObject *o = d->getObject(pianopower::kTransactionKey[i])) {
      ++r.transaction;
      number(o, r.value[i]);
    }
  switch (pianopower::judgeControls(r, callerPrivilege(current_task()))) {
  case pianopower::ControlAnswer::NotPrivileged: return kIOReturnNotPrivileged;
  case pianopower::ControlAnswer::BadArgument: return kIOReturnBadArgument;
  case pianopower::ControlAnswer::Apply: break;
  }
  if (badChls) return kIOReturnBadArgument;
  if (r.limit) return chlsForm ? queueShipLimit(uint32_t(r.limitValue), chls) : queueShipLimit(uint32_t(r.limitValue));
  uint32_t v[pianopower::kTransactionKeys];
  for (unsigned i = 0; i < pianopower::kTransactionKeys; ++i) v[i] = uint32_t(r.value[i]);
  IOLockLock(fConfigLock);
  if (__atomic_load_n(&fConfigPending, __ATOMIC_ACQUIRE) || v[5] != fConfigRevision) {
    IOLockUnlock(fConfigLock);
    return kIOReturnBusy;
  }
  fConfigRequest = {v[0], v[1], v[2], v[3], v[4], v[5], {}, false};
  __atomic_store_n(&fConfigPending, true, __ATOMIC_RELEASE);
  IOLockUnlock(fConfigLock);
  thread_wakeup((event_t)this);
  return kIOReturnSuccess;
}

void PianoPower::applyChargeRequest(uint64_t now)
{
  const int pause = __atomic_load_n(&gPause, __ATOMIC_ACQUIRE);
  if ((int)fLink.cfg.pause != pause) {   // machdep.piano_power_pause: the pause enters and leaves through the policy's stop
    fLink.cfg.pause = (uint8_t)pause;
    note("policy: charge pause %s (machdep.piano_power_pause)", pause ? "on: charging off, the contract stays" : "off: resuming");
    fLink.cancelQueued(fMca);
    fLink.requestDecision();
  }
  if (fInhibitUntil && now >= fInhibitUntil) {
    fInhibitUntil = 0;
    fLink.cfg.admin_stop = 0;
    fLink.requestDecision();
    note("buck: inhibit expired=1 restore=health");
  }
  if (!__atomic_load_n(&fConfigPending, __ATOMIC_ACQUIRE)) return;
  IOLockLock(fConfigLock);
  const ChargeRequest q = fConfigRequest;
  const int r = piano_charge_config_transaction(&fLink.cfg, q.enabled, q.stop, q.resume, q.mode,
                                                q.chls.valid || q.keepInhibit ? fLink.cfg.admin_stop : q.inhibit != 0);
  fConfigError = r;
  if (!r) {
    if (q.chls.valid) {
      fChls = {q.chls.limit, q.chls.flags};
    } else {
      if (!q.keepInhibit) fInhibitUntil = q.inhibit ? now + uint64_t(q.inhibit) * 1000 : 0;
      fChls.limit = q.enabled ? q.stop : 0;
      if (!fChls.limit || fChls.limit == 100) fChls.flags = 0;
    }
    ++fConfigRevision;
    fLink.cancelQueued(fMca);
    fLink.requestDecision();
  }
  __atomic_store_n(&fConfigPending, false, __ATOMIC_RELEASE);
  IOLockUnlock(fConfigLock);
  note("buck: config rev=%u enabled=%u stop=%u resume=%u mode=%u inhibit=%u error=%d", fConfigRevision,
       fLink.cfg.limit, fLink.cfg.stop_pct, fLink.cfg.resume_pct, fLink.cfg.hv, q.inhibit, r);
  if (!r) shipLimitSet(fLink.cfg.limit != 0, fLink.cfg.stop_pct, fLink.st.hold != 0);
}

// The native 27.3 ShipChargeLimitData form (ChargePolicy.h piano_charge_config_ship: 0 off, non-zero 80/75, 50..99 at that
// stop with resume stop-5), mapped onto the same validated, revision-checked, worker-applied transaction as the 6-key form.
// The session's HV ordering (mode) is carried through unchanged, and so is a running test hold: only root sets or lifts one
// (ChargeControls.h). The read-back scalars only flip once the transaction has applied (applyChargeRequest).
IOReturn PianoPower::queueShipLimit(uint32_t raw, SmcChargeLimit chls)
{
  IOLockLock(fConfigLock);
  if (__atomic_load_n(&fConfigPending, __ATOMIC_ACQUIRE)) {
    IOLockUnlock(fConfigLock);
    return kIOReturnBusy;
  }
  PianoChargeConfig checked;
  piano_charge_config_default(&checked);
  // CHLS 0 and 100 both release the hold. The ship form treats 100 as 80.
  // Keep the exact CHLS byte for readback, including its uninterpreted flags.
  if (piano_charge_config_ship(&checked, chls.valid && raw == 100 ? 0 : raw, fLink.cfg.hv)) {
    IOLockUnlock(fConfigLock);
    return kIOReturnBadArgument;
  }
  fConfigRequest = {checked.limit, checked.stop_pct, checked.resume_pct, checked.hv, 0, fConfigRevision, chls, true};
  __atomic_store_n(&fConfigPending, true, __ATOMIC_RELEASE);
  IOLockUnlock(fConfigLock);
  thread_wakeup((event_t)this);
  return kIOReturnSuccess;
}

// The ship-limit scalars the AppleSMC stand-in answers its 'BSEC'/'BSCL'/'BSEI' keys from (Smc.h): the applied transaction's
// state on this node, never ahead of the application. Published while the policy runs, from boot off at the default thresholds.
void PianoPower::shipLimitSet(bool enabled, uint32_t stop, bool hold)
{
  const uint8_t bits = uint8_t(enabled ? 1 : 0) | uint8_t(hold ? 2 : 0);
  const uint64_t pair = packSmcChargeState(fChls.limit, fChls.flags);
  if (pair != fChlsShown && setProperty("PianoCHLS", pair, 64)) fChlsShown = pair;
  if (bits == fShipShown && stop == fShipStopShown) return;
  fShipShown = bits;
  fShipStopShown = stop;
  setProperty("PianoShipLimitEnabled", enabled ? 1u : 0u, 32);
  setProperty("PianoShipLimitStop", stop, 32);
  setProperty("PianoShipLimitHold", hold ? 1u : 0u, 32);
}

// Same worker and pin ownership as the gauge reads: no parallel I2C client and
// no CP or fuel-gauge configuration writes. The one-byte command selects a
// read-only register; SC8541 CTRL2 bit4 is observed, never cleared here.
void PianoPower::sampleSafety(uint64_t now, I2cBus *cpBus)
{
  fSafetyValid = 0;
  fAlerts.beginSample();
  for (unsigned i = 0; i < 2; ++i) {
    if (!i && cpBus) {
      uint8_t ctrl = 0;
      if (cpBus->readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_CTRL2, &ctrl) == I2cResult::ok) {fCpCtrl = ctrl; fSafetyValid |= 1;}
      fSafetyValid |= fAlerts.readPack(*cpBus, i);
      continue;
    }
    GaugeBus &b = gBuses[i];
    if (!b.sda.page.va || !b.scl.page.va) continue;
    takePin(b.scl); takePin(b.sda); IODelay(20);
    const I2cIo io = {&b, busSda, busScl, busReadSda, busReadScl, busDelay};
    I2cBus bus(io);
    if (!i && gCpHook && !gSourcePower.gate.ownsHardware()) bus.setHook(cpHookFn, gCpHook);
    uint8_t ctrl = 0;
    if (!i && bus.readRegisterByte(0x6a, 0x0f, &ctrl) == I2cResult::ok) {fCpCtrl = ctrl; fSafetyValid |= 1;}
    fSafetyValid |= fAlerts.readPack(bus, i);
    givePin(b.sda); givePin(b.scl);
  }
  // A failed read keeps the field's last reading for GaugeAlerts::kKeepMs (charge round 3): the alert bytes in sampled(), the
  // pump's control byte here (fCpCtrl is only replaced by a successful read). fSafetyValid stays what this sample read.
  fCpCtrlHeld = fAlerts.keep(fSafetyValid & 1, fSafetyValid, 1, now) != 0;
  fAlerts.sampled(fSafetyValid, now);
  fSafetyValid = (fSafetyValid & 1) | fAlerts.valid;
  fSafetyMs = now;
}

// A single property replacement on completion. A failed allocation leaves the
// previous dictionary intact and the worker retries on the next decision.
void PianoPower::recordCharge(const LinkView &v, const LinkOutcome &o)
{
  // Prefer the fresh CC observation. A voltage dip, policy generation reset or
  // wake resync alone is not a disconnect. Keep a committed
  // replug that completed between two samples, even on the same CC pin.
  if (!fHandover.active() && !fShutdownSeen && (v.port || o.decided || fHistory.replug)) {
    const bool known = v.port && v.port->ok;
    const bool gone = known ? !v.port->attached || v.port->sinkSeen :
                      o.decided && (fLink.in.physical_detach || fLink.plan.own_bus);
    const bool sink = known ? v.port->sourceSeen :
                      o.decided && (fLink.in.valid & PIANO_CHG_IN_TYPEC) && fLink.in.typec_source;
    fHistory.observe(sessionTimeMs(), sink && !fLink.plan.own_bus, gone, known ? v.port->cc : 0);
    if (o.decided) {
      if (piano_contract_status_held(&fContract, v.nowMs)) fHistory.source(fContract, fLink.in, fLink.st);
      fHistory.decision(fLink.st, fLink.plan, fLink.in, fContract, gCpSess && piano_charge_pump(&fLink.cfg));
    }
    publishLastCharge();
  }
}

// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/power/ErhaiPower.cpp, publishLastCharge (BSD-2-Clause-Patent).
void PianoPower::publishLastCharge()
{
  if (fHistory.published == fHistory.count) return;
  OSDictionary *record = OSDictionary::withCapacity(14);
  if (!record) return;
  auto add = [&](const char *key, uint64_t value) {
    OSNumber *number = OSNumber::withNumber(value, 64);
    if (!number) return false;
    bool ok = record->setObject(key, number);
    number->release();
    return ok;
  };
  const auto &last = fHistory.last;
  OSString *protocol = OSString::withCString(last.protocol);
  OSData *data = OSData::withBytes(last.pdo, last.pdos * sizeof(last.pdo[0]));
  if (protocol && data && record->setObject("Protocol", protocol) && record->setObject("SourcePDOs", data) &&
      add("Completion", fHistory.count) && add("DurationMS", last.durationMs) && add("Samples", last.samples) &&
      (!last.samples || add("PeakNetBatteryMW", last.peakMW)) && add("PeakMW", last.peakInputMW) &&
      add("Path", last.path) && add("PathReason", last.reason) && add("PPSMinMV", last.ppsMinMv) &&
      add("PPSMaxMV", last.ppsMaxMv) && add("PPSLimitMA", last.ppsLimitMa) &&
      add("PPSMV", last.ppsMv) && add("PPSMA", last.ppsMa) && setProperty("PianoLastCharge", record)) {
    fHistory.published = fHistory.count;
    constexpr unsigned width = sizeof("00000000,") - 1;
    char pdos[sizeof(last.pdo) / sizeof(last.pdo[0]) * width + 1] = {};
    for (unsigned i = 0; i < last.pdos; ++i)
      snprintf(pdos + i * width, width + 1, "%08x%s", last.pdo[i], i + 1 < last.pdos ? "," : "");
    note("LastCharge Path=%u PathReason=%u PeakMW=%llu DurationMS=%llu "
         "PPSMinMV=%u PPSMaxMV=%u PPSLimitMA=%u PPSMV=%u PPSMA=%u SourcePDOs=[%s]",
         unsigned(last.path), unsigned(last.reason), (unsigned long long)last.peakInputMW,
         (unsigned long long)last.durationMs, last.ppsMinMv, last.ppsMaxMv, last.ppsLimitMa, last.ppsMv, last.ppsMa, pdos);
  }
  if (data) data->release();
  if (protocol) protocol->release();
  record->release();
}

static const char *iclVote(const PianoChargePlan &p)
{
  static const char *const kWhy[] = {"row", "Rp", "9 V row", "connector hot", "5 V RDO"};
  return kWhy[p.icl_why < 5 ? p.icl_why : 0];
}

// Which limit won and how long the charger's side takes to answer: votes and milliseconds only, nothing of the adapter's identity.
void PianoPower::publishVotes(OSDictionary *d)
{
  const auto n = [d](const char *key, uint64_t value) {
    if (OSNumber *v = OSNumber::withNumber(value, 64)) {d->setObject(key, v); v->release();}
  };
  const auto text = [d](const char *key, const char *value) {
    if (OSString *v = OSString::withCString(value)) {d->setObject(key, v); v->release();}
  };
  const bool pump = gCpSess && (gCpSess->plan.out.req_valid & PIANO_CP_REQ_BUCK);
  text("ICLVote", pump ? "pump session" : iclVote(fLink.plan));
  if (gCpSess) {
    const CpSession &S = *gCpSess;
    const char *vote = "none";
    uint32_t ma = 0;
    if (S.st.state >= PIANO_CPS_SET_START && S.st.state <= PIANO_CPS_CV) {
      const uint32_t mv = S.st.req_mv > PIANO_CPS_REQ_MIN_MV ? S.st.req_mv : PIANO_CPS_REQ_MIN_MV;
      const uint32_t power = PIANO_CPS_POWER_MW * 1000u / mv;
      ma = S.drv.source_budget_ma;
      vote = ma <= PIANO_CP_THIRD_IBUS_MA ? "standard source" : ma <= PIANO_CP_BUDGET_STANDARD_MA ? "verified, read again due" : "verified source";
      if (S.sys.apdo_ma < ma) {ma = S.sys.apdo_ma; vote = "source offer";}
      if (power < ma) {ma = power; vote = "67 W";}
    }
    text("PumpInputVote", vote);
    n("PumpInputVoteMA", ma);
    n("PumpStartMs", S.sessionStartMs > S.attachMs && S.attachMs ? S.sessionStartMs - S.attachMs : 0);
    n("PumpStopProofMs", S.stopProofMs);
  }
  n("MiPPSProofMs", gMippsDoneMs > gMippsAttachMs && gMippsAttachMs ? gMippsDoneMs - gMippsAttachMs : 0);
  n("PortAnswerMs", gTimes.portMs);
  n("PortAnswerMaxMs", gTimes.portMaxMs);
  n("PortUnanswered", fMca.pan_tries);
  n("PortOwed", fMca.pan_pending | (fMca.pan_enable ? 1u << PIANO_MCA_PAN_PORTS : 0u));
  IOLockLock(gOfferLock);
  const TransportTimes t = gTimes;
  IOLockUnlock(gOfferLock);
  const auto since = [&t](uint64_t at) {return t.foldedAt && at >= t.foldedAt ? at - t.foldedAt : ~0u;};   // ~0: not seen
  n("OfferReadMs", t.offerMs);
  n("OfferReadMaxMs", t.offerMaxMs);
  n("OfferFolds", t.folds);
  n("OfferFoldMs", t.foldedAt);
  n("OfferZeroSentMs", since(t.zeroAt));
  n("OfferZeroAckMs", since(t.ackAt));
  n("OfferZeroReadMs", since(t.readAt));
}

// The input and the battery now, and over the last ten seconds. Two functions of their own: publishCharge's frame is at its limit.
__attribute__((noinline)) void PianoPower::powerText(char *text, size_t size, uint64_t now, int32_t inMw, int32_t batMw)
{
  const bool pump = gCpSess && gCpSess->plan.owns_volt && gCpSess->drv.adc.valid;
  const int32_t in = pump ? pumpInputMw() : inMw;
  if (!pump) fInputMean.add(now, in);
  fBatteryMean.add(now, batMw);
  unsigned inN = 0, batN = 0;
  const int32_t inMean = fInputMean.mean(now, inN), batMean = fBatteryMean.mean(now, batN);
  snprintf(text, size, "input-power: now=%d mW avg10s=%d mW (%u readings) battery=%d mW avg10s=%d mW (%u readings)", in, inMean, inN,
           batMw, batMean, batN);
}

__attribute__((noinline)) void PianoPower::heatLine(char *text, size_t size) const
{
  size_t used = 0;
  text[0] = 0;
  heatText(fHeat, [&](const char *fmt, auto... args) {
    if (used + 1 < size) used += size_t(snprintf(text + used, size - used, fmt, args...));
  });
}

// The charger's offer in this pass (ChargeOffer.h): one log line for each change, once the pump's answer to it is known.
__attribute__((noinline)) void PianoPower::followOffers(uint64_t now, int32_t inMw)
{
  pianopower::OfferPump pump;
  if (gCpSess) {
    const PianoCpState &s = gCpSess->st;
    pump.running = s.state == PIANO_CPS_CC || s.state == PIANO_CPS_CV;
    static_assert(PIANO_CPS_EXIT_REASONS == pianopower::ChargeOffers::kReasons, "ChargeOffer.h counts every reason");
    pump.exits = s.exits;
    pump.exitName = piano_cp_exit_name;
    pump.gate = piano_cp_gate_name(s.gate);
    pump.askMv = s.req_mv; pump.askMa = s.req_ma;
  }
  unsigned n = 0;
  const int32_t mean = fInputMean.mean(now, n);
  const bool attached = fLink.st.attached && fLink.st.generation == fMca.links;
  gOffers.step(now, attached ? fLink.st.attach_ms : 0, fMca.pdo, piano_mca_has(&fMca, McaPdos) ? fMca.pdos : 0, n ? mean : inMw, pump,
               [](const pianopower::ChargeOffers::Change &c) {
    char text[460];
    pianopower::ChargeOffers::text(c, text, sizeof text);
    note("charger-offer: %s", text);
  });
}

// The firmware's list now held, the one before it (what an authentication added), and the best one since the plug ("-": nothing plugged in).
__attribute__((noinline)) void PianoPower::sourceListsText(char *text, size_t size, uint64_t now) const
{
  char last[7 * 18 + 1] = "", before[7 * 18 + 1] = "", best[7 * 18 + 1] = "";
  pdosText(last, sizeof last, gPdoLast, gPdoLastN);
  pdosText(before, sizeof before, gPdoPrev, gPdoPrevN);
  pdosText(best, sizeof best, gOffers.best.pdo, gOffers.known() ? gOffers.best.n : 0);
  snprintf(text, size, "source-lists: now=%s before=%s lists=%u age_ms=%u this_attach=%u best=%s", last, before, gPdoLists,
           gPdoLastMs ? uint32_t(now - gPdoLastMs) : 0, gPdoLastAttach == gMippsAttachSeq, best);
}

void PianoPower::publishCharge(uint64_t now, const piano_board_temps *board)
{
  const PianoChargeState &s = fLink.st;
  const PianoChargePlan &p = fLink.plan;
  const PianoChargeInput &x = fLink.in;
  const PianoChargeContract &c = fContract;
  const bool fvValid = (x.valid & PIANO_CHG_IN_FV) && x.fv_raw >= 3600 && x.fv_raw <= 6400;
  const uint32_t fvMv = fvValid ? uint32_t(x.fv_raw + 3600) / 2 : 0;
  const bool enabledValid = piano_mca_has(&fMca, McaChargeEnable);
  const int32_t enabled = enabledValid ? fMca.value[McaChargeEnable] : -1;
  const bool applied = !s.pending && !fMca.queued && enabledValid && enabled == int(p.charge);
  OSDictionary *d = OSDictionary::withCapacity(96);
  if (!d) return;
  auto n = [&](const char *key, uint64_t value) {
    OSNumber *v = OSNumber::withNumber(value, 64);
    if (v) {d->setObject(key, v); v->release();}
  };
  n("Version", 1); n("Seq", ++fStatusSeq); n("UptimeMs", now);
  n("Generation", c.generation); n("LinkGeneration", fMca.links); n("ContractSeq", c.seq);
  n("RawType", uint32_t(piano_mca_has(&fMca, McaType) ? fMca.value[McaType] : -1));
  n("EffectiveType", uint32_t(x.type)); n("Connector", c.connector); n("Connected", c.connected);
  n("Sink", c.sink); n("PD", c.pd); n("ContractValid", piano_contract_fresh(&c, now) != 0);
  n("ContractStatusValid", c.status_valid); n("RDO", c.rdo); n("Protocol", c.protocol); n("ContractMV", c.mv); n("ContractMA", c.ma);
  n("PackSampleMs", fPackMs); n("PackAgeMs", now >= fPackMs ? now - fPackMs : ~0u);
  n("SourceMA", c.source_ma); n("SourcePDOCount", c.pdos); n("UCSIVersion", c.version); n("CCI", c.cci);
  n("ContractNotifyPending", c.notify_pending); n("ContractNotifyMs", c.notify_ms);
  n("UCSIStage", c.stage); n("UCSIInFlight", c.in_flight); n("UCSIQuarantined", c.quarantined);
  n("UCSILastCommand", c.command); n("UCSIControlReadback", c.control_readback);
  n("UCSIInitialized", c.initialized); n("UCSIEnabled", c.enabled); n("UCSINotifies", c.notifies);
  n("UCSIReads", c.reads); n("UCSIReadReplies", c.read_replies); n("UCSIWrites", c.writes); n("UCSIWriteReplies", c.write_replies);
  n("UCSIResets", c.resets); n("UCSITimeoutLayer", c.timeout_layer); n("UCSIRingDropped", fDropped);
  n("UCSIAttributes", c.capabilities); n("UCSIFeatures", c.features); n("UCSIConnectors", c.cap_connectors);
  n("UCSIMessageLength", c.message_length); n("UCSIMessageCommand", c.message_command);
  n("UCSIMessageIn0", c.message_in[0]); n("UCSIMessageIn1", c.message_in[1]);
  n("UCSIMessageIn2", c.message_in[2]); n("UCSIMessageIn3", c.message_in[3]);
  n("ContractTimeouts", c.timeouts); n("ContractFailures", c.failures);
  n("SourcePDOOrigin", c.pdo_origin); n("FirmwarePDOFallback", c.pdo_fallback); n("FirmwarePDOOffer", c.offer_n);
  n("FirmwarePDOOffers", c.offers); n("FirmwarePDORejects", c.offer_rejects); n("FirmwarePDOWithdrawals", c.offer_withdrawals);
  n("FirmwarePDOCanon", c.offer_canon); n("FirmwarePDOCanons", c.offer_canons); n("FirmwarePDOCanonEnabled", c.pdo_canon);
  for (unsigned i = 0; i < 7; ++i) {
    char key[24];
    snprintf(key, sizeof key, "FirmwarePDO%u", i + 1);
    n(key, i < c.offer_n ? (uint64_t(c.offer_pdo[i][0]) << 32 | uint64_t(c.offer_pdo[i][1]) << 16 | c.offer_pdo[i][2]) : 0);
  }
  n("RequestedVoltageProperty", s.volt_want_prop); n("RequestedVoltageValue", s.volt_want_value);
  n("AcknowledgedVoltageProperty", s.volt_set_prop); n("AcknowledgedVoltageValue", s.volt_set_value);
  n("PPSAckPlanMs", s.pps_acked ? s.hv_asked_ms : 0); n("VirtualSkinValid", (x.valid & PIANO_CHG_IN_SKIN) != 0);
  n("VirtualSkinDeciC", uint32_t(x.t_skin_dc));
  {   // the thermal envelope (PianoThermal's battery guard): the charging policy's warmest battery reading, 0.1 degC (an int32 as
      // uint32): the packs' gauges, the battery thermistor, the firmware's 0x202a, each only with its valid bit and in range
    int32_t warm = 0;
    bool tv = false;
    if ((x.valid & PIANO_CHG_IN_GAUGES) && x.t_warm_dc > -400 && x.t_warm_dc < 900) {warm = x.t_warm_dc; tv = true;}
    if ((x.valid & PIANO_CHG_IN_NTC) && x.t_ntc_dc >= -400 && x.t_ntc_dc <= 1250 && (!tv || x.t_ntc_dc > warm)) {warm = x.t_ntc_dc; tv = true;}
    if ((x.valid & PIANO_CHG_IN_TBAT) && x.tbat_c > -20 && x.tbat_c < 80 && (!tv || x.tbat_c * 10 > warm)) {warm = x.tbat_c * 10; tv = true;}
    n("BatteryTempValid", tv ? 1 : 0);
    n("BatteryTempDeciC", uint32_t(warm));
    n("StockTable", fLink.cfg.stock_table);
    n("HvParity", fLink.cfg.hv_parity);
    n("Pause", fLink.cfg.pause);
    n("AwakeHold", fLink.cfg.awake);
  }
  n("VoltagePending", s.contract_transition || (s.pending & (1u << PIANO_CHG_S_VOLT)));
  n("ModePending", s.contract_mode_change); n("RestoreRequired", s.volt_want_prop == PIANO_CHG_PD_FIXED && s.volt_want_value == 5000 && x.bus_mv >= 6000);
  n("ContractError", uint32_t(c.last_error)); n("ContractAgeMs", c.updated_ms && now >= c.updated_ms ? now - c.updated_ms : ~0u);
  // charge/mipps2 (MIPPS-RDO.md): the RDO's object, whether the list lacks it (a vendor object at 5 V), the firmware's own list by
  // position (0x21011 as this codec read it, independent of the offer) and its unusable slots, and the MiPPS engine's state
  n("Ladder", s.ladder); n("LadderObject", s.ladder_obj); n("LadderRefused", s.ladder_refused + gLadderRefusedPps);
  n("LadderRefusal", p.ladder_refusal);
  if (s.ladder != gLadderLogged || (p.ladder_refusal && p.ladder_refusal != PIANO_CHG_LREF_ORDER && s.ladder_refused != gLadderRefusedLogged &&
                                     s.ladder_refused < 32)) {
    gLadderRefusedLogged = s.ladder_refused;
    note("ladder: %s (object %u, contract object %u, MiPPS pending %u)%s%s", piano_charge_ladder_name(s.ladder), s.ladder_obj,
         x.contract_object, x.mipps_pending, p.ladder_refusal == PIANO_CHG_LREF_UNLISTED ? ": a 9 V request refused, no advertised object" :
         p.ladder_refusal == PIANO_CHG_LREF_ORDER ? ": buck waits for pump admission" :
         p.ladder_refusal == PIANO_CHG_LREF_OBJECT ? ": the contract confirmed another object, back to 5 V" : "", "");
    gLadderLogged = s.ladder;
  }
  n("RDOObject", (c.rdo >> 28) & 15u); n("PDUnmapped", (x.valid & PIANO_CHG_IN_PD_UNMAPPED) ? x.rdo_object : 0);
  // the 0x21011 list: McaPDONow the codec's count this cycle (0xff: not read); McaPDO1-7 / McaPDOCount / McaPDOUnusable the last
  // non-empty list seen (min mV << 32 | max mV << 16 | mA), McaPDOPrev1-7 the one before it, McaPDOSeenMs / McaPDOAttach / McaPDOLists
  // when, on which attach (MiPPSAttachSeq) and how many different lists this boot
  if (piano_mca_has(&fMca, McaPdos) && fMca.pdos) {
    bool same = gPdoLastN == fMca.pdos && gPdoLastOdd == ((uint32_t(fMca.value[McaPdos]) >> 8) & 0x7fu);
    for (unsigned i = 0; same && i < 7; ++i) for (unsigned k = 0; k < 3; ++k) same = same && gPdoLast[i][k] == fMca.pdo[i][k];
    if (!same) {
      memcpy(gPdoPrev, gPdoLast, sizeof gPdoPrev); gPdoPrevN = gPdoLastN;
      memcpy(gPdoLast, fMca.pdo, sizeof gPdoLast); gPdoLastN = fMca.pdos;
      gPdoLastOdd = (uint32_t(fMca.value[McaPdos]) >> 8) & 0x7fu;
      gPdoLists++;
    }
    gPdoLastMs = now; gPdoLastAttach = gMippsAttachSeq;
  }
  n("McaPDONow", piano_mca_has(&fMca, McaPdos) ? fMca.pdos : 0xffu);
  n("McaPDOCount", gPdoLastN); n("McaPDOUnusable", gPdoLastOdd); n("McaPDOPrevCount", gPdoPrevN);
  n("McaPDOSeenMs", gPdoLastMs); n("McaPDOAttach", gPdoLastAttach); n("McaPDOLists", gPdoLists);
  for (unsigned i = 0; i < 7; ++i) {
    char key[20];
    snprintf(key, sizeof key, "McaPDO%u", i + 1);
    n(key, uint64_t(gPdoLast[i][0]) << 32 | uint64_t(gPdoLast[i][1] & 0xffffu) << 16 | (gPdoLast[i][2] & 0xffffu));
    snprintf(key, sizeof key, "McaPDOPrev%u", i + 1);
    n(key, uint64_t(gPdoPrev[i][0]) << 32 | uint64_t(gPdoPrev[i][1] & 0xffffu) << 16 | (gPdoPrev[i][2] & 0xffffu));
  }
  // the last undecodable PD RDO (kept after the detach): the word, when, how often, and how it relates to the list read with it:
  // bit 0 the object beyond the list's count, bit 1 an empty slot there, bit 2 the slot holds an object the RDO does not fit,
  // bit 4 no 5000/5000 object at slot 1 (the list is not the source's object list by position), bit 5 no 5000/5000 object at all
  if (x.valid & PIANO_CHG_IN_PD_UNMAPPED) {
    const unsigned o = x.rdo_object;
    bool any5 = false;
    for (unsigned i = 0; i < x.pdos && i < 7; ++i) any5 = any5 || (x.pdo[i][0] == 5000 && x.pdo[i][1] == 5000);
    const bool empty = o <= x.pdos && !x.pdo[o - 1][0] && !x.pdo[o - 1][1] && !x.pdo[o - 1][2];
    gRdoUnmappedClass = (o > x.pdos ? 1u : 0u) | (empty ? 2u : 0u) | (o <= x.pdos && !empty ? 4u : 0u) |
                        (!(x.pdo[0][0] == 5000 && x.pdo[0][1] == 5000) ? 0x10u : 0u) | (!any5 ? 0x20u : 0u);
    if (gRdoUnmappedLast != c.rdo || !gRdoUnmappedCount) gRdoUnmappedCount++;
    gRdoUnmappedLast = c.rdo; gRdoUnmappedMs = now;
  }
  n("PDUnmappedRDO", gRdoUnmappedLast); n("PDUnmappedClass", gRdoUnmappedClass); n("PDUnmappedMs", gRdoUnmappedMs);
  n("PDUnmappedChanges", gRdoUnmappedCount);
  n("MiPPSState", gMipps.state); n("MiPPSError", uint32_t(gMipps.error)); n("MiPPSVerified", gMipps.verified);
  n("MiPPSDiscovered", gMipps.discovered); n("MiPPSLastCmd", gMipps.last_cmd); n("MiPPSActive", gMippsActive);
  n("MiPPSAttachSeq", gMippsAttachSeq); n("MiPPSTriedSeq", gMippsTriedSeq);
  n("MiPPSAttempts", gMippsAttempts); n("MiPPSExhausted", uint32_t(gMippsExhausted));
  // the last finished authentication (serviceMipps): kept until the next one ends
  n("MiPPSRuns", gMippsRuns); n("MiPPSResults", gMippsResultSeen); n("MiPPSResultError", gMippsLastError);
  n("MiPPSResultVerified", gMippsLastVerified); n("MiPPSResultAdapter", gMippsLastAdapter); n("MiPPSResultMs", gMippsDoneMs);
  n("MiPPSVersion", gMipps.version); n("MiPPSCleared", gMipps.cleared);
  for (unsigned i = 0; i < 7; ++i) {char key[20]; snprintf(key, sizeof key, "SourcePDO%u", i + 1); n(key, c.source_pdo[i]);}
  n("RpMA", x.rp_ma); n("TypeCSource", x.typec_source);
  if (fLink.cfg.own_bus) {
    n("OwnBusInput", (x.valid & PIANO_CHG_IN_OWN_BUS) ? 1u : 0u);
    n("OwnBusGuard", fLink.cfg.own_bus);
    n("OwnBus", p.own_bus);
  }
  n("InputValid", x.valid); n("Safety", x.safety); n("SafetyValid", fSafetyValid);
  n("CPControl", fCpCtrl);
  if (const pianopower::Sc8541 *cp = gCpHook) {
    n("CPPresent", cp->present()); n("CPSwitching", cp->switching()); n("CPLost", cp->lost());
    n("CPFaults", gCpFaults); n("CPBusOCP", cp->busOcpMa());
    n("CPKickAgeMs", cp->lastKickMs() && now >= cp->lastKickMs() ? now - cp->lastKickMs() : ~0u);
    if (gCpSess) {
      n("CPMcaAuthority", gCpSess->plan.mca_authority);
      n("CPMcaAttach", gCpSess->st.active_attach);
      n("CPMcaService", gCpSess->st.active_service);
      n("CPStopProven", gCpSess->drv.stop_proven);
      n("CPSessions", gCpSess->st.sessions); n("CPSessionsCarried", gCpSess->st.carried); n("CPGate", gCpSess->st.gate);
      char text[kPumpText];
      pumpText(text, sizeof text);
      if (OSString *o = OSString::withCString(text)) {d->setObject("Pump", o); o->release();}
    }
  }
  n("LPDValid", piano_mca_has(&fMca, McaLpd) != 0); n("LPD", uint32_t(fMca.value[McaLpd]));
  n("DTPT", fAlerts.active()); n("SafetyAlarmMask", fAlerts.alarms);
  n("SafetyReobserved", fAlerts.retried); n("SafetyReobserveValid", fAlerts.retryValid); n("SafetyRereads", fAlerts.rereads);
  n("SafetyHeld", fAlerts.held | (fCpCtrlHeld ? 1u : 0u)); n("SafetyHolds", fAlerts.holds);
  n("VBUS", uint32_t(x.bus_mv)); n("IBUS", uint32_t(x.ibus_ma));
  n("RequestedICL", p.icl_ma); n("AppliedICL", s.icl_set); n("ICLReadback", uint32_t(x.icl_ma)); n("AICL", uint32_t(x.aicl_ma));
  n("RequestedFCC", p.fcc_ma); n("AppliedFCC", s.fcc_set); n("FCCReadbackValid", 0); n("FVTarget", p.fv_mv ? p.fv_mv : 4400); n("FVValid", fvValid); n("FVRaw", uint32_t(x.fv_raw)); n("FV", fvMv);
  n("ChargeLimit", fChls.limit);
  d->setObject("Held", s.hold ? kOSBooleanTrue : kOSBooleanFalse);
  n("HealthEnabled", fLink.cfg.limit); n("HealthStop", fLink.cfg.stop_pct); n("HealthResume", fLink.cfg.resume_pct);
  n("Mode", fLink.cfg.hv); n("HealthHold", s.hold); n("HealthDesired", p.charge); n("HealthPending", !applied);
  n("HealthApplied", applied); n("HealthReason", p.why_off); n("EnableReadback", uint32_t(enabled));
  n("HealthInhibitSeconds", fInhibitUntil > now ? (fInhibitUntil - now + 999) / 1000 : 0);
  IOLockLock(fConfigLock);
  n("ConfigRevision", fConfigRevision); n("HealthGeneration", fConfigRevision); n("ConfigPending", __atomic_load_n(&fConfigPending, __ATOMIC_ACQUIRE));
  n("ConfigError", uint32_t(fConfigError));
  IOLockUnlock(fConfigLock);
  if (fPolicyOn) shipLimitSet(fLink.cfg.limit != 0, fLink.cfg.stop_pct, s.hold != 0);
  n("HandoverFault", fHandoverFault); n("PendingSlots", s.pending);
  n("LastACKProperty", fMca.last_property); n("LastACKValue", fMca.last_value); n("LastACKError", uint32_t(fMca.last_result));
  n("Timeouts", fMca.timeouts); n("Fallback", p.fallback);
  for (unsigned i = 0; i < 2; ++i) {
    const GaugeReading &g = fPack[i]; char key[32];
#define PACKNUM(name, value) snprintf(key, sizeof key, "Pack%u" name, i); n(key, uint32_t(value))
    PACKNUM("Valid", g.ok); PACKNUM("SOC", g.socPct); PACKNUM("MA", g.currentMa); PACKNUM("TempDC", g.tempDeciC);
    PACKNUM("MV", g.voltageMv); PACKNUM("Error", g.error); PACKNUM("FailedCommand", g.failedCommand);
    PACKNUM("ISC", fAlerts.isc[i]); PACKNUM("SOA", fAlerts.soa[i]);
    PACKNUM("FirstISC", fAlerts.firstIsc[i]); PACKNUM("FirstSOA", fAlerts.firstSoa[i]);
#undef PACKNUM
  }
  for (unsigned i = 0; i < PIANO_BOARD_TEMP_COUNT; ++i) {
    char key[32]; snprintf(key, sizeof key, "Board%uAgeMs", i); n(key, board ? board->age_ms[i] : ~0u);
  }
  n("BoardValid", board ? board->valid : 0);
  // the charge indicator (charge/pd1; the Ubuntu port's top bar: path, request, input and net battery power)
  const int path = piano_charge_path(&s, &p, &x);
  const int32_t inMw = (x.valid & PIANO_CHG_IN_BUS) && (x.valid & PIANO_CHG_IN_IBUS) && x.bus_mv >= 4000 ?
                       int32_t(int64_t(x.bus_mv) * x.ibus_ma / 1000) : 0;
  int32_t batMw = 0;
  for (unsigned i = 0; i < 2; ++i)
    if (fPack[i].ok) batMw += int32_t(int64_t(fPack[i].voltageMv) * fPack[i].currentMa / 1000);
  n("ChargePath", uint32_t(path)); n("HV", s.hv); n("HVPPS", s.hv_pps); n("HVQC", s.hv_qc); n("HVBudgetMA", s.hv_ma);
  n("InputMW", uint32_t(inMw)); n("BatteryMW", uint32_t(batMw)); n("TermHot", s.term_hot); n("FVHold", s.fv_hold);
  n("FastOptions", (fLink.cfg.hv_order ? 1u : 0u) | (fLink.cfg.hv_caps ? 2u : 0u) | (fLink.cfg.qc ? 4u : 0u) |
                   (fLink.cfg.fv_hot ? 8u : 0u));
  {
    // charge-parity (20261130, the Ubuntu port's protocol string): while the pump holds the source the path is the pump's,
    // named as the top bar names it
    const char *name = piano_charge_path_name(path);
    if (gCpSess && gCpSess->st.state >= PIANO_CPS_OPENING && gCpSess->st.state <= PIANO_CPS_CV) name = "PPS pump";
    if (!fHandover.active() && s.attached && !p.own_bus && (x.valid & PIANO_CHG_IN_GAUGES) &&
        (x.valid & PIANO_CHG_IN_TYPEC) && x.typec_source)
      fHistory.measure(sessionTimeMs(), fPackContinuousMs, batMw, name);
    OSString *osname = OSString::withCString(name);
    if (osname) {d->setObject("ChargePathName", osname); osname->release();}
    n("ChargePathPump", gCpSess && gCpSess->st.state >= PIANO_CPS_OPENING && gCpSess->st.state <= PIANO_CPS_CV ? 1u : 0u);
  }
  if (gCpSess) {   // charge-parity: the pump session's state and its last exit, named (the menu's exit row)
    const char *pumpState = piano_cp_state_name(gCpSess->st.state);
    if (pumpState) {OSString *ps = OSString::withCString(pumpState); if (ps) {d->setObject("PianoPumpState", ps); ps->release();}}
    if (gCpSess->st.exit_reason) {
      OSString *exitName = OSString::withCString(piano_cp_exit_name(gCpSess->st.exit_reason));
      if (exitName) {d->setObject("PianoPumpExit", exitName); exitName->release();}
      n("PianoPumpExitFaults", gCpSess->st.exit_faults);
    }
  }
  publishVotes(d);
  setProperty("PianoCharge", d); d->release();
  // One charger thread builds the next snapshot outside the reader's lock.
  char *next = gBuckText[gBuckPublished ^ 1];
  size_t used = 0;
  auto line = [&](bool console, const char *fmt, auto... args) {
    char text[512];
    snprintf(text, sizeof text, fmt, args...);
    const size_t length = strlen(text);
    if (used + length + 2 <= sizeof gBuckText[0]) {
      memcpy(next + used, text, length);
      used += length;
      next[used++] = '\n';
      next[used] = 0;
    } else console = true;
    if (console) note("%s", text);
  };
  fLog.buck(s, p, x, c, fLink.cfg, fMca, fAlerts, fPack, board, now, fPackMs, fStatusSeq, fConfigRevision,
            fSafetyValid, fCpCtrl, fInhibitUntil > now, path, inMw, batMw, applied, fvMv, fvValid,
            pianolog::piano_log_verbose() || !gChargeLogLock, line);
  followOffers(now, inMw);
  char text[kPumpText];
  powerText(text, sizeof text, now, inMw, batMw);
  line(false, "%s", text);
  heatLine(text, sizeof text);
  line(false, "%s", text);
  if (gCpSess) {
    pumpText(text, sizeof text);
    line(false, "%s", text);
    // What the pump's bus cost, and how soon another list of the source reached the pump: the firmware's word, the list read, the stop.
    const auto &b = gCpHook->busCount();
    const uint8_t *const r = gCpSess->trip;
    IOLockLock(gOfferLock);
    const TransportTimes t = gTimes;
    IOLockUnlock(gOfferLock);
    const auto after = [](uint64_t at, uint64_t from) {return from && at >= from ? int(at - from) : -1;};   // -1: did not happen
    line(false, "pump-bus: repeated=%u failed=%u last=%#x:%d blocks=%u trip=%02x%02x%02x%02x%02x/%02x%02x%02x%02x%02x",
         b.repeated, b.failed, b.reg, int(b.result), gCpHook->blockRereads(), r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9]);
    line(false, "pump-offer: notices=%u folds=%u read_ms=%u/%u notice_to_fold_ms=%d fold_to_stop_ms=%d stop_bus=%dmV warm_flag=%u",
         t.notices, t.folds, t.offerMs, t.offerMaxMs, after(t.foldedAt, t.noticeAt), after(t.stopAt, t.foldedAt),
         gCpSess->st.fail_vbus_mv, gSourceWarm);
  }
  {
    mippsText(text, sizeof text, now);
    line(false, "%s", text);
    if (gMippsRuns) {
      // when each step was done, in ms after the start: the stock tablet needs 1270 for all of it
      size_t used = strlcpy(text, "mipps-steps:", sizeof text);
      for (uint32_t i = 1; i < PIANO_MIPPS_STEPS && used < sizeof text; ++i)
        if (gMipps.step_ms[i]) used += size_t(snprintf(text + used, sizeof text - used, " %s=%u", piano_mipps_step_name(i), gMipps.step_ms[i]));
      line(false, "%s", text);
    }
    sourceListsText(text, sizeof text, now);
    line(false, "%s", text);
    for (unsigned i = 0; const auto *c = gOffers.last(i); ++i) {   // the newest first
      pianopower::ChargeOffers::text(*c, text, sizeof text);
      line(false, "charger-offer: [%llus] %s", c->atMs > fStartMs ? (c->atMs - fStartMs) / 1000 : 0, text);
    }
  }
  if (gChargeLogLock) {
    IOLockLock(gChargeLogLock);
    gBuckPublished ^= 1;
    IOLockUnlock(gChargeLogLock);
  }
}

// kOff: the thread hands the charger over (decide with the sleep flag until the plan is ready, at most 2 s) and acknowledges; the
// answer here gives it 3 s. kOn after an off: one more wake, which the next decision sends everything again for.
IOReturn PianoPower::setPowerState(unsigned long state, IOService *)
{
  if (!fPolicyOn) return kIOPMAckImplied;
  const bool off = state == pianopower::kOff;
  if (off && gArgs.sourceLease) {
    PianoUsbcObservation observed = {};
    piano_usbc_observation(&observed);
    if (piano_usbc_source_valid(&observed, observed.source_ticket, nowMs()) &&
        pianopower::cancelSystemSleep("PianoPower", "USB source lease remains active") == kIOReturnSuccess)
      return kIOPMAckImplied;
  }
  if (!fHandover.request(off)) return kIOPMAckImplied;
  thread_wakeup((event_t)this);
  return off ? 3000 * 1000 : kIOPMAckImplied;
}

// IOPlatformWakeAction: run by the kernel after every suspend, once the drivers' lines are back (IOPlatformActionsPostResume).
IOReturn PianoPower::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  if (name && name->isEqualTo("IOPlatformWakeAction")) {
    piano_adsp_wake_drain();
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

// Shutdown or restart: end any pump or 9 V session, hand the source back at 5 V and preserve charging protection, for at most 10 s.
void PianoPower::systemWillShutdown(IOOptionBits specifier)
{
  if (fPolicyOn) {
    __atomic_store_n(&fShutdownAsk, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)this);
    for (unsigned waited = 0; waited < 10500 && !__atomic_load_n(&fShutdownDone, __ATOMIC_ACQUIRE); waited += 10) IOSleep(10);
  }
  IOService::systemWillShutdown(specifier);
}

// MiPPS's key file (ChargeMipps.h): the private EFI/UniXNU/firmware/PianoPower/mipps-keys.bin, checked against the kext's PRIVATE pin
// (size and SHA-256 taken at build time from private/charging/, never printed), parsed, and the loader's copy wiped. Thread context.
void PianoPower::mippsLoadKeys()
{
#if PIANO_POWER_MIPPS_FILE
  PianoFirmware fw = {};
  const int rc = piano_fw_load(&piano_fw_pianopower_mipps_keys_pin, piano_fw_pianopower_mipps_keys, piano_fw_pianopower_mipps_keys_size,
                               5, &fw);
  if (rc != PIANO_FW_OK) {
    snprintf(gMippsText, sizeof gMippsText, "key file PianoPower/mipps-keys.bin: %s (%s): no adapter can be authenticated, standard PPS available", piano_fw_error(rc),
             fw.trail[0] ? fw.trail : "no source tried");
  } else {
    const int parsed = piano_mipps_keys_parse(fw.data, fw.size, &gMippsKeys);
    if (fw.owned && fw.data) memset(const_cast<uint8_t *>(fw.data), 0, fw.size);
    if (parsed == PIANO_MIPPS_OK)
      snprintf(gMippsText, sizeof gMippsText, "%u keys from %s (private pin matched): MiPPS ready", gMippsKeys.count,
               piano_fw_source(fw.source));
    else
      snprintf(gMippsText, sizeof gMippsText, "key file PianoPower/mipps-keys.bin: %s: no adapter can be authenticated, standard PPS available",
               piano_mipps_error_name(parsed));
  }
  piano_fw_release(&fw);
#else
  // The public build carries no key (and no hash of one): the user's own key file on the ESP, which the installer wrote from their own
  // tablet's HyperOS (tooling/installer/mipps_keys.py), checked only by its own format and trailing SHA-256 (piano_mipps_keys_parse);
  // no file -> charging as today. Never a byte or hash of the material in a log.
  PianoFirmware fw = {};
  const uint32_t maxBytes = 16u + 48u * PIANO_MIPPS_KEYS_MAX + 32u;   // the largest well-formed key file
  const int rc = piano_fw_read_esp(PIANO_MIPPS_KEY_FILE, maxBytes, 5, &fw);
  if (rc != PIANO_FW_OK) {
    snprintf(gMippsText, sizeof gMippsText, "no key file %s on the ESP (%s): no adapter can be authenticated, standard PPS available (charging as today)",
             PIANO_MIPPS_KEY_FILE, piano_fw_error(rc));
  } else {
    const int parsed = piano_mipps_keys_parse(fw.data, fw.size, &gMippsKeys);
    if (fw.owned && fw.data) memset(const_cast<uint8_t *>(fw.data), 0, fw.size);
    if (parsed == PIANO_MIPPS_OK)
      snprintf(gMippsText, sizeof gMippsText, "%u keys from the ESP (self-checked, this tablet's own): MiPPS ready", gMippsKeys.count);
    else
      snprintf(gMippsText, sizeof gMippsText, "key file %s: %s: no adapter can be authenticated, standard PPS available",
               PIANO_MIPPS_KEY_FILE, piano_mipps_error_name(parsed));
  }
  piano_fw_release(&fw);
#endif
  note("MiPPS: %s", gMippsText);
  setProperty("PianoMipps", gMippsText);
}

void PianoPower::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-power");
  static_cast<PianoPower *>(self)->run();
}

bool PianoPower::probeSpmi()
{
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    stage(-1, "SPMI arbiter windows do not map");
    return false;
  }
  fArbiter = spmiArbiter(gIo);
  note("spmi: arbiter version %#x, %u APIDs%s", fArbiter.version, fArbiter.count, fArbiter.v7 ? "" : " (not a v7 arbiter: stop)");
  if (!fArbiter.v7) {
    if (gArgs.ponHistory) readPonHistory(gIo, fArbiter, note);
    stage(-1, "SPMI arbiter");
    return false;
  }
  if (gArgs.ponHistory) readPonHistory(gIo, fArbiter, note);
  if (!gArgs.level) return true;
  fCharger = discoverCharger(gIo, fArbiter);
  note("charger PMIC (SID 7): %u peripherals, owned by EE0 %u, EE1 %u, EE2 %u, EE3 %u, others %u", fCharger.peripherals,
       fCharger.ownedBy[0], fCharger.ownedBy[1], fCharger.ownedBy[2], fCharger.ownedBy[3],
       fCharger.ownedBy[4] + fCharger.ownedBy[5] + fCharger.ownedBy[6] + fCharger.ownedBy[7]);
  if (!fCharger.found) {
    note("charger: not found (%s; REVID type %#x model %#x): no port state in the report", fCharger.why, fCharger.revType,
         fCharger.model);
    stage(1, "SPMI (no charger layout)");
    return true;
  }
  note("charger: PMIH010x model %#x, charger block %#x (subtype %#x, APID %d, owner EE %u), DCDC %#x (APID %d, EE %u), "
       "USBIN %#x (APID %d, EE %u), Type-C %#x (APID %d, EE %u)%s",
       fCharger.model, fCharger.charger.address, fCharger.subtype, fCharger.charger.apid, fCharger.charger.owner,
       fCharger.dcdc.address, fCharger.dcdc.apid, fCharger.dcdc.owner, fCharger.usbin.address, fCharger.usbin.apid,
       fCharger.usbin.owner, fCharger.typec.address, fCharger.typec.apid, fCharger.typec.owner,
       fCharger.charger.owner ? ": writes belong to that EE (the DSP's firmware), this side reads" : "");
  fSpmi = true;
  stage(1, "SPMI");
  return true;
}

// Once, read only: every SID 7 peripheral from the charger block to Type-C + 0x400 with its TYPE/SUBTYPE, owner, status bytes and
// real-time interrupt status, so a log shows the charger complex's map (ChargerWdog.h's places are inferred).
void PianoPower::surveyChargerBlocks()
{
  if (!fCharger.found) return;
  const uint16_t first = fCharger.charger.address, last = uint16_t(fCharger.typec.address + 0x400);
  for (uint32_t i = 0; i < fArbiter.count; ++i) {
    const uint32_t map = spmiMap(gIo, i);
    const uint16_t ppid = spmiPpid(map);
    if (!map || (ppid >> 8) != kChargerSid) continue;
    const uint16_t address = uint16_t((ppid & 0xff) << 8);
    if (address < first || address > last) continue;
    uint8_t id[2] = {}, st[8] = {}, rt = 0, cfg[3] = {};
    const bool idOk = spmiRead(gIo, int(i), 4, id, 2) == ReadResult::ok;
    const bool stOk = spmiRead(gIo, int(i), 0x06, st, 8) == ReadResult::ok;
    spmiRead(gIo, int(i), kBlockRt, &rt, 1);
    const bool cfgOk = spmiRead(gIo, int(i), 0x51, cfg, 3) == ReadResult::ok;
    note("charger block %#06x: APID %u EE %u, type %s%02x/%02x, +06 %02x %02x %02x %02x %02x %02x %02x %02x%s, rt %#x, +51..53 %02x %02x %02x%s",
         address, i, spmiOwner(gIo, i), idOk ? "" : "? ", id[0], id[1], st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
         stOk ? "" : " (not read)", rt, cfg[0], cfg[1], cfg[2], cfgOk ? "" : " (not read)");
  }
}

void PianoPower::wdogWriteLine(const char *what, const WdogWrite &r)
{
  if (!r.done) return;
  if (r.reg == kMiscPet)
    note("wdog: %s: MISC %#06x +0x43 = 0x01 (pet): %s (channel status %#x)", what, fWdog.misc.address, r.ok ? "ok" : "FAILED", r.status);
  else
    note("wdog: %s: MISC %#06x +0x53 %#04x -> %#04x (bit 7, a bite disables charging, cleared; bark %u s, bite %u s kept): %s, "
         "read back %s%#04x (channel status %#x)", what, fWdog.misc.address, r.before, r.value, barkSeconds(r.before),
         biteSeconds(r.before), r.ok ? "ok" : "FAILED", r.readBack ? "" : "not read, ", r.after, r.status);
}

// After the SPMI probe, before anything else that takes time: locate MISC and CHGR, log the watchdog as the boot stages left it,
// then (by piano-power-wdog) the clear and the first pet.
void PianoPower::startWdog()
{
  fWdog.mode = WdogMode(gArgs.wdog);
  fWdog.locate(gIo, fArbiter, fCharger);
  if (!fWdog.located) {
    note("wdog: %s", fWdog.why);
    note("chgen: CHGR not located: no write");
    note("complex: the charger's blocks are not located: no snapshot, no watch, no recovery");
    return;
  }
  const WdogBlock &m = fWdog.misc, &c = fWdog.chgr;
  note("wdog: piano-power-wdog=%u (%s); CHGR %#06x (APID %d, EE %u, type %02x/%02x), MISC %#06x (APID %d, EE %u, type %02x/%02x)%s%s",
       gArgs.wdog, wdogModeName(fWdog.mode), c.address, c.apid, c.owner, c.type, c.subtype, m.address, m.apid, m.owner, m.type,
       m.subtype, fWdog.why[0] ? ": no write: " : "", fWdog.why);
  if (!fWdog.why[0] && fWdog.mode != WdogMode::off) {
    if (!mapChnl(0, m.apid)) note("wdog: MISC's write channel does not map: no write");
  }
  const WdogView before = fWdog.read(gIo);
  if (before.cfgOk)
    note("wdog: as the boot stages left it: WD_CFG (+0x51) %#04x (timer %s, on plug-in %s, bark irq %u, bite irq %u, AFP on bite %u), "
         "timeouts (+0x53) %#04x (a bite %s charging, bark %u s, bite %u s, snarl field %u); MISC rt %#x; CHGR state %u (%s), "
         "+0x42 enable command %#04x, +0x51 cfg2 %#04x",
         before.wdCfg, before.wdCfg & kWdTimerOn ? "on" : "off", before.wdCfg & kWdOnPlugin ? "on" : "off",
         before.wdCfg & kWdBarkIrq ? 1u : 0u, before.wdCfg & kWdBiteIrq ? 1u : 0u, before.wdCfg & kWdAfp ? 1u : 0u, before.timeouts,
         before.biteStops() ? "DISABLES" : "does not disable", barkSeconds(before.timeouts), biteSeconds(before.timeouts),
         (before.timeouts >> 4) & 7u, before.miscRt, before.state(), chargerStateName(before.state()), before.chgrCmd[2],
         before.chgrCfg[1]);
  else
    note("wdog: MISC's configuration does not read");
  WdogWrite clear, pet;
  fWdog.check(gIo, gWriter, nowMs(), &clear, &pet);
  wdogWriteLine("start", clear);
  wdogWriteLine("first", pet);
  if (fWdog.petting)
    note("wdog: petting every %u ms from this thread (a quarter of the %u s bark time, 4-15 s)", fWdog.petMs, barkSeconds(fWdog.last.timeouts));
  else if (!fWdog.why[0] && fWdog.mode != WdogMode::off)
    note("wdog: not armed (WD_CFG bit 0/1 clear): no pet, no clear%s", fWdog.refused ? " (refused writes!)" : "");
  startChgen(before);
  startFix();
}

// The charger complex (ChargerFix.h, charging-policy.md §20): its seven blocks, their configuration as the boot stages left it (one
// line a block, read only), the watch from now (piano-power-chgwatch), and with piano-power-chgfix the recovery's channels and the
// start guard.
void PianoPower::startFix()
{
  fCx.locate(gIo, fArbiter, fCharger);
  fFix.mode = FixMode(gArgs.chgfix);
  fFix.locate(fCx, fChgEn);
  if (fFix.mode != FixMode::off && fChgEn.mode == ChgEnMode::pulse) {
    fChgEn.mode = ChgEnMode::restore;   // one pulser: two would confound each other's judgement
    note("chgen: piano-power-chgen=2 with piano-power-chgfix: the pulses are chgfix's step A (chgen sets an enable that reads off only)");
  }
  if (!fCx.located) {
    note("complex: not located (no Type-C block): no snapshot, no watch, no recovery");
    return;
  }
  char line[480];
  {
    CxText t(line, sizeof line);
    t.text("complex: the blocks at their SCHG places from Type-C (inferred):");
    for (unsigned i = 0; i < kCxBlocks; ++i) {
      const CxBlock &b = fCx.b[i];
      char one[64];
      snprintf(one, sizeof one, "%s %s%#06x APID %d EE %u type %02x/%02x", i ? "," : "", cxName(i), b.address, b.apid, b.owner, b.type,
               b.subtype);
      t.text(one);
    }
  }
  note("%s", line);
  const uint64_t now = nowMs();
  fCxLast = fCx.read(gIo, true, now);
  fCxHave = true;
  fWatch.see(fCxLast, nullptr);
  cxStatusText(fCxLast, line, sizeof line);
  note("complex: status +06..+0f, rt: %s", line);
  // the configuration once (what the boot stages left: currents, float voltage, JEITA, timers, AICL, thermal sources), +40..+bf
  for (unsigned i = 0; i < kCxBlocks; ++i) {
    const CxRegs &r = fCxLast.r[i];
    CxText t(line, sizeof line);
    for (unsigned k = 0; k < kCxCfgBytes; ++k) {
      if (k % 8 == 0 && k) t.put(k % 32 ? ' ' : '|');
      if (r.cfgOk & (1u << (k / 8))) t.hex(r.cfg[k]);
      else t.text("--");
    }
    note("complex: %s %#06x +40..+bf: %s", cxName(i), fCx.b[i].address, line);
  }
  if (gArgs.chgwatch) {
    fWatch.extend(now, uint64_t(gArgs.chgwatch) * 1000);
    note("complex: watching the charger's state every 2 s for %u s (piano-power-chgwatch; read only)", gArgs.chgwatch);
  }
  if (fFix.mode != FixMode::off && !fFix.why[0]) {
    // the channels: CHGR's (when chgen=0 left it unmapped), MISC's (when the watchdog's mode left it unmapped), USBIN's
    const bool chgr = mapChnl(1, fFix.chgr.apid), misc = !fFix.misc.ours() || mapChnl(0, fFix.misc.apid),
               usbin = !fFix.usbin.ours() || mapChnl(2, fFix.usbin.apid);
    if (!chgr) fFix.why = "CHGR's write channel does not map";
    if (!misc || !usbin) note("chgfix: %s's write channel does not map: its step fails", !misc ? "MISC" : "USBIN");
  }
  note("chgfix: piano-power-chgfix=%u (%s)%s%s%s", gArgs.chgfix, fixModeName(fFix.mode),
       gArgs.level >= 2 && fFix.mode != FixMode::off ? "; level 2: no step (the DSP's firmware owns the charger)" : "",
       fFix.why[0] ? "; no write: " : "", fFix.why);
  const PortState p = readPort(gIo, fCharger);
  fixEventLine(now, fFix.startGuard(gIo, gWriter, p.ok && p.sourceSeen));
  publishCharger();
}

void PianoPower::keepChange(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(fChanges[fChangesNext], sizeof fChanges[0], fmt, ap);
  va_end(ap);
  fChangesNext = (fChangesNext + 1) % kChanges;
  if (fChangesCount < kChanges) fChangesCount++;
}

// The watch saw CHGR's state change between two ticks: the line, the record, the picture published at once.
void PianoPower::watchLine(const CxTransition &x)
{
  const uint64_t a = x.fromMs > fStartMs ? x.fromMs - fStartMs : 0, b = x.toMs > fStartMs ? x.toMs - fStartMs : 0;
  note("[%llus] chgr: watch: CHGR state %u (%s) -> %u (%s)%s between +%llu.%llu s and +%llu.%llu s (XNU uptime %llu.%llu s): %s",
       b / 1000, x.from, chargerStateName(x.from), x.to, chargerStateName(x.to), x.stop ? ", the STOP," : "", a / 1000, a % 1000 / 100,
       b / 1000, b % 1000 / 100, x.toMs / 1000, x.toMs % 1000 / 100, x.diff);
  keepChange("+%llu.%llu s (uptime %llu.%llu s) state %u -> %u: %s", b / 1000, b % 1000 / 100, x.toMs / 1000, x.toMs % 1000 / 100,
             x.from, x.to, x.diff);
  publishCharger();
}

void PianoPower::fixEventLine(uint64_t now, const FixEvent &ev)
{
  if (ev.kind == FixEvent::none) return;
  const uint64_t t = now > fStartMs ? (now - fStartMs) / 1000 : 0;
  switch (ev.kind) {
    case FixEvent::skipped:
      note("[%llus] chgfix: step %c: %s", t, fixStepLetter(ev.step), ev.why);
      break;
    case FixEvent::wrote:
    case FixEvent::guard:
      note("[%llus] chgfix: %s%s (attempt %u): %s %#06x +%#04x %#04x -> %#04x: %s, read back %s%#04x, CHGR state now %u (%s) (channel "
           "status %#x)%s%s",
           t, ev.kind == FixEvent::guard ? "" : "step ", ev.kind == FixEvent::guard ? "start guard" : fixStepName(ev.step),
           ev.attempt, ev.block, ev.address, ev.reg, ev.before, ev.value, ev.ok ? "ok" : "FAILED", ev.readBack ? "" : "not read, ",
           ev.after, ev.state, chargerStateName(ev.state), ev.status, ev.why[0] ? "; " : "", ev.why);
      keepChange("+%llu s chgfix %s %s +%#04x %#04x -> %#04x %s", t, ev.kind == FixEvent::guard ? "guard" : ev.what, ev.block, ev.reg,
                 ev.before, ev.value, ev.ok ? "ok" : "FAILED");
      break;
    case FixEvent::judged:
      note("[%llus] chgfix: after step %s (attempt %u): CHGR state %u (%s), the packs %+d mA: %s", t, fixStepName(ev.step), ev.attempt,
           ev.state, chargerStateName(ev.state), ev.packsMa, ev.why);
      keepChange("+%llu s chgfix step %c judged: state %u, %+d mA: %s", t, fixStepLetter(ev.step), ev.state, ev.packsMa, ev.why);
      break;
    case FixEvent::finished:
      note("[%llus] chgfix: %s (%u attempts, %u worked)", t, ev.why, fFix.attempts, fFix.successes);
      break;
    default:
      break;
  }
  publishCharger();
}

// The recovery's turn (ChargerFix::poll): at its own deadlines, with every watch tick and every report. The port read afresh; the
// packs read afresh for a judge.
void PianoPower::fixPoll(uint64_t now)
{
  if (fFix.mode == FixMode::off || fFix.why[0] || gSourcePower.gate.ownsHardware()) return;
  if (fFix.judgeDue(now)) {
    sampleGauges();
    fGaugeCadence.sampled(now);
  }
  const PortState p = readPort(gIo, fCharger);
  const ChgEnInputs in = chgenInputs(&p);
  const FixEvent ev = fFix.poll(gIo, gWriter, fChgEn, in, gArgs.level == 1, fBattery.ok ? fBattery.currentMa : 0, now);
  if (ev.kind == FixEvent::wrote || ev.kind == FixEvent::judged) fWatch.extend(now, 90000);   // a restart, and a stop again, timed
  fixEventLine(now, ev);
}

// The picture for a shell (read only; refreshed with every report, watch change and recovery event):
//   PianoCharger         a dictionary: time-s, uptime-ms, state, state-name, packs-mA (text, signed), packs-mV, soc, the status
//                        bytes +0x06..+0x10 of each block (data, named CHGR .. MISC), the configuration +0x40..+0xbf (CHGR-40 ..),
//                        stops, first-stop-s, chgfix, chgfix-attempts;
//   PianoChargerText     the same in one line;
//   PianoChargerChanges  the last eight changes (watch transitions, recovery writes and judges), oldest first.
void PianoPower::publishCharger()
{
  if (!fCx.located || !fCxHave) return;
  const uint64_t now = nowMs(), t = (now - fStartMs) / 1000;
  OSDictionary *d = OSDictionary::withCapacity(24);
  if (!d) return;
  auto num = [&](const char *key, uint64_t v) {
    if (OSNumber *n = OSNumber::withNumber((unsigned long long)v, 64)) {
      d->setObject(key, n);
      n->release();
    }
  };
  auto str = [&](const char *key, const char *v) {
    if (OSString *s = OSString::withCString(v)) {
      d->setObject(key, s);
      s->release();
    }
  };
  auto data = [&](const char *key, const void *bytes, unsigned n) {
    if (OSData *o = OSData::withBytes(bytes, n)) {
      d->setObject(key, o);
      o->release();
    }
  };
  const CxSnapshot &s = fCxLast;
  num("time-s", t);
  num("uptime-ms", now);
  num("snapshot-s", s.ms > fStartMs ? (s.ms - fStartMs) / 1000 : 0);
  num("state", s.chgrState());
  str("state-name", chargerStateName(s.chgrState()));
  char ma[16], text[160];
  snprintf(ma, sizeof ma, "%+d", fBattery.ok ? fBattery.currentMa : 0);
  str("packs-mA", fBattery.ok ? ma : "?");
  if (fBattery.ok) {   // no number for a reading that is not there
    num("packs-mV", uint64_t(fBattery.voltageMv));
    num("soc", uint64_t(fBattery.socPct));
  }
  for (unsigned i = 0; i < kCxBlocks; ++i) {
    const CxRegs &r = s.r[i];
    if (r.statusOk) data(cxName(i), r.status, kCxStatusBytes);
    if (s.full && r.cfgOk == 0xffff) {
      char key[16];
      snprintf(key, sizeof key, "%s-40", cxName(i));
      data(key, r.cfg, kCxCfgBytes);
    }
  }
  num("stops", fWatch.stops);
  num("first-stop-s", fWatch.firstStopMs > fStartMs ? (fWatch.firstStopMs - fStartMs) / 1000 : 0);
  num("first-stop-uptime-ms", fWatch.firstStopMs);
  num("watching", fWatch.active ? 1 : 0);
  snprintf(text, sizeof text, "piano-power-chgfix=%u: %s%s%c (attempt %u)", gArgs.chgfix, fFix.statusWhat,
           fFix.statusStep != FixStep::none ? "; step " : "", fFix.statusStep != FixStep::none ? fixStepLetter(fFix.statusStep) : ' ',
           fFix.statusAttempt);
  str("chgfix", text);
  num("chgfix-attempts", fFix.attempts);
  setProperty("PianoCharger", d);
  d->release();
  char line[600];
  const int n = snprintf(line, sizeof line, "[%llus] state %u (%s), packs %s mA %d mV %d %%, stops %u, %s | ", t, s.chgrState(),
                         chargerStateName(s.chgrState()), fBattery.ok ? ma : "?", fBattery.voltageMv, fBattery.socPct, fWatch.stops,
                         text);
  if (n > 0 && unsigned(n) < sizeof line) cxStatusText(s, line + n, unsigned(sizeof line - unsigned(n)));
  if (OSString *o = OSString::withCString(line)) {
    setProperty("PianoChargerText", o);
    o->release();
  }
  if (OSArray *a = OSArray::withCapacity(kChanges)) {
    for (unsigned k = 0; k < fChangesCount; ++k) {
      const unsigned i = (fChangesNext + kChanges - fChangesCount + k) % kChanges;
      if (OSString *o = OSString::withCString(fChanges[i])) {
        a->setObject(o);
        o->release();
      }
    }
    setProperty("PianoChargerChanges", a);
    a->release();
  }
}

// The charging enable command (ChargerEnable.h, charging-policy.md §19): CHGR from ChargerWdog's locate, its EE 0 APID the only one
// written (its channel mapped only when the gate passes), the other mapping of the same PPID named; the decisions are the reports'.
void PianoPower::startChgen(const WdogView &v)
{
  fChgEn.mode = ChgEnMode(gArgs.chgen);
  fChgEn.locate(fWdog);
  const WdogBlock &c = fChgEn.chgr;
  const Apid other = fChgEn.located ? otherMapping(gIo, fArbiter, c.address, c.apid) : Apid();
  if (!fChgEn.why[0] && fChgEn.mode != ChgEnMode::off && !mapChnl(1, c.apid)) {
    note("chgen: CHGR's write channel does not map: no write");
    fChgEn.mode = ChgEnMode::off;
  }
  const uint8_t cmd = v.chgrCmd[2], cfg2 = v.chgrCfg[1];
  note("chgen: piano-power-chgen=%u (%s); CHGR %#06x APID %d (EE %u: the one written), %s APID %d (EE %u%s); +0x42 %#04x (the "
       "enable command %s), +0x51 %#04x (%s, %s, inhibit %s)%s%s",
       gArgs.chgen, chgEnModeName(fChgEn.mode), c.address, c.apid, c.owner, other.apid >= 0 ? "also" : "no other mapping:",
       other.apid, other.owner, other.apid >= 0 && other.owner == 3 ? ": the DSP's channel (inferred), never written" : "", cmd,
       !v.chgrCmdOk ? "not read" : cmd & kChgEnableBit ? "ON" : "OFF", cfg2, !v.chgrCfgOk ? "not read" : cfg2 & kChgEnSrcPin ? "the PIN decides" : "the command decides",
       cfg2 & kChgEnPolarity ? "pin active low" : "active high", cfg2 & 1 ? "on" : "off", fChgEn.why[0] ? "; no write: " : "",
       fChgEn.why);
}

void PianoPower::chgenWriteLine(uint64_t t, const ChgEnWrite &r)
{
  if (!r.done) return;
  note("[%llus] chgen: %s: CHGR %#06x +0x42 %#04x -> %#04x (bit 0, the charging enable command): %s, read back %s%#04x, state now %u "
       "(%s) (channel status %#x)%s",
       t, r.what, fChgEn.chgr.address, r.before, r.value, r.ok ? "ok" : "FAILED", r.readBack ? "" : "not read, ", r.after,
       r.stateAfter, chargerStateName(r.stateAfter), r.status, fChgEn.refused ? "; refused writes!" : "");
}

// With every report, after the watchdog's read: what changed in CHGR and MISC since the last report, who changed the enable command
// (not us: ours are logged as they are made), then the decision. *why gets the reason no write was made (for the charging: line).
// The battery and the port as the gates of ChargerEnable and ChargerFix take them: the latest gauge readings, the port state given.
ChgEnInputs PianoPower::chgenInputs(const PortState *p)
{
  ChgEnInputs in;
  in.packsOk = fPack[0].ok && fPack[1].ok && fHeat.valid;
  for (unsigned i = 0; i < 2; ++i) {
    const GaugeReading &g = fPack[i];
    if (!g.ok) continue;
    if (g.voltageMv > in.maxPackMv) in.maxPackMv = g.voltageMv;
    if (g.socPct > in.maxSocPct) in.maxSocPct = g.socPct;
    in.anyFull |= (g.status & kGaugeFc) != 0;
    if (i == 0 || !fPack[0].ok || g.tempDeciC < in.minDeciC) in.minDeciC = g.tempDeciC;
    if (i == 0 || !fPack[0].ok || g.tempDeciC > in.maxDeciC) in.maxDeciC = g.tempDeciC;
  }
  in.sourcePresent = p && p->ok && p->sourceSeen;
  const PianoChargeConfig &charge = fLink.cfg;
  const PianoChargeState &state = fLink.st;
  in.policyInhibit = fPolicyOn && charge.writes &&
    (charge.admin_stop || state.disabled || state.hot || state.cold || state.term_hot ||
     (charge.limit && charge.stop_pct < 100 && (state.hold || in.maxSocPct >= charge.stop_pct ||
                                               fHandover.active() || fShutdownSeen)));
  in.dspOwns = fWdog.dspOwns;
  if (gArgs.level >= 2 && !in.dspOwns) {
    PianoAdspStatus s;
    piano_adsp_status(&s);
    in.dspOwns = s.slave >= 0 && (s.slave & 2);
  }
  return in;
}

void PianoPower::chgenStep(uint64_t t, const PortState *p, char *why, size_t whySize)
{
  if (why && whySize) why[0] = 0;
  if (!fChgEn.located || gSourcePower.gate.ownsHardware()) return;
  const ChgEnInputs in = chgenInputs(p);
  char diff[400];
  const ChgEnResult r = fChgEn.check(gIo, gWriter, fWdog.last, in, nowMs(), diff, sizeof diff);
  const uint64_t since = r.sinceMs > fStartMs ? (r.sinceMs - fStartMs) / 1000 : 0;
  // the changes of CHGR and MISC alone, when the complex's snapshot (all seven blocks, report()) is not there to say them
  if (r.changed && !fCx.located) note("[%llus] chgr: changed since [%llus]: %s", t, since, diff);
  if (r.cmdCleared || r.cmdSet)
    note("[%llus] chgen: the enable command went %#04x -> %#04x between [%llus] and [%llus], not by PianoPower; CHGR state %u -> %u (%s); %s",
         t, r.cmdWas, r.cmdNow, since, t, r.stateWas, fWdog.last.state(), chargerStateName(fWdog.last.state()),
         in.dspOwns ? "the DSP runs: its firmware, or the PMIC" : "the DSP is not running: the PMIC itself or another EE");
  if (r.judged)
    note("[%llus] chgen: after the %s at [%llus]: CHGR state %u (%s), +0x42 %#04x, the packs %+d mA: %s", t, r.judgedWhat,
         r.judgedWriteMs > fStartMs ? (r.judgedWriteMs - fStartMs) / 1000 : 0, fWdog.last.state(), chargerStateName(fWdog.last.state()),
         r.cmdNow, fBattery.currentMa, fBattery.currentMa >= 50 ? "CHARGING again"
                                       : fWdog.last.state() != kChgrDisabled ? "the charger left DISABLED" : "no change");
  chgenWriteLine(t, r.write);
  if (why && whySize && r.why[0] && fWdog.last.state() == kChgrDisabled) strlcpy(why, r.why, whySize);
}

// "wdog: ..." with every report: the watchdog and charger state as read now and what the pets have done.
void PianoPower::wdogLine(char *line, size_t size, uint64_t t)
{
  const WdogView &v = fWdog.last;
  snprintf(line, size,
           "[%llus] wdog: WD_CFG %#04x timeouts %#04x (bite %s charging), MISC %02x %02x %02x %02x %02x %02x %02x %02x rt %#x; CHGR "
           "state %u (%s) %02x %02x %02x %02x %02x %02x %02x %02x rt %#x cmd %02x %02x %02x; pets %u (%u failed%s), clears %u (%u "
           "failed)%s%s",
           t, v.wdCfg, v.timeouts, v.biteStops() ? "disables" : "does not disable", v.misc[0], v.misc[1], v.misc[2], v.misc[3],
           v.misc[4], v.misc[5], v.misc[6], v.misc[7], v.miscRt, v.state(), chargerStateName(v.state()), v.chgr[0], v.chgr[1],
           v.chgr[2], v.chgr[3], v.chgr[4], v.chgr[5], v.chgr[6], v.chgr[7], v.chgrRt, v.chgrCmd[0], v.chgrCmd[1], v.chgrCmd[2],
           fWdog.pets, fWdog.petFailures, fWdog.petting ? "" : ", not petting", fWdog.clears, fWdog.clearFailures,
           fWdog.dspOwns ? "; the DSP owns the configuration" : "", fWdog.why[0] ? "; no write: " : "");
  if (fWdog.why[0]) strlcat(line, fWdog.why, size);
}

// "rtc: COUNT (DATE UTC, offset N from SOURCE), enabled E": tooling/native/rtc-offset.py pairs these lines with the Mac's clock.
void PianoPower::readRtcLine(char *line, size_t size)
{
  fRtc = readRtc(gIo, fArbiter, gArgs.hasRtcOffset, gArgs.rtcOffset, &fRtc);
  const RtcReading &r = fRtc;
  if (!r.ok) {
    snprintf(line, size, "rtc: not read (%s)", r.why);
    return;
  }
  struct piano_rtc_date d;
  piano_rtc_civil(r.utc, &d);
  if (r.source == RtcOffsetSource::none)
    snprintf(line, size, "rtc: %u (no offset: the SDAM cell does not read and there is no piano-rtc-offset), enabled %u", r.count,
             r.enabled ? 1u : 0u);
  else if (!r.dated)
    snprintf(line, size, "rtc: %u (+ offset %u from %s = %u, year %u: not a date, measure piano-rtc-offset), enabled %u", r.count,
             r.offset, rtcSourceName(r.source), r.utc, d.year, r.enabled ? 1u : 0u);
  else
    snprintf(line, size, "rtc: %u (%04u-%02u-%02u %02u:%02u:%02u UTC, offset %u from %s), enabled %u", r.count, d.year, d.month,
             d.day, d.hour, d.minute, d.second, r.offset, rtcSourceName(r.source), r.enabled ? 1u : 0u);
}

// The SDAM offset cell follows the clock (docs/drivers/rtc.md §10, PmicRtcStore.h): after a clock set (timed's network step, the
// Date & Time pane) or 2 s of drift, cell = the calendar - the count, so the next boot's calendar (k27 0060 piano-rtc=1 from the
// cell: build-esp.py --rtc-offset sdam) starts right even after the count restarted. Written under the SPMI lock, read back; three
// failed writes in a row stop it for the boot. piano-rtc-store=0: never written.
void PianoPower::keepRtcCell(uint64_t t)
{
  if (fRtcCellFailures >= 3) return;
  clock_sec_t sec = 0;
  clock_usec_t usec = 0;
  clock_get_calendar_microtime(&sec, &usec);
  const RtcCellStore s = rtcCellToStore(fRtc, uint64_t(sec), gArgs.rtcStore);
  if (!s.write) return;
  const uint32_t old = fRtc.sdamOffset;
  uint32_t status = 0;
  const bool wrote = sdamCellWrite(fRtc.sdam.apid, s.cell, &status);
  uint8_t back[4] = {};
  const bool read = spmiRead(gIo, fRtc.sdam.apid, PIANO_RTC_SDAM_OFFSET, back, 4) == ReadResult::ok;
  const uint32_t now = piano_rtc_le32(back);
  const bool ok = wrote && read && now == s.cell;
  if (ok) {
    ++fRtcCellWrites;
    fRtcCellFailures = 0;
    fRtc.sdamOffset = now;
  } else {
    ++fRtcCellFailures;
  }
  struct piano_rtc_date d;
  piano_rtc_civil(uint32_t(sec), &d);
  note("[%llus] rtc: the clock (%04u-%02u-%02u %02u:%02u:%02u UTC) is not count %u + the SDAM cell %u: cell -> %u, %s %u (status %#x; "
       "%u stored this boot)", t, d.year, d.month, d.day, d.hour, d.minute, d.second, fRtc.count, old,
       s.cell, ok ? "reads back" : !wrote ? "WRITE FAILED, reads" : !read ? "written, the read-back failed:" : "MISMATCH, reads", now,
       status, fRtcCellWrites);
}

void PianoPower::surveyAdsp()
{
  PianoAdspSurvey s;
  if (piano_adsp_survey(&s)) {
    note("adsp: survey: window %d does not map", s.mapped);
    return;
  }
  const char *state = s.slave < 0 ? "no SMP2P state from the DSP: not running"
                      : s.slave & 1 ? "fatal"
                      : s.slave & 2 ? "running (ready)"
                      : "SMP2P item there, not ready";
  note("adsp: survey: SMEM APPS/ADSP partition %s, items %#x, slave-kernel %d (%s), AOSS %#x, RSC id %#x%s%s",
       s.partition ? "missing" : "found", s.items, s.slave, state, s.aoss, s.rsc_id, s.crash[0] ? ", crash reason: " : "", s.crash);
  stage(2, "DSP survey");
}

// The SC8541 read only (its device id); no register is written here.
void PianoPower::probeCp()
{
  GaugeBus &b = gBuses[0];
  if (!b.sda.page.va || !b.scl.page.va) {note("cp: pack A's pins are not mapped: the SC8541 stays untouched"); return;}
  pianopower::Sc8541 *cp = new pianopower::Sc8541(pianopower::Sc8541::Clock{nullptr, cpNowMs});
  if (!cp) {note("cp: no memory for the driver: the pump stays off"); return;}
  takePin(b.scl); takePin(b.sda); IODelay(20);
  const I2cIo io = {&b, busSda, busScl, busReadSda, busReadScl, busDelay};
  I2cBus bus(io);
  const bool present = cp->probe(bus);
  givePin(b.sda); givePin(b.scl);
  gCpFaults |= cp->takeFaults();
  if (!present) {note("cp: no SC8541 at 0x6a (faults %#x): the pump stays off", gCpFaults); delete cp; return;}
  gCpHook = cp;
  if (!gCpSess) {
    gCpSess = new CpSession;
    if (gCpSess) {
      piano_cp_init(&gCpSess->st);
      gCpSess->plan.sleep_ready = 1;  // nothing held until the session's first step
    } else {
      note("cp: no memory for the pump session: the pump stays off");
    }
  }
  note("cp: SC8541 at 0x6a (id %#x)", PIANO_CP_DEVICE_ID);
}

// Every worker pass: the kick and the guard; a stop on sleep or shutdown. The bus is pack A's, taken here.
void PianoPower::serviceCp(uint64_t now)
{
  if (!gCpHook || gSourcePower.gate.ownsHardware()) return;
  pianopower::Sc8541 &fCp = *gCpHook;
  const bool mustStop = fCp.switching() && (fHandover.active() || fShutdownSeen);
  // A source that sends another list gets a request for 5 V from the firmware, and VBUS falls: the pump stops in the pass that learns
  // of it, not with the next one of its clock.
  const bool offerGone = gCpSess && gCpSess->plan.owns_volt && gCpSess->st.state < PIANO_CPS_STOPPING && offerFolded();
  const bool sessionDue = gCpSess && fPolicyOn && fLink.cfg.strict_contract && !fHandover.acked() &&
                          !(fShutdownSeen && fPolicyEnded) && (now >= gCpSess->nextMs || offerGone);
  if (!mustStop && !fCp.kickDue(now) && !fCp.guardDue(now) && !sessionDue) return;
  if (fHandover.acked() && !mustStop) return;   // the gauges' I2C idle while asleep (docs/power.md 4)
  GaugeBus &b = gBuses[0];
  takePin(b.scl); takePin(b.sda); IODelay(20);
  const I2cIo io = {&b, busSda, busScl, busReadSda, busReadScl, busDelay};
  I2cBus bus(io);
  if (mustStop) {
    fCp.stop(bus, fHandover.active() ? 0x534c4550u /* SLEP */ : 0x444f574eu /* DOWN */);
    note("cp: stopped (%s)", fHandover.active() ? "system sleep" : "shutdown");
  } else {
    const bool guarding = fCp.stopPending();
    fCp.beforeBusTransaction(bus);
    if (guarding && !fCp.stopPending()) fLink.requestDecision();
  }
  if (sessionDue) runCpSession(now, bus);
  givePin(b.sda); givePin(b.scl);
  const uint32_t f = fCp.takeFaults();
  if (gCpSess) gCpSess->faultsCarry |= f;   // the session sees every fault, also those of this pass's own writes
  if (f) {
    const auto &b = fCp.busCount();
    gCpFaults |= f;
    note("cp: faults %#x (lost %u, switching %u), bus: %u transfers repeated, %u failed, last register %#x %s", f, fCp.lost(),
         fCp.switching(), b.repeated, b.failed, b.reg, i2cName(b.result));
  }
}

// MiPPS authenticates an eligible PD attachment at 5 V before the buck or pump raises PD voltage. Null: it may start now; else what
// it waits for, as machdep.piano_power_charge shows it.
const char *PianoPower::mippsWait(uint64_t now) const
{
  if (!gArgs.mipps || !gMippsKeys.count) return "no-key";
  if (!fLink.st.attached || fLink.st.generation != fMca.links) return "no-source";
  if (gMippsGone >= PIANO_MIPPS_MAX_GONE) return "the-charger-resets";
  if (gMippsTriedSeq == gMippsAttachSeq) return "tried";
  // MiPPS is an authentication over PD unstructured VDMs: it needs a live PD session. A fresh UCSI status of a
  // connected PD sink is that evidence; the firmware's 0x2000c alone is a cached classification and can say PD_PPS for
  // a plain 5 V source (2026-12-02 RCA A6): with PD=0 no attempt is started (the exchange can never be answered) and
  // the ordinary non-PD policy handles the source. 0x2100d is no condition (W-525): with
  // an id that is another property's it read 1 under a valid contract.
  if (!(piano_contract_status_fresh(&fContract, now) && fContract.connected && fContract.sink && fContract.pd)) return "ucsi-pd-sink";
  if (!piano_mca_has(&fMca, McaVerify) || fMca.value[McaVerify] != 0) return "verify-process";
  if (fLink.st.hv != PIANO_CHG_HV_OFF || fLink.st.contract_transition) return "voltage-in-force";
  if (!piano_mca_has(&fMca, McaBusVoltage) || fMca.value[McaBusVoltage] < 4000000 || fMca.value[McaBusVoltage] >= 6000000)
    return "bus-not-5v";
  if (!(fLink.in.safety & PIANO_CHG_SAFE_CP_OFF) || (gCpHook && (gCpHook->switching() || gCpHook->stopPending())) ||
      (gCpSess && gCpSess->st.state != PIANO_CPS_IDLE)) return "pump";
  uint32_t maxmv[7] = {};
  const unsigned n = fLink.in.pdos < 7 ? fLink.in.pdos : 7;
  for (unsigned i = 0; i < n; ++i) maxmv[i] = fLink.in.pdo[i][1];
  return piano_mipps_eligible(1, &gMippsKeys, fLink.in.type, maxmv, n, 1, 1, 0, 1) ? nullptr : "pd-list-above-5v";
}

bool PianoPower::mippsEligibleNow(uint64_t now) const
{
  return !mippsWait(now);
}

// The exchange still has its turn on this attach: a PD source at 5 V that lists more, seen live. Ordinary PD waits for it, for at most
// kMippsTurnMs, also in the pass the list arrives in, when the policy's own input is still the decision's before: a list that only
// UCSI gives would otherwise prove ordinary PD first, and a 9 V asked for ends the exchange's chance (W-525).
bool PianoPower::mippsFirstTurn(uint64_t now) const
{
  if (!gArgs.mipps || !gMippsKeys.count || !fLink.st.attached || fLink.st.generation != fMca.links ||
      gMippsGone >= PIANO_MIPPS_MAX_GONE || gMippsTriedSeq == gMippsAttachSeq) return false;
  if (gMippsTurnSeq == gMippsAttachSeq && now - gMippsTurnMs > kMippsTurnMs) return false;
  return piano_contract_status_held(&fContract, now) && fContract.connected && fContract.sink && fContract.pd &&
         ChargeLink::listsAbove5(fMca, fContract) && fLink.st.hv == PIANO_CHG_HV_OFF &&
         !(piano_mca_has(&fMca, McaBusVoltage) && fMca.value[McaBusVoltage] >= 6000000);
}

bool PianoPower::mippsResultCurrent() const
{
  uint32_t ups = 0;
  return fWasUp && fLink.st.attached && fLink.st.generation == fMca.links && gMippsLink == fMca.links &&
         gMippsAttachMs == fLink.st.attach_ms && gMippsTriedSeq == gMippsAttachSeq &&
         piano_qrtr_charger_pd(&ups) == SERVREG_STATE_UP && ups == gMippsUps &&
         gMipps.state == PIANO_MIPPS_DONE && gMipps.cleared && !gMippsActive;
}

bool PianoPower::mippsExchangeCurrent() const
{
  return gMipps.verified && gMipps.error == PIANO_MIPPS_OK && mippsResultCurrent();
}

bool PianoPower::mippsFailedCurrent() const
{
  return !gMipps.verified && gMipps.error != PIANO_MIPPS_OK && mippsResultCurrent() &&
         !piano_mipps_again(gMipps.error, gMippsAttempts, gMippsGone);
}

void PianoPower::serviceMipps(uint64_t now)
{
  if (!gArgs.mipps || !gMippsKeys.count || !fPolicyOn || !fChannel || !fWasUp) return;
  uint32_t ups = 0;
  const bool pdUp = piano_qrtr_charger_pd(&ups) == SERVREG_STATE_UP;
  const bool attached = fLink.st.attached && fLink.st.generation == fMca.links;
  if (attached && (!gMippsWasAttached || (gMippsTriedSeq == gMippsAttachSeq &&
      (gMippsLink != fMca.links || gMippsAttachMs != fLink.st.attach_ms || gMippsUps != ups)))) {
    gMippsAttachSeq++;
    gMippsReenters = 0;
    gMippsAttempts = 0;
    gMippsExhausted = 0;
    if (fCycleDue > now + 500) fCycleDue = now + 500;
  }
  gMippsWasAttached = attached;
  if (attached) gMippsSourceMs = now;
  else if (!gMippsActive && now - gMippsSourceMs >= 5000) gMippsGone = 0;
  if (gMippsTurnSeq != gMippsAttachSeq && mippsFirstTurn(now)) {
    gMippsTurnSeq = gMippsAttachSeq;
    gMippsTurnMs = now;
  }
  // OWNER-0450's re-probe, generalized to the v1.6.5 parity behaviour (xiaomi_mca.c: "Re-enter on the next normal policy pass,
  // never dismantling a working fallback"): while the last attempt on this attach ended cleanly (the 0x21002 = 0 acknowledged),
  // the adapter is still unverified and the source is an unauthenticated PD at <= 5 V with hv/cp off (mippsEligibleNow's own
  // gates), the attempt re-arms after a backoff while piano_mipps_again allows one (2026-12-02 RCA A6: the unbounded loop ran 36+
  // times on a non-Xiaomi adapter). Without a further attempt the source is ordinary PD, whatever the exchange ended with.
  if (!gMippsActive && attached && gMippsTriedSeq == gMippsAttachSeq && !gMipps.verified &&
      !piano_mipps_cleanup_pending(&gMipps) && !portHeld() && !fHandover.active() && !fShutdownSeen) {
    if (!piano_mipps_again(gMipps.error, gMippsAttempts, gMippsGone)) {
      if (!gMippsExhausted) {
        gMippsExhausted = 1;
        note("MiPPS: %u attempts without verification (%u in a row ended with the source gone): no further one on this attach",
             gMippsAttempts, gMippsGone);
      }
    } else if (piano_mipps_rearm(gMippsAttempts, now, gMippsDoneMs)) {
      gMippsTriedSeq = 0;
      gMippsTurnSeq = gMippsAttachSeq;
      gMippsTurnMs = now;
      gMippsReenters++;
      if (gMippsReenters == 1 || gMippsReenters % 12 == 0)
        note("MiPPS: re-entering on the next pass (re-entry %u, attempt %u of %u since attach)", gMippsReenters,
             gMippsAttempts + 1, PIANO_MIPPS_MAX_TRIES_PER_ATTACH);
    }
  }
  // the answer to the request in flight: the firmware's, or the owner's timeout (-60)
  if (gMippsActive) {
    int32_t rc = 0;
    uint8_t data[16] = {};
    uint32_t len = sizeof data;
    if (piano_mca_aux_take(&fMca, &rc, data, &len) == 1) piano_mipps_reply(&gMipps, now, rc, data, len);
  }
  if (!gMippsActive) {
    // never a new attempt while the last one's 0x21002 = 0 is owed
    if (!pdUp || portHeld() || fHandover.active() || fShutdownSeen || piano_mipps_cleanup_pending(&gMipps) || !mippsEligibleNow(now)) return;
    // The 5 V limits first: on 2026-12-13 no policy write reached the firmware during the 28 s exchange (ChargeLink::authMayStart;
    // 3 s at most, and only the start waits: eligibility itself, which the pump session reads, is unchanged).
    if (!fLink.authMayStart(fMca, now)) return;
    uint8_t challenge[16];
    static uint32_t pick = 0;   // a second attempt takes the next key
    read_random(challenge, sizeof challenge);
    if (gMippsAttempts) pick++;
    else read_random(&pick, sizeof pick);
    gMippsTriedSeq = gMippsAttachSeq;
    const int r = piano_mipps_start(&gMipps, &gMippsKeys, pick % gMippsKeys.count, challenge, now);
    if (r) {note("MiPPS: not started (%s): standard PPS requires fresh source proof", piano_mipps_error_name(r)); return;}
    gMipps.settle_ms = gMippsAttempts ? 0 : PIANO_MIPPS_SVID_SETTLE_MS;
    gMippsUps = ups;
    gMippsLink = fMca.links;
    gMippsAttachMs = fLink.st.attach_ms;
    gMippsActive = true;
    gMippsStartMs = now;
    gMippsAttempts++;
    gMippsRuns++;
    piano_mca_allow_mipps(&fMca, &gMippsAux);
    note("MiPPS: authentication started (key %u of %u)", pick % gMippsKeys.count + 1, gMippsKeys.count);
  }
  // again at once while the engine asks for no wait (the ID search: one 256-ID chunk per call), at most 512 calls a pass; a sleep, a
  // shutdown or a detach ends the attempt (the engine still writes its 0x21002 = 0 cleanup)
  const int current = attached && gMippsAttachSeq == gMippsTriedSeq && !fHandover.active() && !fShutdownSeen &&
                      gMippsLink == fMca.links && gMippsAttachMs == fLink.st.attach_ms;
  gMipps.data_host = peripheralPartner(fContract);   // UCSI: the partner is a USB device to us (a monitor, a hub, a dock)
  for (unsigned i = 0; i < 512; ++i) {
    PianoMippsRequest req{};
    piano_mipps_next(&gMipps, now, current, pdUp && ups == gMippsUps, &req);
    if (req.kind == PIANO_MIPPS_REQ_WRITE || req.kind == PIANO_MIPPS_REQ_READ) {
      if (piano_mca_aux_request(&fMca, req.kind == PIANO_MIPPS_REQ_WRITE, req.prop, req.data, req.len) != 0)
        piano_mipps_reply(&gMipps, now, -1, nullptr, 0);
      gMippsWakeMs = now + 10;
      break;
    }
    gMippsWakeMs = req.wait_until_ms;
    if (gMipps.state == PIANO_MIPPS_DONE || !req.wait_until_ms || req.wait_until_ms > now) break;
  }
  if (gMipps.state == PIANO_MIPPS_DONE && !piano_mipps_cleanup_pending(&gMipps)) {
    gMippsActive = false;
    gMippsWakeMs = 0;
    piano_mca_allow_mipps(&fMca, nullptr);
    gMippsResultSeen++; gMippsLastError = uint32_t(gMipps.error); gMippsLastVerified = gMipps.verified;
    gMippsLastAdapter = gMipps.adapter_id; gMippsDoneMs = now;
    if (gMipps.error != PIANO_MIPPS_E_GONE) gMippsGone = 0;
    else if (gMipps.begun && pdUp && ups == gMippsUps && !fHandover.active() && !fShutdownSeen) gMippsGone++;
    if (fCycleDue > now + 500) fCycleDue = now + 500;
    if (!gMipps.verified)
      note("MiPPS: authentication failed at %s (%s; last command %u, UVDM state %u, attempt %u, %u ms)",
           piano_mipps_step_name(gMipps.failed_step), piano_mipps_error_name(gMipps.error), gMipps.last_cmd, gMipps.uvdm_state,
           gMippsAttempts, uint32_t(now - gMippsStartMs));
    if (mippsFailedCurrent()) {
      note("MiPPS: using standard PD/PPS on this attach");
      fLink.requestDecision();
    }
    note("MiPPS: %s (adapter %#x): the pump budget %u mA", gMipps.verified ? "verified" : piano_mipps_error_name(gMipps.error),
         gMipps.adapter_id, gMipps.verified ? PIANO_CP_BUDGET_VERIFIED_MA : PIANO_CP_THIRD_IBUS_MA);
  }
}

// The authentication as one line: whether it ran on this attach, and of the last one that ran (this attach's or an earlier one's, a
// charger that resets makes a new attach) the step it is at or stopped at. What it waits for. vendor: the partner's vendor number as
// last read (0x2717 Xiaomi, 0xff01 DisplayPort, 0 none), host: the partner is a USB device. No adapter ID: a user's feedback holds
// this text.
void PianoPower::mippsText(char *buf, size_t cap, uint64_t now) const
{
  const bool ran = gMippsRuns != 0;
  const bool mine = ran && gMippsLink == fMca.links && gMippsAttachMs == fLink.st.attach_ms && fLink.st.attached;
  const char *const wait = gMippsActive || (mine && gMipps.verified) ? nullptr : mippsWait(now);
  char pdv[12] = "-";
  if (piano_mca_has(&fMca, McaPdVerified)) snprintf(pdv, sizeof pdv, "%d", fMca.value[McaPdVerified]);
  snprintf(buf, cap, "mipps: keys=%u this_attach=%s wait=%s ordinary_pd=%u first_turn=%u runs=%u tries=%u gone=%u "
           "last: step=%s error=%d (%s) cmd=%u uvdm=%u start_ms=%u took_ms=%u version=%#x cleared=%u pd_verified=%s vendor=%#x host=%u",
           gMippsKeys.count, gMippsActive ? "running" : !mine ? "not-run" : gMipps.verified ? "verified" : "failed",
           wait ? wait : "-", buckStandardCurrent(now), mippsFirstTurn(now), gMippsRuns, mine ? gMippsAttempts : 0, gMippsGone,
           piano_mipps_step_name(gMipps.failed_step ? gMipps.failed_step : gMipps.step), int(gMipps.error),
           gMippsActive ? "running" : ran ? piano_mipps_error_name(gMipps.error) : "-", gMipps.last_cmd, gMipps.uvdm_state,
           ran ? uint32_t(gMippsStartMs - gMippsAttachMs) : 0,
           ran ? uint32_t((gMippsActive ? now : gMippsDoneMs) - gMippsStartMs) : 0, gMipps.version, gMipps.cleared, pdv, gMipps.svid, peripheralPartner(fContract));
}

// What the charger gives while the pump runs: its bus voltage times the pump's and the buck's current.
int32_t PianoPower::pumpInputMw() const
{
  const CpSession &S = *gCpSess;
  const int32_t buck = S.sys.buck_ibus_valid && S.sys.buck_ibus_ma > 0 ? S.sys.buck_ibus_ma : 0;
  return int32_t(int64_t(S.drv.adc.vbus_mv) * (S.drv.adc.ibus_ma + buck) / 1000);
}

// The pump line (ChargePumpStatus.h) from the last step's own readings.
void PianoPower::pumpText(char *buf, size_t cap) const
{
  const CpSession &S = *gCpSess;
  PumpStatus v{};
  v.adapter = piano_mca_has(&fMca, McaType) ? piano_mca_type_name(fMca.value[McaType]) : "none";
  v.authenticated = S.drv.mipps_verified != 0;
  v.rung = piano_charge_path_name(piano_charge_path(&fLink.st, &fLink.plan, &fLink.in));
  v.battMa = S.sys.ibat_a_ma + S.sys.ibat_b_ma;
  v.cellMaxMv = S.sys.vbat_max_mv; v.cellMinMv = S.sys.vbat_min_mv;
  v.battWarmDc = S.sys.t_warm_dc; v.connDc = S.sys.t_conn_dc; v.skinDc = S.sys.t_skin_dc;
  v.buckMa = S.sys.buck_ibus_valid ? S.sys.buck_ibus_ma : 0;
  v.chgrState = piano_mca_has(&fMca, McaStatus) ? fMca.value[McaStatus] : -1;
  if (S.turnSeq && S.turnSeq == S.attachSeq) {v.turnGate = piano_cp_gate_name(S.turnGate); v.turnMs = S.turnMs;}
  pumpStatusText(buf, cap, v, S.st, S.plan, S.sys, S.drv);
}

// One step of the pump session (ChargePumpSession.h) with pack A's bus taken: its system side from the policy's last decision, the
// two packs read afresh while the pump may run, the driver's state and ADC, then the plan executed: the driver action, one PPS word
// through the codec, and the hand-back of the source to the buck's barrier.
void PianoPower::runCpSession(uint64_t now, I2cBus &bus)
{
  CpSession &S = *gCpSess;
  pianopower::Sc8541 &cp = *gCpHook;
  PianoCpSys &y = S.sys;
  piano_charge_cp_sys(&fLink.cfg, &fLink.in, &fLink.st, &y);
  y.now_ms = now;
  y.sleep_pending = fHandover.active() || fShutdownSeen;
  y.awake = !y.sleep_pending;
  if (portHeld()) y.safety_stop = 1;
  y.source_loan = portHeld();   // G3: the pump stands down cleanly for the loan (PIANO_CPS_EXIT_LOAN)
  // the session's own requests: an answer clears them (cpAnswered); the codec's timer giving up does after 10 s
  if (S.ppsPending && now >= S.reqMs + 10000) S.ppsPending = false;
  y.volt_pending = y.volt_pending || S.ppsPending;
  y.pps_taken_word = S.ppsTaken;
  // the packs: pack A on this bus, pack B on its own, every 700 ms while the pump may run, every 5 s otherwise
  const bool pumping = S.st.state >= PIANO_CPS_BUCK_HOLD && S.st.state <= PIANO_CPS_STOPPING;
  // The offer is gone: this pass stops the pump, and the slow readings wait for the next one.
  const bool offerGone = S.plan.owns_volt && S.st.state < PIANO_CPS_STOPPING && offerFolded();
  if (fGauges && !offerGone && now >= S.packsMs + (pumping ? 700u : 5000u)) {
    GaugeReading read[2] = {readGauge(bus), gBuses[1].sda.page.va && gBuses[1].scl.page.va ? readBus(gBuses[1]) : GaugeReading()};
    heatPacks(read, now);
    for (unsigned i = 0; i < 2; ++i) {
      if (read[i].ok) S.packOkMs[i] = now;
      // One reading that failed is no end: the last one stands for the 1.5 s a reading is good for anyway.
      if (read[i].ok || !pumping || now > S.packOkMs[i] + 1500) S.packs[i] = read[i];
    }
    S.packsMs = now;
  }
  // the board thermistors and the port, on the same clock: the connector rule, the attachment and the health hold from readings of
  // this pass, not the policy's (up to one 5 s codec cycle old); the ADC period (clamped >= 5 s in
  // PianoThermal) sets the freshness bound (period + 2.5 s while RUNNING and <= 10 s).
  if (!offerGone && now >= S.boardMs + (pumping ? 700u : 1000u)) {
    if (!y.sleep_pending) sampleSafety(now, &bus);
    S.boardOk = boardTemps(S.board, now);
    S.portOk = false;
    if (fSpmi && fCharger.found) {S.port = readPort(gIo, fCharger); S.portOk = S.port.ok;}
    S.boardMs = now;
    heatOthers(S.board, S.boardOk, 0, now);
  }
  const bool packsOk = S.packs[0].ok && S.packs[1].ok && now - S.packsMs <= (pumping ? 1500u : 10000u);
  y.cells_valid = packsOk ? 1 : 0;
  if (packsOk) {
    pianopower::CpMcaObservation::packs(y, S.packs);
    pianopower::CpMcaObservation::heat(y, fHeat);
    // the health hold from the packs' charge of now (the policy's own hold stays in force from piano_charge_cp_sys)
    const int soc = S.packs[0].socPct > S.packs[1].socPct ? S.packs[0].socPct : S.packs[1].socPct;
    y.soc_high_pct = soc;
    if (fLink.cfg.limit && fLink.cfg.stop_pct < 100 && soc >= int(fLink.cfg.stop_pct)) y.health_hold = 1;
    const int a = S.packs[0].fullMah, b = S.packs[1].fullMah;
    y.soc_pct = -1;
    if (a > 0 && a < 65535 && b > 0 && b < 65535 &&
        S.packs[0].socPct >= 0 && S.packs[0].socPct <= 100 && S.packs[1].socPct >= 0 && S.packs[1].socPct <= 100) {
      y.soc_pct = piano_charge_weighted_soc(S.packs[0].socPct, S.packs[1].socPct, a, b);
    }
  }
  {
    const uint32_t boardAge = uint32_t(now - S.boardMs);
    const auto fresh = [&](unsigned i) {
      return pianopower::CpMcaObservation::boardFresh(S.board, S.boardOk, boardAge, i);
    };
    const bool c1 = fresh(PIANO_BOARD_TEMP_CONNECTOR), c2 = fresh(PIANO_BOARD_TEMP_CONNECTOR2);
    const int32_t t1 = S.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] / 100, t2 = S.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR2] / 100;
    y.conn_valid = c1 || c2;
    y.t_conn_dc = c1 && c2 ? (t1 > t2 ? t1 : t2) : c1 ? t1 : t2;
    // detached now (the PMIC's Type-C block reads no source)
    if (S.portOk && !(S.port.attached && S.port.sourceSeen)) y.attached = 0;
  }
  const uint8_t was = S.st.state;
  const bool freshStatus = piano_contract_status_fresh(&fContract, now);
  const bool physicalSink = freshStatus ? fContract.connected && fContract.sink :
                            S.portOk && S.port.attached && S.port.sourceSeen;
  const bool physicalGone = freshStatus ? !fContract.connected || !fContract.sink :
                            S.portOk && !(S.port.attached && S.port.sourceSeen);
  y.physical_sink = physicalSink;
  y.pps_offered = CpMcaObservation::offersPps(fMca, fContract);
  y.service_generation = fMca.links;
  if (!fWasUp || (piano_mca_has(&fMca, McaBusVoltage) && fMca.value[McaBusVoltage] < 4000000) ||
      (piano_contract_status_fresh(&fContract, now) && (!fContract.connected || !fContract.sink))) y.attached = 0;
  if (physicalGone || !fWasUp) S.revokedAuthMs = now;
  if (piano_mca_has(&fMca, McaChargeEnable) && fMca.value[McaChargeEnable] != 1) y.safety_stop = 1;
  // a pack alarm or a wet port, as read; a reading that failed is neither (the Linux port's rule)
  if (fAlerts.active() || (piano_mca_has(&fMca, McaLpd) && fMca.value[McaLpd])) y.safety_stop = 1;
  const bool current = fLink.st.generation == fMca.links && S.mca.current(y, fMca.links, fLink.st.attach_ms);
  bool unavailable = false;
  // A command-completion notification can obscure an existing grant
  // until CCI answers. fill() blocks requests and enable in that gap.
  const bool standard = cpStandardCurrent(now, &unavailable, S.st.mca_authority);
  y.pd_auth_failed = standard && !unavailable;
  y.pd_auth_unavailable = unavailable;
  const bool from9 = fLink.st.ladder == PIANO_CHG_LAD_9V;
  if (was != PIANO_CPS_IDLE || ((fLink.st.hv == PIANO_CHG_HV_OFF || from9) && !fLink.st.contract_transition &&
                                !fLink.st.contract_mode_change))
    S.mca.fill(y, fContract, S.st, cpMcaAuthCurrent() || standard, current, from9);
  if (current && S.mca.cycle != S.buckCycle && S.mca.buckMa >= 0) {
    y.buck_ibus_valid = 1;
    y.buck_ibus_ma = S.mca.buckMa;
  }
  y.buck_readback = current && S.mca.cycle != S.buckCycle && S.mca.iclMa >= 0 &&
                    (S.st.state == PIANO_CPS_CC ? S.mca.iclMa == (int32_t)y.buck_icl_set_ma :
                     S.mca.iclMa <= (int32_t)y.buck_icl_set_ma);
  y.pps_taken_word = 0;
  if (current) S.ppsAck.fill(y, S.mca, S.attachSeq);
  if (was == PIANO_CPS_IDLE) {
    for (unsigned i = 0; i < fMca.queued; ++i) {
      const uint32_t prop = fMca.queue[i].property;
      if (prop == PIANO_MCA_PD_FIXED || prop == PIANO_MCA_PPS || prop == PIANO_MCA_QC_VOLT)
        y.volt_pending = 1;
    }
    if (cp.stopPending()) y.safety_stop = 1;
  }
  cp.pollSwitching(bus);
  if (physicalSink && !S.wasAttached) ++S.attachSeq;
  if (physicalSink || physicalGone) S.wasAttached = physicalSink;
  S.attachMs = fLink.st.attach_ms;
  y.attach_seq = S.attachSeq;
  // a pump given up on an earlier attach gets one new try on this one
  if (cp.lost() && S.renewSeq != S.attachSeq && physicalSink) {
    S.renewSeq = S.attachSeq;
    const bool back = cp.renew(bus);
    S.st.attach_known = 0;   // the session looks at the driver again
    note("cp: the pump lost on an earlier attach %s", back ? "answers again" : "stays off for this attach too");
  }
  // the pump
  S.drv.adc = piano_cp_adc{};
  if (cp.switching() || pumping) cp.readAdc(bus, &S.drv.adc);
  cp.fill(&S.drv);
  if (S.stopAskedMs && S.drv.stop_proven) {
    S.stopProofMs = uint32_t(now - S.stopAskedMs);
    S.stopAskedMs = 0;
  }
  S.drv.faults = S.faultsCarry | cp.takeFaults();
  S.faultsCarry = 0;
  gCpFaults |= S.drv.faults;
  // MiPPS: done/verified/budget from the engine; not eligible (off, no key, not a PD source above 5 V, a start refused) = done,
  // unverified, CN third-party ceiling
  const bool mippsOn = gArgs.mipps && gMippsKeys.count;
  CpMcaObservation::verifyState(y, fMca);
  // an unverified session waits while its proof is missing (ChargePumpSession.c proof_missing): say once per reason what is missing
  if (was >= PIANO_CPS_BUCK_HOLD && was <= PIANO_CPS_CV && !S.st.began_verified && !standard) {
    const char *const why = S.mca.missing(fMca, fContract, now);
    if (why != S.missingShown) note("cp session: the source's proof is missing: %s", why);
    S.missingShown = why;
  }
  y.pd_authenticated = ChargeLink::pdAuthenticated(fMca, mippsExchangeCurrent());
  const bool tried = gMippsTriedSeq == gMippsAttachSeq && gMippsAttachSeq;
  const bool willRun = mippsOn && (gMippsActive || (tried && gMipps.state == PIANO_MIPPS_DONE) || (!tried && mippsFirstTurn(now)));
  piano_mipps_fill_cp_in(&gMipps, willRun ? 1 : 0, &S.drv);
  S.drv.mipps_verified = cpMcaAuthCurrent() && S.mca.current(y, fMca.links, fLink.st.attach_ms);
  // chgalign B2: the 6 A budget needs a fresh PD_VERIFIED re-read completed after this session's start, on top of the
  // send-time auth. A verified start word therefore goes at the standard 5000 mA (the clamp-not-drop gate keeps
  // holding as the floor); the first word above 5 A is a later step, and a re-read gone 0/absent puts the budget back.
  S.drv.post_start_verified = cp_post_start_verified(S.sessionStartMs, S.mca, y, fMca.links, fLink.st.attach_ms);
  S.drv.source_budget_ma = S.drv.mipps_verified && S.drv.post_start_verified ?
                           PIANO_CP_BUDGET_VERIFIED_MA : S.drv.mipps_verified ? PIANO_CP_BUDGET_STANDARD_MA : PIANO_CP_THIRD_IBUS_MA;
  if (S.drv.source_budget_ma != S.budgetMa) {
    if (S.st.active_src == PIANO_CPS_SRC_PPS && S.st.state >= PIANO_CPS_SET_START && S.st.state <= PIANO_CPS_CV)
      note("cp session: pump budget %u -> %u mA (%s)", S.budgetMa, S.drv.source_budget_ma,
           S.drv.source_budget_ma > PIANO_CP_BUDGET_STANDARD_MA ? "post-start PD verified re-read" :
           "the verified re-read is absent or 0");
    S.budgetMa = S.drv.source_budget_ma;
  }
  y.mipps_cleanup_pending = gMippsActive || piano_mipps_cleanup_pending(&gMipps) || cpMcaAuthPending(now);
  // since the authentication, or since a session that failed and may be tried again at once
  uint64_t goesFirstFrom = unavailable ? fLink.st.attach_ms : gMippsDoneMs;
  if (S.st.route.ended_ms > goesFirstFrom && S.st.route.ended_ms <= now) goesFirstFrom = S.st.route.ended_ms;
  // The pump goes before the buck's 9 V (the Ubuntu port's order), from a mapped 5 V contract or the undecodable 5 V object the
  // firmware sits on after MiPPS.
  const bool waited = gCpFirst, proved = S.drv.mipps_verified || standard;
  const int gate = piano_cp_start_gate(&y, &S.drv, &S.st);
  gCpFirst = (S.drv.mipps_verified || (standard && CpMcaObservation::offersPps(fMca, fContract))) && fLink.st.hv == PIANO_CHG_HV_OFF && now >= gMippsDoneMs &&
             piano_cp_goes_first(gate, now - goesFirstFrom);
  // W-556: the pump does not take this 5 V: the buck's decision follows at once, not with the charger's next cycle 1.5 s later. Only on
  // this change, so a decision is not asked for again and again.
  if (was == PIANO_CPS_IDLE && !gCpFirst && (waited || (proved && !S.proved))) {
    fLink.requestDecision();
    if (fLink.st.hv == PIANO_CHG_HV_OFF) {S.turnGate = uint8_t(gate); S.turnSeq = S.attachSeq; S.turnMs = uint32_t(now - goesFirstFrom);}
  }
  S.proved = proved;
  const bool held = S.plan.owns_volt || S.plan.handback || cp.stopPending(), reserved = S.plan.reserve != 0;
  const piano_cp_out before = S.plan.out;
  const bool folded = offerFolded();
  if (folded) y.mca_ready = 0;  // normal contract exit, including off proof
  fHistory.pumpInput(y, S.st, S.drv);
  piano_cp_decide(&y, &S.drv, &S.st, &S.plan);
  fHistory.pumpReason(y, S.st);
  if (S.plan.events & PIANO_CPS_EV_EXIT) {
    if (folded) {
      IOLockLock(gOfferLock);
      gTimes.stopAt = nowMs();
      IOLockUnlock(gOfferLock);
    }
    if ((S.plan.exit_faults & PIANO_CP_FAULT_HW) && S.drv.stat_valid) memcpy(S.trip, S.drv.stat, sizeof S.trip);
  }
  // The watch reads the firmware's list and takes an empty one for an offer withdrawn, so it starts from a list the firmware has (W-525).
  // Beside the source's own list that one is always empty: a withdrawn offer is then UCSI's to report, and the bus's.
  if (!S.plan.owns_volt || S.st.active_service != fMca.links || !fWasUp || y.source_loan || S.mca.own)
    watchOffer(nullptr, 0);
  else if (S.mca.ready && gArgs.write && fMca.policy && fMca.external && fMca.pump && S.st.state == PIANO_CPS_CC && S.plan.out.buck_icl_ma)
    watchOffer(fChannel, S.st.req_word);
  const PianoCpPlan &p = S.plan;
  if (p.events & PIANO_CPS_EV_START) {
    S.powerLogMs = 0;
    S.missingShown = nullptr;
    fLink.cancelQueued(fMca);
    S.sessionStartMs = now;   // chgalign B2: the post-start verified re-read must be newer than this
    S.budgetMa = S.drv.source_budget_ma;
    S.buckCycle = fMca.cycles;
    S.ppsTaken = 0;
    S.ppsAck = {};
    piano_mca_refresh(&fMca);
    if (fCycleDue > now + 500) fCycleDue = now + 500;
  }
  switch (p.out.action) {
  case PIANO_CP_ACT_START:
    if (portHeld()) break;
    if (!(cpMcaAuthCurrent() && ChargeLink::pdAuthenticated(fMca, mippsExchangeCurrent())) &&
        !(cpStandardCurrent(nowMs()) && S.st.req_ma <= PIANO_CP_THIRD_IBUS_MA)) break;
    if (!S.mca.covers(S.st.req_mv, S.st.req_ma)) break;
    if (!cp.start(bus, p.out.busocp_ma)) note("cp session: the driver refused the start (faults %#x)", gCpFaults);
    break;
  case PIANO_CP_ACT_STOP:
    if (!S.stopAskedMs) S.stopAskedMs = now;
    cp.stop(bus, 0x53455353u /* 'SESS' */ ^ p.out.stop_reason);
    break;
  case PIANO_CP_ACT_SET_BUSOCP:
    if (!cp.setBusOcp(bus, p.out.busocp_ma)) S.faultsCarry |= PIANO_CP_FAULT_BUS;
    break;
  default: break;
  }
  fMca.cp_high_current = S.drv.mipps_verified &&
      S.mca.current(y, fMca.links, fLink.st.attach_ms);
  if (p.out.req_valid & PIANO_CP_REQ_PPS) {
    const bool covered = y.mca_ready && !y.mca_blocked && piano_cp_apdo_covers(&y, p.out.pps_mv, p.out.pps_ma);
    if (!covered) {
      gLadderRefusedPps++;
      note("ladder: PPS %u mV %u mA refused: no advertised APDO covers it (refusal %u)", p.out.pps_mv, p.out.pps_ma, gLadderRefusedPps);
    } else if (piano_cp_write_allowed(PIANO_CHG_PPS, p.pps_word, 4) && piano_mca_queue(&fMca, PIANO_MCA_PPS, p.pps_word, 4) == 0) {
      S.ppsPending = true; S.ppsWord = p.pps_word; S.reqMs = now;
      S.ppsAck.queued(fMca.links, S.attachSeq, p.pps_word);
      S.ppsTaken = 0;
    } else {
      note("cp session: PPS %u mV %u mA not queued", p.out.pps_mv, p.out.pps_ma);
    }
  }
  int64_t packUw = 0;
  if (p.owns_volt && S.drv.adc.valid) fInputMean.add(now, pumpInputMw());
  if (packsOk) packUw = int64_t(S.packs[0].voltageMv) * y.ibat_a_ma + int64_t(S.packs[1].voltageMv) * y.ibat_b_ma;
  if (p.handback) {
    if (S.drv.stop_proven && !cp.idleAdc(bus) && !S.drv.lost)
      note("cp session: ADC idle unconfirmed after stop");
    // The buck decides at once: from the heat and the voltage the pump stopped for, not from the policy's own sample of 5 s ago.
    if (packsOk && S.packsMs > fPackMs) {
      for (unsigned i = 0; i < 2; ++i) {
        if (!fPack[i].ok) fPack[i] = S.packs[i];
        fPack[i].tempDeciC = S.packs[i].tempDeciC;
        fPack[i].tempBad = S.packs[i].tempBad;
        fPack[i].voltageMv = S.packs[i].voltageMv;
        fPack[i].currentMa = S.packs[i].currentMa;
      }
      fPackMs = S.packsMs;
    }
    piano_charge_cp_handback(&fLink.st, p.handback_word, now);
    fLink.st.hv_retry_ms = now;
    fLink.st.restart_aicl = 1;
    fLink.requestDecision();
    S.ppsTaken = 0;
  }
  if (reserved != (p.reserve != 0) || held != (p.owns_volt || p.handback || cp.stopPending()) ||
      (p.owns_volt && piano_cp_buck_changed(&before, &p.out)))
    fLink.requestDecision();
  // One line per state change. While the pump carries current: another limit, at most once a minute, and every 5 minutes; the state
  // text has the present values.
  const bool changed = S.st.state != was || (p.events & PIANO_CPS_EV_STUCK);
  if (changed || ((S.st.state == PIANO_CPS_CC || S.st.state == PIANO_CPS_CV) &&
      now - S.powerLogMs >= (S.st.limit != S.limitLogged ? 60000u : 300000u))) {
    char text[kPumpText];
    pumpText(text, sizeof text);
    S.powerLogMs = now;
    S.limitLogged = S.st.limit;
    note("cp session%s: %s -> %s%s%s, faults %#x, battery %d mW: %s", changed ? "" : " (running)", piano_cp_state_name(was),
         piano_cp_state_name(S.st.state), p.events & PIANO_CPS_EV_EXIT ? ", exit " : "",
         p.events & PIANO_CPS_EV_EXIT ? piano_cp_exit_name(p.exit_reason) : "", p.exit_faults, int(packUw / 1000), text);
    if ((p.events & PIANO_CPS_EV_EXIT) && (p.exit_faults & PIANO_CP_FAULT_HW)) {
      const uint8_t *const st = S.drv.stat;
      note("cp session: the pump's registers 0x13: %02x %02x %02x %02x %02x, 0x18: %02x %02x %02x %02x %02x (valid %u), %u blocks read again",
           st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], st[8], st[9], S.drv.stat_valid, cp.blockRereads());
    }
  }
  const bool idle = S.st.state == PIANO_CPS_IDLE || S.st.state == PIANO_CPS_LATCHED;
  if (idle && physicalGone && !p.handback && p.out.action == PIANO_CP_ACT_NONE) cp.disarm(bus);
  S.nextMs = now + (idle && !p.handback ? 1000u : 100u);
}

// The codec answered a write: the session's own PPS word is taken (or refused).
bool PianoPower::cpAnswered(uint64_t now)
{
  if (!gCpSess) return false;
  CpSession &S = *gCpSess;
  if (fMca.last_property == PIANO_MCA_PPS && S.ppsPending && fMca.last_value == S.ppsWord &&
      S.ppsAck.matches(fMca)) {
    S.ppsPending = false;
    if (fMca.last_result == 0 && S.ppsAck.attach == S.attachSeq) {
      S.ppsTaken = S.ppsWord;
      S.ppsAck.acknowledge(fMca, now);
      if (S.plan.owns_volt && S.st.state != PIANO_CPS_STOPPING) fHistory.recordPpsPair(fMca);
      if (fCycleDue > now + 300) fCycleDue = now + 300;
    }
    return true;  // a pump ACK cannot advance the buck's voltage state
  }
  return false;
}

bool PianoPower::cpMcaAuthPending(uint64_t now) const
{
  return gCpSess && (gMipps.verified || (mippsFailedCurrent() && CpMcaObservation::offersPps(fMca, fContract))) &&
         gMipps.cleared && gMippsDoneMs > gCpSess->revokedAuthMs &&
         gMippsLink == fMca.links && gMippsAttachMs == fLink.st.attach_ms && now >= gMippsDoneMs &&
         now - gMippsDoneMs <= CpMcaObservation::kFreshMs && gCpSess->mca.sampledMs <= gMippsDoneMs;
}

bool PianoPower::cpMcaAuthCurrent() const
{
  /* The read the session start (and every charger notification) arms re-walks the codec's list; while that cycle's PD_VERIFIED
   * read is in flight -- or once a single hiccuped read cleared it (piano_mca_refresh -> skip_to_wanted / piano_mca_timeout) --
   * the last completed cycle's attach-scoped observation (verified, sampled after the MiPPS done: the same expression's
   * mca.sampledMs > gMippsDoneMs term) carries the decision. A read that is present always wins, so a genuine 0 (and the
   * revokedAuth path taken on every != 1 answer) still ends the auth at once. 2026-12-01: this one-attach retention is what
   * keeps the send-time verified from flipping false between the session's ask and the filter, the drop that left the pump
   * start-failing with the word never written (chgfast round 2). */
  return gCpSess && mippsExchangeCurrent() &&
         gMippsDoneMs > gCpSess->revokedAuthMs && gCpSess->mca.sampledMs > gMippsDoneMs &&
         gCpSess->mca.verified && (!piano_mca_has(&fMca, McaPdVerified) || fMca.value[McaPdVerified] == 1);
}

// Never reinterpret a stale, detached or still running attempt as a
// skipped exchange. A mapped 9 V source may already be beyond discovery.
bool PianoPower::cpStandardCurrent(uint64_t now, bool *unavailable, bool holding, bool buck) const
{
  if (unavailable) *unavailable = false;
  if (!gCpSess || !fWasUp || !fLink.st.attached || fLink.st.generation != fMca.links || mippsExchangeCurrent()) return false;
  const bool tried = gMippsAttachSeq && gMippsTriedSeq == gMippsAttachSeq;
  const bool skipped = !gArgs.mipps || !gMippsKeys.count || (!tried && !mippsFirstTurn(now));
  if (!skipped && (!mippsFailedCurrent() || gMippsDoneMs <= gCpSess->revokedAuthMs)) return false;
  uint32_t ups = 0;
  if (piano_qrtr_charger_pd(&ups) != SERVREG_STATE_UP || ups != fPdUpsLinked) return false;
  const uint64_t after = skipped ? gCpSess->revokedAuthMs : gMippsDoneMs;
  const bool busy = gMippsActive || piano_mipps_cleanup_pending(&gMipps);
  const bool ok = gCpSess->mca.standardCurrent(fMca, fContract, now, fLink.st.attach_ms, after, fLink.st.attached, busy, holding) ||
                  (buck && gCpSess->mca.ownListCurrent(fMca, fContract, now, fLink.st.attach_ms, after, fLink.st.attached, busy, holding));
  if (unavailable) *unavailable = ok && skipped;
  return ok;
}

// The buck's 9 V without an authentication: none was possible, or this attachment's failed. The snapshot of a 9 V in force counts
// through our own poll's notification, as the contract it stands on does (ChargeLink::fill).
bool PianoPower::buckStandardCurrent(uint64_t now) const
{
  return gCpSess ? cpStandardCurrent(now, nullptr, fLink.st.hv == PIANO_CHG_HV_ASKED || fLink.st.hv == PIANO_CHG_HV_ON, true)
                 : mippsFailedCurrent();
}

void PianoPower::filterCpWrites(uint64_t now)
{
  if (!gCpSess || !gCpHook) return;
  CpSession &S = *gCpSess;
  const bool held = S.plan.owns_volt || gCpHook->stopPending() || S.drv.switching;
  const bool running = S.st.state >= PIANO_CPS_SET_START && S.st.state <= PIANO_CPS_CV &&
                       S.st.active_service == fMca.links && S.st.active_attach == S.attachSeq && S.sys.attached &&
                       S.attachMs == fLink.st.attach_ms && fLink.st.attached;
  const bool busOk = !piano_mca_has(&fMca, McaBusVoltage) || fMca.value[McaBusVoltage] >= 4000000;
  const bool chgEn = piano_mca_has(&fMca, McaChargeEnable) && fMca.value[McaChargeEnable] == 1;
  const bool lpdOk = piano_mca_has(&fMca, McaLpd) && !fMca.value[McaLpd];
  const bool mippsQuiet = !gMippsActive && !piano_mipps_cleanup_pending(&gMipps);
  const bool safe = running && !fLink.cfg.admin_stop && !fLink.cfg.pause &&
                    !S.sys.safety_stop && !fLink.st.hold && !fAlerts.active() && !fHandover.active() && !fShutdownSeen &&
                    busOk && chgEn && lpdOk && mippsQuiet;
  const bool verified = cpMcaAuthCurrent() && S.mca.current(S.sys, fMca.links, fLink.st.attach_ms, now);
  fMca.cp_high_current = verified;
  const bool auth = (verified && ChargeLink::pdAuthenticated(fMca, mippsExchangeCurrent())) ||
                    (cpStandardCurrent(now) && S.sys.verify_idle && S.st.req_ma <= PIANO_CP_THIRD_IBUS_MA);
  const bool mcaSafe = auth && S.st.mca_authority && S.mca.ready && S.mca.covers(S.st.req_mv, S.st.req_ma) &&
                      !fContract.notify_pending && !fContract.connector_event &&
                      piano_contract_status_fresh(&fContract, now) && fContract.connected && fContract.sink && fContract.pd &&
                      S.mca.sinkReady(fMca) &&
                      S.mca.sampledMs && now - S.mca.sampledMs <= CpMcaObservation::kFreshMs;
  bool ppsQueued = false;
  unsigned dst = fMca.sent_write ? 1 : 0;
  for (unsigned i = dst; i < fMca.queued; ++i) {
    const uint32_t prop = fMca.queue[i].property;
    const bool pps = prop == PIANO_MCA_PPS && S.ppsPending && !S.ppsAck.sequence && fMca.queue[i].value == S.ppsWord;
    const bool source = prop == PIANO_MCA_PPS || prop == PIANO_MCA_PD_FIXED ||
                        prop == PIANO_MCA_QC_VOLT;
    if (pps) {
      const CpWordVerdict v = cp_word_gate(fMca.queue[i].value, S.st.req_ma, held, running,
                                           fLink.cfg.admin_stop, fLink.cfg.pause, S.sys.safety_stop, fLink.st.hold,
                                           fAlerts.active(), fHandover.active(), fShutdownSeen, busOk, chgEn, lpdOk,
                                           mippsQuiet, mcaSafe, verified);
      if (!v.send) {
        const uint32_t word = fMca.queue[i].value;
        note("cp filter: dropped PPS word %#x (%u mV %u mA): %s", word,
             (word >> 16) * 20u, (word & 0xffffu) * 50u, v.why);
        continue;
      }
      if (v.clamped) {
        const uint32_t word = fMca.queue[i].value;
        note("cp filter: PPS word %#x (%u mV %u mA) above the CN third-party budget, clamped to %#x (4100 mA)",
             word, (word >> 16) * 20u, (word & 0xffffu) * 50u, v.word);
        fMca.queue[i].value = v.word;
        S.ppsWord = v.word;
        S.st.req_word = v.word;
        S.st.req_ma = (v.word & 0xffffu) * 50u;
        S.ppsAck.word = v.word;
      }
    }
    if (S.plan.owns_volt && (prop == PIANO_MCA_ICL || prop == PIANO_MCA_FCC)) {
      const uint32_t limit = prop == PIANO_MCA_ICL ? S.plan.out.buck_icl_ma : S.plan.out.buck_fcc_ma;
      const uint32_t safeLimit = safe || limit <= 500 ? limit : 500u;
      if (fMca.queue[i].value > safeLimit) {
        fLink.st.pending &= uint8_t(~(1u << piano_charge_write_slot(prop)));
        fLink.requestDecision();
        continue;
      }
    }
    if (held && source && !pps) {
      fLink.st.pending &= uint8_t(~(1u << PIANO_CHG_S_VOLT));
      fLink.requestDecision();
      continue;
    }
    ppsQueued |= pps;
    fMca.queue[dst++] = fMca.queue[i];
  }
  fMca.queued = uint8_t(dst);
  if (!ppsQueued && (!fMca.sent_write || !S.ppsAck.sequence || S.ppsAck.sequence != fMca.seq)) S.ppsPending = false;
}

void PianoPower::probeGauges()
{
  if (!gArgs.gauge) {
    note("gauges: off (piano-power-gauge=0)");
    return;
  }
  for (GaugeBus &b : gBuses) {
    if (!mapPin(b.sda) || !mapPin(b.scl)) {
      note("gauge %s: TLMM pins %u/%u do not map", b.name, b.sda.gpio, b.scl.gpio);
      continue;
    }
    note("gauge %s (%s, SDA gpio%u, SCL gpio%u): pins cfg %#x/%#x, lines %u/%u before the read", b.name, b.where, b.sda.gpio,
         b.scl.gpio, rd32(b.sda.page.va), rd32(b.scl.page.va), rd32(b.sda.page.va + 4) & 1, rd32(b.scl.page.va + 4) & 1);
    fGauges = true;
  }
  sampleGauges();
  for (unsigned i = 0; i < 2; ++i) {
    const GaugeReading &g = fPack[i];
    if (g.ok)
      note("gauge %s: bq27z561 answers: %d mV, %d mA, %d %%, %d/%d mAh, %d.%d C, status %#x, %d cycles", gBuses[i].name, g.voltageMv,
           g.currentMa, g.socPct, g.remainingMah, g.fullMah, g.tempDeciC / 10, (g.tempDeciC < 0 ? -g.tempDeciC : g.tempDeciC) % 10,
           g.status, g.cycles);
    else
      note("gauge %s: no reading (%s at command %#x)", gBuses[i].name, i2cName(g.error), g.failedCommand);
  }
  stage(3, "gauges");
}

void PianoPower::sampleGauges(bool readTimes)
{
  if (!fGauges) return;
  for (unsigned i = 0; i < 2; ++i)
    fPack[i] = gBuses[i].sda.page.va && gBuses[i].scl.page.va ? readBus(gBuses[i], readTimes) : GaugeReading();
  fPackMs = nowMs();
  heatPacks(fPack, fPackMs);
  fPackContinuousMs = sessionTimeMs();
  clock_sec_t sec = 0;
  clock_usec_t usec = 0;
  clock_get_calendar_microtime(&sec, &usec);
  gPackCalendarSec = sec > 1600000000 ? uint32_t(sec) : 0;   // before 2020: the calendar is not up yet
  fBattery = combinePacks(fPack, 2);
  pianopower::publishBatteryHidSample(this, fBattery);
  givePacks();
}

// Every reading of the packs goes through BatteryHeat.h: afterwards a pack's temperature is the one it counts with, for all who read it.
void PianoPower::heatPacks(GaugeReading *packs, uint64_t now)
{
  for (unsigned i = 0; i < 2; ++i) fHeat.gauge(i, packs[i].ok, packs[i].tempWord, packs[i].currentMa, now);
  fHeat.decide(now);
  for (unsigned i = 0; i < 2; ++i) {
    packs[i].tempBad = !fHeat.valid;
    packs[i].tempDeciC = fHeat.valid ? fHeat.pack[i] : 0;
  }
  unsigned source = 0;
  pianopower::HeatWhy why;
  while (fHeat.news(source, why)) {
    const int last = fHeat.at[source].last, shown = last == pianopower::kHeatNone ? 0 : last;
    if (why == pianopower::HeatWhy::counts) note("battery temperature: the %s sensor counts again", pianopower::heatSourceName(source));
    else note("battery temperature: the %s sensor is left out (%s, last %s%d.%d C); %s", pianopower::heatSourceName(source),
              pianopower::heatWhyName(why), shown < 0 ? "-" : "", (shown < 0 ? -shown : shown) / 10, (shown < 0 ? -shown : shown) % 10,
              fHeat.packs ? "the packs still have one" : fHeat.valid ? "the board's guards alone" : "none is left: 5 V only");
  }
  if (!fDesignNoted && packs[0].designMah > 0 && packs[1].designMah > 0) {
    fDesignNoted = true;
    for (unsigned i = 0; i < 2; ++i)
      if (!pianopower::heatPackKnown(packs[i].designMah))
        note("gauge %u: a pack this driver does not know (design capacity %d mAh): used by its standard registers", i, packs[i].designMah);
  }
}

// The two that are not the packs': the board's thermistor at the time of its own conversion, the firmware's with each whole cycle.
void PianoPower::heatOthers(const piano_board_temps &board, bool ok, uint32_t boardAge, uint64_t now)
{
  const unsigned i = PIANO_BOARD_TEMP_BATTERY;
  const bool fresh = pianopower::CpMcaObservation::boardFresh(board, ok, boardAge, i);
  const int current = fPack[0].currentMa + fPack[1].currentMa;
  const unsigned load = pianopower::heatLoad(current / 2);
  const uint64_t age = fresh ? uint64_t(boardAge) + board.age_ms[i] : 0;
  fHeat.feed(pianopower::kHeatBoard, fresh, fresh ? board.milli_c[i] / 100 : 0, load, now > age ? now - age : now);
  if (fHeatCycle != fMca.cycles) {
    fHeatCycle = fMca.cycles;
    const bool has = piano_mca_has(&fMca, McaTbat) != 0;
    fHeat.feed(pianopower::kHeatFirmware, has, has ? fMca.value[McaTbat] * 10 : 0, load, now);
  }
  fHeat.decide(now);
}

// The charger codec's battery values the gauges own (GaugeOwner.h), from the last sample.
void PianoPower::givePacks()
{
  piano_mca_battery_temperature(&fMca, fBattery.ok && !fBattery.tempBad, fBattery.tempDeciC / 10);
  piano_mca_owned_value(&fMca, McaPackVoltage, fBattery.ok, fBattery.voltageMv);
  piano_mca_owned_value(&fMca, McaPackCurrent, fBattery.ok && fBattery.packs == 2, fBattery.currentMa);
}

void PianoPower::mcaLine(char *line, size_t size)
{
  const PianoMca &m = fMca;
#define HAS(f) piano_mca_has(&m, f)
  snprintf(line, size,
           "mca: bus %d mV %d mA, type %s, input limit %d mA (set %u), charge current set %u mA, tbat %d C, charge enable %d, "
           "status %#x, pack %d/%d, %u cycles, %u writes ok, %u failed, %u timeouts, %u port acks%s",
           HAS(McaBusVoltage) ? m.value[McaBusVoltage] / 1000 : -1, HAS(McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : -1,
           HAS(McaType) ? piano_mca_type_name(m.value[McaType]) : "?", HAS(McaIcl) ? m.value[McaIcl] : -1, m.icl_set, m.fcc_set,
           HAS(McaTbat) ? m.value[McaTbat] : -99, HAS(McaChargeEnable) ? m.value[McaChargeEnable] : -1,
           HAS(McaStatus) ? m.value[McaStatus] : -1, HAS(McaPackVoltage) ? m.value[McaPackVoltage] : -1,
           HAS(McaPackCurrent) ? m.value[McaPackCurrent] : -1, m.cycles, m.writes_ok, m.writes_failed, m.timeouts, m.pan_acks,
           m.hv == McaHvOn ? ", 9 V" : m.hv == McaHvBlocked ? ", 9 V blocked" : "");
#undef HAS
}

// The input path as the firmware reports it, logged after every cycle of the first minute (and then with each report): the three
// properties that can hold the input off whatever the limit says, the decoded charger status, and whether the DSP has sent any
// USB-C port notification at all. Read only: nothing here writes.
// The port as the firmware sees it, the board configuration read back, the charger domain and the gauges (docs/ubuntu-history/
// device.md §3.1): a DSP that believes it sources, or is stuck in an adapter authentication, explains a live bus with no input.
void PianoPower::diagPortLine(char *line, size_t size, bool board)
{
  const PianoMca &m = fMca;
#define HAS(f) piano_mca_has(&m, f)
#define VAL(f) (HAS(f) ? m.value[f] : -1)
  uint32_t ups = 0;
  const uint32_t pd = piano_qrtr_charger_pd(&ups);
  const int termRaw = VAL(McaTermVolt);
  static const char *const kPan[] = {"not answered yet", "answered", "NO ANSWER"};
  static const char *const kUcsi[] = {"off", "due", "asked", "answered", "NO ANSWER"};
  const char *ucsi = kUcsi[m.ucsi < 5 ? m.ucsi : 0];
  if (fPolicyOn) {
    const uint64_t now = nowMs();
    ucsi = !gArgs.ucsi ? "observer disabled" : fContract.quarantined ? "observer quarantined" :
           piano_contract_held(&fContract, now) ? "observer PD valid" :
           piano_contract_status_held(&fContract, now) ? "observer non-PD valid" : "observer querying/unknown";
  }
  if (!board) {
    snprintf(line, size,
             "diag port: verify (0x21002) %d, PD state (0x2100d) %d, data role (0x2100c) %d, OTG boost (0x200d) %d, gate (0x200e) %d, "
             "plug-in (0x21020) %d, Type-C mode (0x21015) %d, CC toggle (0x21021) %d, sink/source (0x21022) %d, online (0x20001) %d",
             VAL(McaVerify), VAL(McaPdState), VAL(McaDataRole), VAL(McaOtgBoost), VAL(McaOtgGate), VAL(McaOtgPlugin),
             VAL(McaTypecMode), VAL(McaCcToggle), VAL(McaSnkSrc), VAL(McaUsbType));
  } else {
    snprintf(line, size,
             "diag board: CP (0x201c) %d, CID (0x201b) %#x, OTG (0x201a) %d, sent %#x%s; float (0x2007) %d = %d mV; port enable %s; "
             "UCSI %s; charger_pd %s (generation %u); battery (gauges) %d mA",
             VAL(McaCpState), (uint32_t)VAL(McaCidCfg), VAL(McaOtgCfg), m.board_done, m.board_allowed ? "" : " (off)", termRaw,
             HAS(McaTermVolt) ? (termRaw + 3600) / 2 : -1, kPan[m.pan_enabled < 3 ? m.pan_enabled : 0], ucsi,
             servreg_state_name(pd), ups, fBattery.ok ? fBattery.currentMa : 0);
  }
#undef VAL
#undef HAS
}

void PianoPower::diagLine(char *line, size_t size)
{
  const PianoMca &m = fMca;
#define HAS(f) piano_mca_has(&m, f)
  snprintf(line, size,
           "diag: input suspend (0x2019) %s, AICL enable (0x2012) %s, AICL status (0x2029) %s%#x, charger status (0x2001) %#x (%s), "
           "bus current (0x20004) %d mA, input limit (0x2008) %d mA; port notifications %u received, %u acked, enable %s; "
           "%u reads, %u errors, %u timeouts, %u ignored, %u notifications",
           HAS(McaInputSuspend) ? (m.value[McaInputSuspend] ? "1 (SUSPENDED)" : "0 (not suspended)") : "not readable",
           HAS(McaAiclEnable) ? (m.value[McaAiclEnable] ? "1" : "0") : "not readable",
           HAS(McaAiclStatus) ? "" : "not readable ", HAS(McaAiclStatus) ? (uint32_t)m.value[McaAiclStatus] : 0u,
           HAS(McaStatus) ? (uint32_t)m.value[McaStatus] : 0u,
           HAS(McaStatus) ? piano_mca_status_name(m.value[McaStatus]) : "not readable",
           HAS(McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : -1, HAS(McaIcl) ? m.value[McaIcl] : -1,
           m.pan_notifies, m.pan_acks, m.pan_enable ? "due" : "sent", m.answers, m.errors, m.timeouts, m.ignored, m.notifications);
#undef HAS
}

// piano-power-ps=1: the battery for macOS (PianoBattery.cpp), from this cycle's gauge and port readings; one line per cycle.
// The adapter shown to macOS is the firmware's own contract when it has answered (level 2), the Rp current otherwise.
void PianoPower::publishBattery(uint64_t t, const PortState *port)
{
  PackReading published = fBattery;
  const uint32_t cycle = fPsPublishCycles;
  if (fBattery.ok) ++fPsPublishCycles;
  if (gArgs.psInject && fBattery.ok && cycle < gArgs.psInject) {
    if (cycle == 0) {
      // The 12 % incident: a first-cycle FullChargeCapacity read of ~68 Ah made 8.2 Ah look like 12 %.
      published.fullMah = 68220;
      published.socPct = int((long(published.remainingMah) * 100 + published.fullMah / 2) / published.fullMah);
      note("[%llus] ps-inject: cycle %u garbage FullChargeCapacity %d mAh -> %d %% before the plausibility guard", t, cycle + 1,
           published.fullMah, published.socPct);
    } else {
      // A second first-window failure: a zero remaining-capacity sample must not become a low-battery publication.
      published.remainingMah = 0;
      published.socPct = 0;
      note("[%llus] ps-inject: cycle %u zero remaining capacity -> 0 %% before the plausibility guard", t, cycle + 1);
    }
  }
  const uint64_t now = nowMs();
  AdapterReal real;
  const AdapterKind kind = fPolicyOn ? sourceKind(fLink.in, piano_charge_path(&fLink.st, &fLink.plan, &fLink.in)) :
                                       AdapterKind::None;
  // the held snapshot (ChargeContract.h): the adapter published stays the validated contract's while a notification's CCI read
  // is in flight; it went "Rp" and "PD contract" in turn four times per status poll (2026-12-13, charge round 3)
  if (fPolicyOn && piano_contract_held(&fContract, now)) {
    real.ok = real.pd = true;
    real.mv = int32_t(fContract.mv);
    real.ma = int32_t(fContract.ma);
  } else if (fPolicyOn && fLink.st.hv_qc && fLink.st.hv == PIANO_CHG_HV_ON && fLink.st.icl_set) {
    real.ok = true;   // cfg.qc at 9 V: the source's 9 V at the input limit in force (QC has no contract to show)
    real.mv = 9000;
    real.ma = int32_t(fLink.st.icl_set);
  } else if (const uint32_t ma = sourceMa(fLink.in, kind)) {
    real.ok = true;   // no contract: what the port advertises or its class gives, at 5 V
    real.mv = 5000;
    real.ma = int32_t(ma);
  }
  const bool ownBusNow = fPolicyOn && gArgs.ownBus && ownBus(&fContract, port, now);
  if (ownBusNow) real = {};
  PortState sourcing;
  sourcing.ok = true;   // a known port with no external source, even when the PMIC read failed
  BatteryValues v = mapBattery(fPack, 2, published, ownBusNow ? &sourcing : port,
                               gArgs.psFloor, &real, gPackCalendarSec, gArgs.psGuard);
  v.sampleMs = now;
  setProperty("LastRefreshUptimeMS", now, 64);
  // A disconnect that must not be debounced (AcDebounce.h): the UCSI PPM status, fresh, reports the partner gone; or our own bus.
  const int acGone = ownBusNow ? PIANO_AC_GONE_OWN_BUS :
                     piano_contract_status_fresh(&fContract, now) && !fContract.connected ? PIANO_AC_GONE_UCSI : PIANO_AC_GONE_NONE;
  if (fPolicyOn) {
    const PianoChargeState &s = fLink.st;
    v.healthEnabled = fLink.cfg.limit != 0; v.healthStop = fLink.cfg.stop_pct; v.healthResume = fLink.cfg.resume_pct;
    v.healthHold = s.hold; v.healthReason = fLink.plan.why_off; v.healthRevision = fConfigRevision;
    // Independent power evidence keeps AC connected while charge is stopped, even if this round's Type-C observer did not
    // answer. busPower follows the firmware's USB online flag exactly like Ubuntu does (xiaomi_mca.c:104 MCA_PROP_USB_ONLINE
    // 0x20001, :4812-4813 POWER_SUPPLY_PROP_ONLINE answered from it, :3356 the == 1 test; the battmgr twin qcom_battmgr.c:150
    // USB_ONLINE, :3262-3263 publishing the cached flag, :3837 caching it): the bus-voltage read (0x20002 >= 4 V) is not the
    // gate anymore -- after a plug-out the firmware keeps answering it with its cached last PD read (the chg-stuck finding,
    // 20261201-chg-stuck: 4971 mV held forever with the packs discharging), while the online flag is what Ubuntu trusts.
    // The USBIN rt plugin bit is only a cross-check: the one hardware view that flips on a detach (measured edge +0x10 11>04).
    const bool ucsiPower = piano_contract_status_held(&fContract, now) &&
                           fContract.connected && fContract.sink;
    const bool fwUsbOnline = piano_mca_usb_online(&fMca);
    const bool usbInPlugged = cxUsbInPlugged(fCxLast);
    const bool busPower = fwUsbOnline;
    if (fwUsbOnline == usbInPlugged) {
      fUsbInDisagree = false;   // they agree again: silent
    } else if (fCxHave && fwUsbOnline && !usbInPlugged && !fUsbInDisagree) {   // the flag kept AC on while the hardware says unplugged
      uint8_t rt = 0;   // fCxHave: before the first snapshot there is no cross-check to disagree with
      fCxLast.reg(kCxUsbin, kBlockRt, &rt);
      note("[%llus] ps: the firmware may be holding its attach state after a detach (chg-stuck): online (0x20001) %d "
           "while USBIN real-time byte %#x has the plug-in bit clear", t, fMca.value[McaUsbType], unsigned(rt));
      fUsbInDisagree = true;
    }
    if (!ownBusNow && (ucsiPower || busPower)) v.external = v.chargeCapable = true;
    if (piano_contract_status_held(&fContract, now) || piano_mca_has(&fMca, McaUsbType)) v.externalKnown = true;
    debounceExternal(v, published, acGone, t);
    const bool enableKnown = piano_mca_has(&fMca, McaChargeEnable);
    const bool enable = enableKnown && fMca.value[McaChargeEnable] == 1;
    v.healthApplied = enableKnown && !s.pending && !fMca.queued && enable == (fLink.plan.charge != 0);
    v.healthPending = !v.healthApplied;
    const bool pump = gCpSess && gCpSess->st.state >= PIANO_CPS_OPENING && gCpSess->st.state <= PIANO_CPS_CV;
    const bool adc = pump && gCpSess->plan.owns_volt && gCpSess->drv.adc.valid;
    const int path = piano_charge_path(&s, &fLink.plan, &fLink.in);
    ChargeView view{path, s.hv == PIANO_CHG_HV_ON ? s.hv_ma : 0, pump};
    if (adc) {
      view.pumpMv = gCpSess->drv.adc.vbus_mv;
      view.pumpMa = gCpSess->drv.adc.ibus_ma;
      if (gCpSess->sys.buck_ibus_valid) view.buckMa = gCpSess->sys.buck_ibus_ma;
      view.apdoMv = gCpSess->sys.apdo_max_mv;
      view.apdoMa = gCpSess->sys.apdo_ma;
    }
    mapChargeTelemetry(v, fContract, fMca, view);
    // The policy's own classification (the dock's type and a validated contract included) feeds reland-stats's p.adapterKind: its
    // family code and Description in PianoBattery.cpp follow without a second table.
    if (v.adapter && kind != AdapterKind::None) v.power.adapterKind = kind;
    snprintf(v.pathName, sizeof v.pathName, "%s", pump ? "PPS pump" : piano_charge_path_name(path));
    mapChargerHolds(v, s, fLink.plan);
    // The buck enable does not describe charge through the pump. Keep a limit hold
    // visible while the disable is in flight and the gauge still shows positive current.
    v.charging = gChargingShown.step(v.external && !v.full && !v.holdSoc && (enable || adc),
                                     fBattery.charging && fBattery.currentMa >= pianopower::kChargingShownMa,
                                     !v.acHeld && (!fCxHave || usbInPlugged), v.percent, v.sampleMs);
    if (!v.charging) v.timeToFull = v.timeRemaining = kTimeUnknown;
  } else {
    debounceExternal(v, published, acGone, t);
  }
  v.shown = gGaugeOwner.step(v.known, published.packs, fPackContinuousMs, sessionTimeMs());
  if (gArgs.psFields) mapGaugeBatteryFields(v, fPack);
  v.packHealth = gArgs.psHealth;
  v.rootAcSync = gArgs.psAcSync;
  const bool shown = pianoBatteryUpdate(this, v);
  // The system and the shutdown watch must agree on a draining USB port.
  critStep(v.known ? &v : nullptr);
  v.external = batteryReserve().external;
  v.timeRemaining = batteryReserve().remaining;
  char text[512];
  if (v.shown != GaugeShown::complete) {
    if (v.shown != gGaugeShown) fLog.ps.seen = false;
    char what[96];
    if (v.implausible) snprintf(what, sizeof what, "implausible pack reading (%d/%d mAh)", published.remainingMah, published.fullMah);
    else strlcpy(what, gaugeShownName(v.shown), sizeof what);
    snprintf(text, sizeof text, "[%llus] ps: gauges: %s: the power source is %s", t, what, !shown ? "not published yet" :
             v.shown == GaugeShown::held ? "marked, the last sample's values left" : "marked, the unknown values taken out");
    if (v.shown != gGaugeShown || v.implausible) note("%s", text);
  }
  gGaugeShown = v.shown;
  auto line = [&](bool console, const char *fmt, auto... args) {
    snprintf(text, sizeof text, fmt, args...);
    if (console) note("%s", text);
  };
  if (v.shown == GaugeShown::complete || v.shown == GaugeShown::partial)
    fLog.battery(v, t, pianolog::piano_log_verbose() || !gChargeLogLock, line);
  if (gChargeLogLock) {
    IOLockLock(gChargeLogLock);
    strlcpy(gPsText, text, sizeof gPsText);
    IOLockUnlock(gChargeLogLock);
  }
}

// piano-power-ps-acdebounce (AcDebounce.h): this publication's external power through the debounce. An attach and an explicit
// disconnect pass at once; a drop of the online flag alone keeps ExternalConnected at 1 (not charging, no time to empty) until it
// is confirmed, the main loop observing again PIANO_AC_STEP_MS later (fAcRecheckDue).
void PianoPower::debounceExternal(BatteryValues &v, const PackReading &published, int gone, uint64_t t)
{
  if (!gArgs.psAcDebounce || !v.externalKnown) return;
  const bool raw = v.external;
  const uint8_t before = fAcDebounce.confirms;
  const PianoAcStep s = piano_ac_debounce_step(&fAcDebounce, nowMs(), raw, gone);
  fAcRecheckDue = s.recheck_ms;
  if (s.published && !raw) {
    v.external = v.chargeCapable = v.acHeld = true;
    v.charging = false;
    v.full = v.known && (published.full || published.socPct >= 100);
    if (v.clamped) {
      v.percent = unsigned(published.socPct > 100 ? 100 : published.socPct < 0 ? 0 : published.socPct);
      v.clamped = false;
    }
    v.timeToEmpty = v.timeRemaining = kTimeUnknown;
  }
  switch (s.what) {
  case PIANO_AC_ATTACH:
    note("[%llus] ps: external power 0 -> 1 (published at once)", t);
    plugAtSleepEntry("published external power");   // the first edge of a plug: the policy's own waits for the relinked codec
    break;
  case PIANO_AC_DROP_EXPLICIT:
    note("[%llus] ps: external power 1 -> 0 at once (%s)", t, gone == PIANO_AC_GONE_OWN_BUS ? "our own bus" : "UCSI: partner disconnected");
    break;
  case PIANO_AC_HOLDING:
    if (s.confirms != before)
      note("[%llus] ps: no source seen (online flag, no UCSI disconnect): external power held at 1, %u/%u, observed again in %u ms",
           t, s.confirms, PIANO_AC_CONFIRMS, PIANO_AC_STEP_MS);
    break;
  case PIANO_AC_DROP_CONFIRMED:
    note("[%llus] ps: external power 1 -> 0 (no source in %u observations >= %u ms apart; %u confirmed so far)", t, PIANO_AC_CONFIRMS,
         PIANO_AC_MIN_STEP_MS, fAcDebounce.confirmed);
    break;
  case PIANO_AC_ABSORBED:
    note("[%llus] ps: a source again before the drop was confirmed: a renegotiation blip absorbed (%u so far)", t, fAcDebounce.absorbed);
    break;
  default: break;
  }
}

// The critical battery watch (CriticalBattery.h), once per battery publication (both publishers; the watch counts a cycle once).
// Uses the raw charge (no display floor) and the lower pack's voltage; external power as macOS is told it.
void PianoPower::critStep(const BatteryValues *v)
{
  using namespace pianopower;
  const int mode = __atomic_load_n(&gCritMode, __ATOMIC_ACQUIRE);
  CritReading r;
  // Count distinct gauge samples. The elapsed time includes suspend, even
  // though charging deadlines and reserve settling use awake time.
  r.nowMs = fPackContinuousMs;
  r.known = v && v->known && !v->implausible && fBattery.ok;
  r.external = v && batteryReserve().external;
  if (r.known) {
    r.pct = unsigned(fBattery.socPct < 0 ? 0 : fBattery.socPct > 100 ? 100 : fBattery.socPct);
    for (unsigned i = 0; i < 2; ++i)
      if (fPack[i].ok && fPack[i].voltageMv > 0 && (!r.mv || unsigned(fPack[i].voltageMv) < r.mv)) r.mv = unsigned(fPack[i].voltageMv);
  }
  if (gArgs.critTest) {   // RAM tests only: a simulated reading over the real one
    const int sp = __atomic_load_n(&gCritSimPct, __ATOMIC_ACQUIRE), sm = __atomic_load_n(&gCritSimMv, __ATOMIC_ACQUIRE);
    const bool sb = __atomic_load_n(&gCritSimBattery, __ATOMIC_ACQUIRE) == 1;
    if (r.known && sp >= 0) r.pct = unsigned(sp);
    if (r.known && sm >= 0) r.mv = unsigned(sm);
    if (sb) r.external = false;
    const bool sim = r.known && (sp >= 0 || sm >= 0 || sb);
    if (sim != gCritSimSeen) {
      gCritSimSeen = sim;
      note("crit: %s", sim ? "SIMULATED reading in force (piano-power-crit-test=1, machdep.piano_power_crit_sim_*)" : "simulation off");
    }
  }
  CritLimits l;
  l.pct = uint32_t(__atomic_load_n(&gCritPct, __ATOMIC_ACQUIRE));
  l.mv = uint32_t(__atomic_load_n(&gCritMv, __ATOMIC_ACQUIRE));
  const char *why = "";
  const CritPhase before = gCrit.phase();
  const CritAction a = gCrit.step(l, mode >= 1, r, &why);
  gCritLastKnown = r.known;
  gCritLastExternal = r.external;
  gCritLastPct = r.pct;
  gCritLastMv = r.mv;
  gCritLastWhy = why;
  // The battery check while asleep: the kernel's BATTERY kind (k27 0088), on battery only; told when it changes.
  const BatteryEmergency emergency(r.known ? v : nullptr, mode, gCrit.phase(), critAsleepPeriod(gArgs.critPeriod, r.pct, l));
  if (!emergency.request) emergency.notify();
  const uint32_t period = emergency.period;
  if (r.known && !(period == 0 && gCritPeriodSent == ~0u)) {   // (off from boot: the kernel is never asked)
    if (period != gCritPeriodSent) {
      IOPMrootDomain *root = getPMRootDomain();
      const IOReturn rr = root ? static_cast<IOService *>(root)->callPlatformFunction("piano-sleep-sched", false, reinterpret_cast<void *>(uintptr_t(5)),
                                                            reinterpret_cast<void *>(uintptr_t(period)), nullptr, nullptr)
                               : kIOReturnNotReady;
      // Said when it goes on, off or wrong; on battery it follows the charge, a line for each percent says nothing.
      if (gCritPeriodSent == ~0u || !period != !gCritPeriodSent || rr != gCritSchedAnswer)
        note("crit: battery check while asleep: %s%u s: %s (%#x)", period ? "every " : "off, was ",
           period ? period : (gCritPeriodSent == ~0u ? 0u : gCritPeriodSent),
           rr == kIOReturnSuccess ? (period ? "armed in the kernel's table" : "cleared")
           : rr == kIOReturnUnsupported ? "the kernel has no scheduled wakes (piano-sleep-sched=1, k27 0088): asleep the battery is "
                                          "not looked at"
           : "refused", unsigned(rr));
      gCritSchedAnswer = rr;
      // A publication can precede the root domain (as for AC sync). Deliver
      // the outstanding dark-wake hold when it first becomes available.
      if (root && !gCritSchedTold && gCrit.holding() && a != CritAction::hold) critHold(true);
      gCritSchedTold = root != nullptr;
      if (root) gCritPeriodSent = period;
    }
  }
  switch (a) {
    case CritAction::hold: critHold(true); break;
    case CritAction::release: critHold(false); break;
    case CritAction::cancel: {
      critHold(false);
      IOPMrootDomain *root = getPMRootDomain();
      const IOReturn rr = root ? static_cast<IOService *>(root)->callPlatformFunction("piano-critical-shutdown", false, nullptr, nullptr, nullptr, nullptr)
                               : kIOReturnNotReady;
      note("crit: %s: kernel cancel %#x", why, unsigned(rr));
      break;
    }
    case CritAction::shutdown: {
      snprintf(gCritWhy, sizeof gCritWhy, "critical battery: %u %%, lower pack %u mV, on battery below %u %% / %u mV for %llu s%s", r.pct,
               r.mv, l.pct, l.mv, (unsigned long long)(gCrit.belowMs(r.nowMs) / 1000), gCritSimSeen ? " (SIMULATED)" : "");
      if (mode >= 2) {
        IOPMrootDomain *root = getPMRootDomain();
        const IOReturn rr = root ? static_cast<IOService *>(root)->callPlatformFunction("piano-critical-shutdown", false, const_cast<char *>("PianoPower"),
                                                              gCritWhy, reinterpret_cast<void *>(uintptr_t(gArgs.critGrace)), nullptr)
                                 : kIOReturnNotReady;
        note("crit: %s: orderly shutdown asked (%#x%s)", gCritWhy, unsigned(rr),
             rr == kIOReturnUnsupported ? ": this kernel has no \"piano-critical-shutdown\" (k27 0088)" : "");
      } else {
        note("crit: %s: WOULD ask for the orderly shutdown (machdep.piano_power_crit=1)", gCritWhy);
      }
      break;
    }
    case CritAction::none: break;
  }
  if (emergency.request && period && gCritPeriodSent == period && gCritSchedAnswer == kIOReturnSuccess)
    emergency.notify();
  const CritPhase after = gCrit.phase();
  if (a != CritAction::none || (after == CritPhase::below && r.nowMs - gCritLastLogMs >= 25000) || before != after) {
    gCritLastLogMs = r.nowMs;
    note("crit: %u %%, %u mV, %s: %s (%s; readings %u, below %llu s)", r.pct, r.mv, r.external ? "external power" : "battery", why,
         critActionName(a), gCrit.readings(), (unsigned long long)(gCrit.belowMs(r.nowMs) / 1000));
  }
}

// The critical battery hold: a CPU assertion, so a dark wake (the battery check) does not sleep again before the watch decides.
void PianoPower::critHold(bool on)
{
  if (on == gCritHoldOn) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root) return;
  if (!gCritHoldId) {
    if (!on) return;
    gCritHoldId = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOff, this,
                                          "com.unixnu.driver.PianoPower.critical-battery");
    if (!gCritHoldId) {
      note("crit: the hold assertion could not be created: a dark wake may sleep again before the watch decides");
      return;
    }
  }
  root->setPMAssertionLevel(gCritHoldId, on ? kIOPMDriverAssertionLevelOn : kIOPMDriverAssertionLevelOff);
  gCritHoldOn = on;
}

// The system stays up while a charge is supervised, the cover closed or the power key pressed: a CPU assertion makes IOPMrootDomain
// stop at a dark wake (checkSystemCanSleep, kPMCPUAssertion). The charging hold (setHold) only keeps idle sleep off, for any charger.
static IOPMDriverAssertionID gAwakeId;
static bool gAwakeOn;
static void keepAwake(IOService *owner, bool on)
{
  if (on == gAwakeOn) return;
  IOPMrootDomain *root = IOService::getPMRootDomain();
  if (!root) return;
  if (!gAwakeId) {
    gAwakeId = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOff, owner,
                                       "com.unixnu.driver.PianoPower.charging");
    if (!gAwakeId) {
      note("policy: the charging assertion could not be created: a closed cover ends the supervised charge");
      return;
    }
  }
  root->setPMAssertionLevel(gAwakeId, on ? kIOPMDriverAssertionLevelOn : kIOPMDriverAssertionLevelOff);
  gAwakeOn = on;
}

void PianoPower::reportComplex(uint64_t t)
{
  const uint64_t now = nowMs();
  const CxSnapshot s = fCx.read(gIo, true, now);
  CxTransition x;
  if (fCxHave && cxDiff(fCxLast, s, x.diff, sizeof x.diff))
    reportNote("[%llus] chgr: changed since [%llus]: %s", t, fCxLast.ms > fStartMs ? (fCxLast.ms - fStartMs) / 1000 : 0, x.diff);
  const bool moved = fWatch.see(s, &x);
  fCxLast = s;
  fCxHave = true;
  if (moved) watchLine(x);
  fixPoll(now);
  publishCharger();
}

void PianoPower::report()
{
  const uint64_t t = (nowMs() - fStartMs) / 1000;
  char line[520];   // one line buffer for every section: the report's frame stays small
  gReportShown = gArgs.periodGiven || t < 300 || pianolog::piano_log_verbose() || nowMs() - gReportShownMs >= 600000;
  if (gReportShown) gReportShownMs = nowMs();
  sampleGauges(gArgs.psFields);
  fGaugeCadence.sampled(nowMs());   // the 5 s cadence counts from the report's own sample too
  if (fGauges) {
    const PackReading &b = fBattery;
    if (b.ok)
      reportNote("[%llus] battery: %d mV, %d mA (%s), %d %% (%d/%d mAh), %d.%d C, %u of 2 packs | A %d mV %d mA %d %% st %#x | B %d mV %d mA "
           "%d %% st %#x",
           t, b.voltageMv, b.currentMa, b.charging ? "charging" : b.discharging ? "discharging" : "idle", b.socPct, b.remainingMah,
           b.fullMah, b.tempDeciC / 10, (b.tempDeciC < 0 ? -b.tempDeciC : b.tempDeciC) % 10, b.packs, fPack[0].voltageMv,
           fPack[0].currentMa, fPack[0].socPct, fPack[0].status, fPack[1].voltageMv, fPack[1].currentMa, fPack[1].socPct,
           fPack[1].status);
    else
      reportNote("[%llus] battery: no usable gauge sample (A: %s at %#x, B: %s at %#x)", t, i2cName(fPack[0].error),
           fPack[0].failedCommand, i2cName(fPack[1].error), fPack[1].failedCommand);
    if (gArgs.psFields) {
      const GaugeReading &a = fPack[0], &packB = fPack[1];
      reportNote("[%llus] ps-fields: A ok=%u cycles=%d full/design=%d/%d status=%#x tte/ttf=%u/%u | "
           "B ok=%u cycles=%d full/design=%d/%d status=%#x tte/ttf=%u/%u", t,
           unsigned(a.ok), a.cycles, a.fullMah, a.designMah, unsigned(a.status), unsigned(a.timeToEmpty), unsigned(a.timeToFull),
           unsigned(packB.ok), packB.cycles, packB.fullMah, packB.designMah, unsigned(packB.status), unsigned(packB.timeToEmpty), unsigned(packB.timeToFull));
    }
  }
  // The RTC from the first report after IOBSD is published: the kernel's calendar (k27 0060, IOKitInitializeTime) reads the same
  // observer channels earlier in bsd_init, and IOKitBSDInit publishes IOBSD after it, so the two never share a channel.
  const IOService *resources = IOService::getResourceService();
  if (fArbiter.v7 && (fRtcProbed || (resources && resources->getProperty(kIOBSDKey)))) {
    readRtcLine(line, sizeof line);
    reportNote("[%llus] %s", t, line);
    if (!fRtcProbed)
      note("rtc: RTC_RW APID %d (owner EE %u) type %#x subtype %#x EN_CTL %#x; SDAM APID %d (owner EE %u), offset cell %s %u (%#x)",
           fRtc.rtc.apid, fRtc.rtc.owner, fRtc.type, fRtc.subtype, fRtc.enCtl, fRtc.sdam.apid, fRtc.sdam.owner,
           fRtc.sdamOk ? "reads" : "does not read:", fRtc.sdamOffset, fRtc.sdamOffset);
    fRtcProbed = true;
    keepRtcCell(t);
  }
  PortState p;
  const bool havePort = fSpmi && fCharger.found;
  if (havePort) {
    p = readPort(gIo, fCharger);
    if (p.ok)
      reportNote("[%llus] usb: %s%s, Rp bits %#x (%u mA), mode %#x | typec %02x %02x %02x %02x %02x %02x rt %#x | usbin %02x %02x "
           "%02x %02x %02x %02x %02x %02x rt %#x | dcdc %02x %02x %02x %02x %02x %02x %02x %02x rt %#x | chgr %02x %02x %02x %02x %02x "
           "%02x %02x %02x",
           t, !p.attached ? "nothing attached" : p.sourceSeen ? "a source is attached (charger present)" : p.sinkSeen ? "a device is attached (we source)" : "attached",
           p.attached ? (p.cc == 2 ? " on CC2" : " on CC1") : "", p.rpBits, rpMilliamps(p.rpBits), p.mode, p.typec[0], p.typec[1],
           p.typec[2], p.typec[3], p.typec[4], p.typec[5], p.typecRt, p.usbin[0], p.usbin[1], p.usbin[2], p.usbin[3], p.usbin[4],
           p.usbin[5], p.usbin[6], p.usbin[7], p.usbinRt, p.dcdc[0], p.dcdc[1], p.dcdc[2], p.dcdc[3], p.dcdc[4], p.dcdc[5], p.dcdc[6],
           p.dcdc[7], p.dcdcRt, p.charger[0], p.charger[1], p.charger[2], p.charger[3], p.charger[4], p.charger[5], p.charger[6],
           p.charger[7]);
    else
      reportNote("[%llus] usb: Type-C status not readable", t);
  }
  if (fSpmi) {   // the SPMI lock every kext shares (PianoSpmi.h): this kext's transactions and waits, and every kext's
    pianospmi::format(line, sizeof line);
    reportNote("[%llus] %s", t, line);
  }
  if (fWdog.located) {
    WdogWrite clear, pet;
    fWdog.check(gIo, gWriter, nowMs(), &clear, &pet);
    wdogWriteLine("again", clear);
    wdogWriteLine("first", pet);
    wdogLine(line, sizeof line, t);
    reportNote("%s", line);
    chgenStep(t, havePort && p.ok ? &p : nullptr, fChgenWhy, sizeof fChgenWhy);
  }
  if (fCx.located) reportComplex(t);
  if (gArgs.ps) publishBattery(t, havePort && p.ok ? &p : nullptr);
  if (gArgs.level >= 2) {
    PianoAdspStatus s;
    piano_adsp_status(&s);
    if (fWdog.located && !fWdog.dspOwns && s.slave >= 0 && (s.slave & 2)) {
      fWdog.dspOwns = true;
      note("wdog: the DSP runs: its firmware owns the charger's configuration from here (no clear of ours); the pets go on");
    }
    uint32_t open = 0, delivered = 0, refused = 0;
    piano_qrtr_port_counters(&open, &delivered, &refused);
    PianoAdspHealth h;
    piano_adsp_health(&h);
    reportNote("[%llus] adsp: stage %d (%s)%s, slave-kernel %d, %u fatal, %u doorbells, GLINK %u in %u out, channels %#x%s, qrtr %u (%u "
         "asked, %u answered, %u services), link generation %u, quiet %#x, client ports %u (%u delivered, %u refused)%s%s",
         t, s.stage, piano_adsp_stage_name(s.stage), s.stage < 0 ? " FAILED" : "", s.slave, s.fatal, s.doorbells, s.glink_in, s.glink_out,
         s.channels_up, s.broken ? " BROKEN" : "", s.qrtr_stage, s.qrtr_requests, s.qrtr_answers, s.qrtr_services, h.link_generation,
         h.quiet, open, delivered, refused, s.text[0] ? ", " : "", s.text);
    mcaLine(line, sizeof line);
    reportNote("[%llus] %s", t, line);
    diagLine(line, sizeof line);
    reportNote("[%llus] %s", t, line);
    diagPortLine(line, sizeof line, false);
    reportNote("[%llus] %s", t, line);
    diagPortLine(line, sizeof line, true);
    reportNote("[%llus] %s", t, line);
    if (fPolicyOn) {
      policyLine(line, sizeof line);
      reportNote("[%llus] %s", t, line);
      inputLine(line, sizeof line);
      reportNote("[%llus] %s", t, line);
    }
    chargingLine(line, sizeof line);
    reportNote("[%llus] %s", t, line);
  } else {
    PianoAdspSurvey s;
    if (!piano_adsp_survey(&s)) reportNote("[%llus] adsp: slave-kernel %d (not started at level 1)", t, s.slave);
    chargingLine(line, sizeof line);
    reportNote("[%llus] %s", t, line);
  }
}

// ---------------------------------------------------------------------------------------- level 2: the charger properties
void PianoPower::channelState(void *context, int up)
{
  PianoPower *self = static_cast<PianoPower *>(context);
  __atomic_store_n(&self->fLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
  if (!up) watchOffer(nullptr, 0);
  if (!up) piano_usbc_arbiter_revoke();   // the connector plan: transport loss ends every function's epoch
  if (!up) {
    IOSimpleLockLock(self->fRingLock);
    ++self->fPanEpoch;
    self->fLinkLost = true;
    self->fRingCount = 0;
    IOSimpleLockUnlock(self->fRingLock);
  }
  __atomic_store_n(&self->fLinkChanged, 1u, __ATOMIC_RELEASE);
  thread_wakeup((event_t)self);
}

void PianoPower::channelReceive(void *context, const uint8_t *data, uint32_t length)
{
  PianoPower *self = static_cast<PianoPower *>(context);
  IOLockLock(gOfferLock);
  const bool asked = gOffer.pending != 0, before = gOffer.folded, paused = gOffer.paused;
  const bool consumed = piano_mca_watch_receive(&gOffer, data, length);
  const bool folded = gOffer.folded;
  if (consumed && asked && !gOffer.pending) {
    const uint64_t now = nowMs();
    if (!before) {
      gTimes.offerMs = uint32_t(now - gTimes.offerAt);
      if (gTimes.offerMs > gTimes.offerMaxMs) gTimes.offerMaxMs = gTimes.offerMs;
    }
    if (folded && !before) {
      ++gTimes.folds;
      gTimes.foldedAt = now;
      gTimes.zeroAt = gTimes.ackAt = gTimes.readAt = gTimes.stopAt = 0;
    }
    if (gOffer.paused && !paused) gTimes.ackAt = now;
  }
  // The firmware says so itself: this thread sends the watch's next read before it waits again (piano_power_offer_poll).
  if (!consumed && piano_mca_watch_notified(&gOffer, data, length)) {
    ++gTimes.notices;
    gTimes.noticeAt = nowMs();
  }
  IOLockUnlock(gOfferLock);
  if (consumed) {
    if (folded) thread_wakeup((event_t)self);
    return;
  }
  IOSimpleLockLock(self->fRingLock);
  if (self->fRingCount < kRing && length <= PIANO_ADSP_MAX_MESSAGE) {
    auto &slot = self->fRing->entries[(self->fRingHead + self->fRingCount) % kRing];
    slot.receivedMs = nowMs();
    slot.panEpoch = self->fPanEpoch;
    memcpy(slot.data, data, length);
    slot.length = length;
    self->fRingCount++;
  } else {
    self->fDropped++;
    self->fPanLost = true;
  }
  IOSimpleLockUnlock(self->fRingLock);
  thread_wakeup((event_t)self);
}

void PianoPower::startCharger()
{
  piano_port_route_init([](void *context) { thread_wakeup((event_t)context); }, this);
  piano_mca_init(&fMca, gArgs.write ? 1 : 0, gArgs.hv != 0);
  if (fGauges) piano_mca_own(&fMca, kGaugeOwnedMca);
  if (fPolicyOn && gArgs.write) pianopen::penPowerStart(fMca, this);
  piano_mca_allow_unsuspend(&fMca, gArgs.unsuspend != 0);
  piano_mca_allow_board(&fMca, gArgs.board != 0);
  fMca.source_reads = gArgs.reverseVbus;
  if (gArgs.sourceLease)
    note("source lease: the USB host permit follows the firmware's VBUS (plug-in, source, 4.75-5.5 V, <= 1500 mA, dry, connector "
         "< 60 C); SC8541 reverse gate %s [PianoFwSourceV1]", gArgs.reverseVbus ? "on (piano-power-reverse-vbus=1)" : "off");
  piano_contract_init(&fContract);
  piano_contract_allow_firmware_pdos(&fContract, fPolicyOn && gArgs.ucsi && gArgs.pdoMca);
  gPdoCanonAllowed = fPolicyOn && gArgs.ucsi && gArgs.pdoMca;
  __atomic_store_n(&gPdoCanon, gPdoCanonAllowed && gArgs.pdoCanon ? 1 : 0, __ATOMIC_RELEASE);
  piano_contract_allow_canon(&fContract, __atomic_load_n(&gPdoCanon, __ATOMIC_ACQUIRE));
  if (gPdoCanonAllowed && !gPdoCanonRegistered) {
    gPdoCanonOid.oid_parent = &sysctl__machdep_children;
    gPdoCanonOid.oid_number = OID_AUTO;
    gPdoCanonOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    gPdoCanonOid.oid_arg1 = nullptr;
    gPdoCanonOid.oid_name = "piano_power_pdo_canon";
    gPdoCanonOid.oid_handler = pdoCanonSysctl;
    gPdoCanonOid.oid_fmt = "I";
    gPdoCanonOid.oid_descr = "PianoPower: read an out-of-order firmware source list by its fixed objects (root; 1 = on, next offer)";
    gPdoCanonOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gPdoCanonOid);
    gPdoCanonRegistered = true;
  }
  gPauseAllowed = fPolicyOn && gArgs.pauseArmed != 0;
  __atomic_store_n(&gPause, 0, __ATOMIC_RELEASE);
  if (gPauseAllowed && !gPauseRegistered) {
    gPauseOid.oid_parent = &sysctl__machdep_children;
    gPauseOid.oid_number = OID_AUTO;
    gPauseOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    gPauseOid.oid_arg1 = nullptr;
    gPauseOid.oid_name = "piano_power_pause";
    gPauseOid.oid_handler = pauseSysctl;
    gPauseOid.oid_fmt = "I";
    gPauseOid.oid_descr = "PianoPower: the charge pause - charging off, the charger powering the system at its contract (root; 1 = paused)";
    gPauseOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gPauseOid);
    gPauseRegistered = true;
  }
  // wake-on-plug (owner UX 2026-12-01): the live gate starts at the boot argument (default on); the OID joins the charger's
  // live switches here (level 2, where both attach edges exist).
  __atomic_store_n(&gWakeOnPlug, gArgs.wakeOnPlug ? 1 : 0, __ATOMIC_RELEASE);
  if (!gWakeOnPlugRegistered) {
    gWakeOnPlugOid.oid_parent = &sysctl__machdep_children;
    gWakeOnPlugOid.oid_number = OID_AUTO;
    gWakeOnPlugOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    gWakeOnPlugOid.oid_arg1 = nullptr;
    gWakeOnPlugOid.oid_name = "piano_power_wake_on_plug";
    gWakeOnPlugOid.oid_handler = wakeOnPlugSysctl;
    gWakeOnPlugOid.oid_fmt = "I";
    gWakeOnPlugOid.oid_descr = "PianoPower: plugging external power with the display dark wakes the display (root; 1 = on)";
    gWakeOnPlugOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gWakeOnPlugOid);
    gWakeOnPlugRegistered = true;
  }
  piano_mca_clamp_pdos(&fMca, fPolicyOn && gArgs.ucsi && gArgs.pdoMca);
  piano_mca_allow_ucsi(&fMca, gArgs.ucsi != 0 && !fPolicyOn);
  if (fGauges) givePacks();
  if (fPolicyOn) {
    LinkOptions o;
    o.strictContract = true;
    o.sourceMax = true;
    o.writes = gArgs.write != 0;
    o.hv = gArgs.hv;
    o.qc3 = gArgs.b4pd != 0;
    o.rp = gArgs.rp != 0;
    o.ramp = gArgs.ramp != 0;
    o.rpMax = gArgs.rpMax;
    o.health = gArgs.health != 0;
    o.stopPct = gArgs.healthStop;
    o.resumePct = gArgs.healthResume;
    o.kick = gArgs.kick != 0;
    o.hvOrder = gArgs.hvOrder != 0;
    o.hvCaps = gArgs.hvCaps != 0;
    o.qc = gArgs.qc != 0;
    o.fvHot = gArgs.fvHot != 0;
    o.stockTable = gArgs.stockTable != 0;
    o.hvParity = gArgs.hvParity != 0;
    o.awake = gArgs.awake != 0;
    o.pump = gCpSess && gCpHook;
    o.mippsRequired = gArgs.mipps;
    o.ownBus = gArgs.ownBus != 0;
    fLink.configure(fMca, o);
    fChls.limit = fLink.cfg.limit ? fLink.cfg.stop_pct : 0;
    shipLimitSet(fLink.cfg.limit != 0, fLink.cfg.stop_pct, false);
    if (fLink.healthRefused)
      note("policy: piano-power-health-stop=%u / -resume=%u refused (stop 50..100, resume 40..stop - 1): battery health stays off",
           gArgs.healthStop, gArgs.healthResume);
  }
  static const PianoAdspClient client = {&PianoPower::channelState, &PianoPower::channelReceive};
  fChannel = piano_adsp_channel("PMIC_RTR_ADSP_APPS", 1024, 4, 0, &client, this);
  if (!fChannel) {
    stage(-4, "no PMIC_RTR_ADSP_APPS channel slot");
    return;
  }
  note("level 2: starting the DSP after piano-power-delay (default 30 s); once it runs, its firmware limits the input to 100 mA until "
       "the input limit write takes (watch for 'mca: write input limit ... ok')");
  piano_adsp_start();
  fReadyWarnDue = nowMs() + 180000 + uint64_t(bootArg("piano-power-delay", 0)) * 1000;   // 3 minutes after the bring-up began
  stage(4, "DSP start requested, PMIC_RTR_ADSP_APPS registered");
}

// One line per charger notification (owner 0x800a, type 2): its ID and first data word, as Linux logs "MCA notification %u data
// %#x". Answers whether the firmware sends notification 10 (OTG CP config) on an OTG attach (docs/drivers/usb-host.md, the 12-06 gap audit). IDs 3 (boost
// changed), 4 (LPD) and 10 are always logged; the rest the first 256 of the boot.
void PianoPower::logMcaNotification(const uint8_t *data, uint32_t length)
{
  uint32_t id = 0, value = 0;
  if (!piano_mca_notify_fields(data, length, &id, &value)) return;
  if (id == PIANO_MCA_NOTIFY_WARM) gSourceWarm = value;
  const bool otg = id == 3 || id == 4 || id == 10;
  if (!otg && fNotifyLogged >= 256) return;
  if (!otg && ++fNotifyLogged == 256) note("mca: notification log cap reached: further non-OTG notifications are not logged");
  note("mca: notification id %u data %#x (%u bytes, %u so far)%s", id, value, length, fMca.notifications,
       id == 10 ? (value ? ": OTG CP config ON" : ": OTG CP config OFF") : id == 4 ? ": LPD" : id == 3 ? ": OTG boost changed" : "");
}

void PianoPower::logMcaEvents()
{
  const uint32_t e = piano_mca_take_events(&fMca);
  const PianoMca &m = fMca;
  // charge/mipps2: a changed list is logged again (a verified MiPPS adapter's vendor objects appear after the exchange), at most
  // 16 times a boot (globals: the instance is at its size cap)
  if (fPdosLine && piano_mca_has(&m, McaPdos) && gPdosLines < 16) {
    uint32_t h = 2166136261u ^ uint32_t(m.value[McaPdos]);
    for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) h = (h ^ m.pdo[i][k]) * 16777619u;
    if (h != gPdosLineHash) fPdosLine = false;
  }
  if (!e && fPdosLine) return;
  if (e & McaEvAttach)
    note("mca: a source is attached: %d mV, type %s", m.value[McaBusVoltage] / 1000,
         piano_mca_has(&m, McaType) ? piano_mca_type_name(m.value[McaType]) : "?");
  if (e & McaEvAttach) fPdosLine = false;   // a new source: its PDO list is logged once it has been read
  // The PD source's offers, logged once per charger generation (0x21011, read only): what a 9 V request (piano-power-hv) has to pick
  if (!fPdosLine && piano_mca_has(&m, McaPdos) && m.pdos) {
    char line[160];
    unsigned at = 0;
    for (unsigned i = 0; i < m.pdos && i < 7; ++i) {
      const int n = !m.pdo[i][0] ? snprintf(line + at, sizeof line - at, "%s#%u empty", i ? ", " : "", i + 1) :
                    snprintf(line + at, sizeof line - at, "%s#%u %u.%u-%u V %u mA", i ? ", " : "", i + 1, m.pdo[i][0] / 1000,
                             (m.pdo[i][0] % 1000) / 100, m.pdo[i][1] / 1000, m.pdo[i][2]);
      if (n <= 0 || unsigned(n) >= sizeof line - at) break;
      at += unsigned(n);
    }
    note("mca: the source's PDOs (%u, unusable slots %#x): %s", m.pdos, (uint32_t(m.value[McaPdos]) >> 8) & 0x7fu, line);
    fPdosLine = true;
    uint32_t h = 2166136261u ^ uint32_t(m.value[McaPdos]);
    for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) h = (h ^ m.pdo[i][k]) * 16777619u;
    gPdosLineHash = h;
    gPdosLines++;
  }
  if (!e) return;
  if (e & McaEvDetach) note("mca: the source is gone: input limit and charge current back to the firmware's own values");
  if (e & McaEvHvAsked) note("mca: asking the PD source for its fixed 9 V PDO");
  if (e & McaEvHvOn) note("mca: the bus is at %d mV: 9 V on", m.value[McaBusVoltage] / 1000);
  if (e & McaEvHvBlocked) note("mca: 9 V not reached or lost: 5 V until the source is detached");
  if (e & McaEvRefused) note("mca: a write outside the allowed set was refused (%u so far)", m.refused);
  if (e & McaEvPanEnabled) note("mca: unsequenced 0x800c answer during enable");
  if (e & McaEvPanSilent) note("mca: no answer from owner 0x800c to the port enable in 1 s: asking again every second");
  if (e & McaEvUcsiSilent) note("ucsi: no answer from owner 0x800b in 5 s");
  if (e & McaEvIds) {
    char text[sizeof gMcaIdsText];
    mcaIdsText(text, sizeof text, m);
    if (gMcaIdsLink != m.links || strcmp(text, gMcaIdsText)) note("mca: USB-C properties: %s", text);   // once a link, and a change
    gMcaIdsLink = m.links;
    if (gChargeLogLock) IOLockLock(gChargeLogLock);
    strlcpy(gMcaIdsText, text, sizeof gMcaIdsText);
    if (gChargeLogLock) IOLockUnlock(gChargeLogLock);
  }
  if (e & McaEvNoList)
    note("mca: a PD source and no list with the firmware in %u cycles: only UCSI can give it", unsigned(PIANO_MCA_NO_LIST));
  if (e & McaEvBoardDone) note("mca: board configuration taken (CP state, OTG configuration, CID): the policy follows");
  if (e & McaEvBoardGaveUp) note("mca: board configuration not taken after 5 cycles (sent %#x): the policy goes on without it", m.board_done);
  if (e & McaEvWrite) {
    const char *what = m.last_property == PIANO_MCA_ICL ? "input limit" : m.last_property == PIANO_MCA_FCC ? "charge current"
                       : m.last_property == PIANO_MCA_CHARGE_ENABLE ? "charge enable" : m.last_property == PIANO_MCA_PD_FIXED ? "PD fixed request"
                       : m.last_property == PIANO_MCA_INPUT_SUSPEND ? "input suspend" : m.last_property == PIANO_MCA_CP_STATE ? "CP state"
                       : m.last_property == PIANO_MCA_OTG_CFG ? "OTG configuration" : m.last_property == PIANO_MCA_CID_CFG ? "CID configuration"
                       : "property";
    note("mca: write %s (%#x) = %u: %s (%d)", what, m.last_property, m.last_value,
         m.last_result == 0 ? "ok" : m.last_result == -60 ? "no answer" : "refused by the firmware", m.last_result);
  }
}

// Offer the read as soon as the firmware supplies a list in SNK_Ready. Recheck at
// cycle end for withdrawals and for a UCSI attach that arrived after the PDO read.
void PianoPower::offerFirmwarePdos(bool cycleComplete)
{
  const PianoMca &m = fMca;
  const bool ready = piano_mca_has(&m, McaPdos) && piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 2 && m.pdos;
  const uint32_t rejects = fContract.offer_rejects, withdrawals = fContract.offer_withdrawals;
  const int canon = __atomic_load_n(&gPdoCanon, __ATOMIC_ACQUIRE);
  if (canon != fContract.pdo_canon) {   // machdep.piano_power_pdo_canon changed: from this offer on (an offer taken by it goes when off)
    piano_contract_allow_canon(&fContract, canon);
    note("policy: firmware list canonical reading %s (machdep.piano_power_pdo_canon)", canon ? "on" : "off");
  }
  piano_contract_sample_pdos(&fContract, m.pdo, m.pdos, ready, cycleComplete);
  const uint8_t n = fContract.offer_n;
  if ((n == fPdoOfferLoggedN && rejects == fContract.offer_rejects && withdrawals == fContract.offer_withdrawals) ||
      fPdoOfferLogs >= 24) return;
  fPdoOfferLogs++;
  fPdoOfferLoggedN = n;
  char line[200];
  unsigned at = 0;
  line[0] = 0;
  for (unsigned i = 0; i < n && i < 7; ++i) {
    const int k = snprintf(line + at, sizeof line - at, "%s%u-%u mV %u mA", i ? ", " : "", unsigned(fContract.offer_pdo[i][0]),
                           unsigned(fContract.offer_pdo[i][1]), unsigned(fContract.offer_pdo[i][2]));
    if (k <= 0 || unsigned(k) >= sizeof line - at) break;
    at += unsigned(k);
  }
  note("ucsi: firmware source list offered (%u objects%s): %s; %u rejected, %u withdrawn [PianoPdoFirmwareV1]", n,
       ready ? "" : ", not SNK_Ready", n ? line : "none", fContract.offer_rejects, fContract.offer_withdrawals);
}

void PianoPower::logFirmwareContract()
{
  const PianoChargeContract &c = fContract;
  if (fPdoContractLogs >= 32) return;
  // one line per change of validity or RDO (a renegotiation, a new source)
  const uint32_t rdo = c.valid ? pianopower::rdoKind(c) : 0;
  if (rdo == fPdoContractLoggedRdo && c.valid == fPdoContractLoggedValid) return;
  fPdoContractLoggedRdo = rdo;
  fPdoContractLoggedValid = c.valid;
  fPdoContractLogs++;
  if (!c.valid) {
    note("ucsi: no PD contract (connected %u, sink %u, PD %u, RDO %#x, %u source objects, error %d, generation %u)", c.connected,
         c.sink, c.pd, c.rdo, c.pdos, int(c.last_error), c.generation);
    return;
  }
  note("ucsi: PD contract from the %s source list: object %u, %s %u mV %u mA (source %u mA), RDO %#x, generation %u",
       c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE ? "firmware's" : "UCSI", c.object,
       c.protocol == PIANO_CONTRACT_PPS ? "PPS" : "fixed", c.mv, c.ma, c.source_ma, c.rdo, c.generation);
}

// The charger's own request, one at a time. It may end early at any of its gates: the port's acknowledgements are pumpMca's, and go
// out whatever is decided here.
void PianoPower::pumpCharger(uint64_t now)
{
  uint8_t out[PIANO_MCA_REQUEST_BYTES];
  const uint64_t sendNow = nowMs();
  if (gArgs.reverseVbus && fMca.links != gSourcePower.link && gSourcePower.gate.ownsHardware()) return;
  if (fPolicyOn && piano_charge_pps_expired(&fLink.st, sendNow)) {
    fLink.requestDecision();
    stepPolicy(sendNow);
  }
  if (fPolicyOn && fLink.queuedSinkRaise(fMca)) {
    PortState port;
    if (fSpmi && fCharger.found) port = readPort(gIo, fCharger);
    if (fLink.checkOwnBus(fMca, &fContract, &port, sendNow)) stepPolicy(sendNow);
  }
  if (portHeld()) fLink.cancelQueued(fMca);
  if (!(gCpSess && gCpSess->plan.owns_volt) && fLink.checkPdAuth(fMca, mippsExchangeCurrent(), buckStandardCurrent(sendNow))) stepPolicy(sendNow);
  filterCpWrites(sendNow);
  const uint32_t n = piano_mca_next(&fMca, out);
  if (!n) return;
  IOLockLock(gOfferLock);
  const bool revoked = gOffer.folded && fMca.sent_write &&
      (fMca.sent_property == PIANO_MCA_PPS ||
       (fMca.sent_property == PIANO_MCA_ICL && fMca.queue[0].value));
  const int err = revoked ? 0 : piano_adsp_send(fChannel, out, n);
  IOLockUnlock(gOfferLock);
  if (revoked) {
    const int slot = piano_charge_slot(fMca.sent_property, fMca.queue[0].value);
    if (slot >= 0) fLink.st.pending &= uint8_t(~(1u << slot));
    piano_mca_unsent(&fMca, true);
    fLink.requestDecision();
    return;
  }
  if (err) {
    // Nothing left, so nothing is awaited: the same request again shortly, a write through every gate above.
    if (!fSendRefusals++ || fSendRefusals % 64 == 0) note("mca: send queue full (%u in a row)", fSendRefusals);
    piano_mca_unsent(&fMca, false);
    fRequestDue = now + 200;
    return;
  }
  fSendRefusals = 0;
  if (gCpSess && gCpSess->ppsPending && fMca.sent_write &&
      fMca.sent_property == PIANO_MCA_PPS && fMca.queue[0].value == gCpSess->ppsWord)
    gCpSess->ppsAck.sequence = fMca.seq;
  if (fPolicyOn) {
    fLink.sent(fMca);
    fHistory.sent(fMca);
  }
  fRequestDue = now + (fMca.sent_write ? gArgs.writeMs : 1000);   // a write's answer may take the firmware longer than a read's
}

// A silent port is asked every second: the first three attempts are logged, then one in 64.
static bool panLogged(unsigned attempt) {return attempt <= 3 || attempt % 64 == 0;}

void PianoPower::pumpMca(uint64_t now)
{
  uint8_t out[PIANO_CONTRACT_REQUEST_MAX];
  if (fPolicyOn && gArgs.ucsi) {
    if (now >= fContractRefresh || fLink.contractBehindBus(fMca, fContract)) {piano_contract_refresh(&fContract); fContractRefresh = now + 5000;}
    const uint32_t n = piano_contract_next(&fContract, now, out);
    if (n && piano_adsp_send(fChannel, out, n)) { fContract.timeout_layer = 1; piano_contract_timeout(&fContract, now); }
    // A bounded first-init trace distinguishes a silent transport from an
    // uninitialized PPM or a command that never completed. The bounded UCSI
    // MessageIn words distinguish capability fields from a CCI failure.
    if (fContract.stage != fContractLoggedStage && fContractLogCount < 32) {
      fContractLoggedStage = fContract.stage; ++fContractLogCount;
      note("ucsi-init: stage=%u initialized=%u cmd=%#llx cci=%#x reads=%u/%u writes=%u/%u notify=%u reset=%u timeout-layer=%u [PianoUcsiMessageInV4]",
           fContract.stage, fContract.initialized, fContract.command, fContract.cci,
           fContract.read_replies, fContract.reads, fContract.write_replies, fContract.writes,
           fContract.notifies, fContract.resets, fContract.timeout_layer);
      if (fContract.message_length)
        note("ucsi-message: cmd=%#x length=%u in=%08x/%08x/%08x/%08x attrs=%#x features=%#x connectors=%u",
             fContract.message_command, fContract.message_length, fContract.message_in[0], fContract.message_in[1],
             fContract.message_in[2], fContract.message_in[3], fContract.capabilities, fContract.features, fContract.cap_connectors);
    }
  }
  // Expiry/timeout may occur in next(), without a receive callback. Revoke
  // all unsent writes and decide the fallback BEFORE sending any MCA write.
  const uint64_t contractNow = nowMs();
  if (fPolicyOn && fLink.checkContract(fMca, fContract, contractNow)) stepPolicy(contractNow);
  if (!fRequestDue) pumpCharger(now);
  // The port's owner (PianoUsbHost) sets the switches a notification asks for, then says so: the firmware's port state machine stands
  // until its acknowledgement, however long that takes. UCSI, charger and notifications on other ports run on meanwhile.
  const uint64_t panNow = nowMs();
  if (fMca.pan_hold) {
    const unsigned route = piano_port_route_state(fPanSeq[0]);
    if (route != PianoRouteWaiting) {
      note("PAN link %u seq %u switches %s after %llu ms", fMca.links, fPanSeq[0], route == PianoRouteApplied ? "set" : "NOT set",
           (unsigned long long)(panNow - fPanAt[0]));
      piano_port_route_cancel();
      fMca.pan_hold = 0;
    }
  }
  IOSimpleLockLock(fRingLock);
  const bool current = fPanEpoch == fPanDrained && !fPanLost && !fRingCount;
  IOSimpleLockUnlock(fRingLock);
  if (!fPanDue && current && !(fPanSleep & 1u) && fHandover.snapshot() == fPanSleep && !fShutdownSeen) {
    const uint32_t n = piano_mca_pan_next(&fMca, out);
    if (n) {
      const bool ack = fMca.pan_cmd == PIANO_MCA_PAN_ACK;
      const auto port = fMca.pan_port;
      fPanSentSeq = ack ? fPanSeq[port] : 0;
      fPanSentAt = panNow;
      const bool rejected = piano_adsp_send(fChannel, out, n) != 0;
      const unsigned attempt = fMca.pan_tries + 1u;
      if (rejected) piano_mca_pan_timeout(&fMca);   // no answer to consume; the queue gets the same second
      fPanDue = panNow + 1000;
      if (panLogged(attempt))
        note("PAN link %u seq %u port %u %s attempt %u %s after %llu ms", fMca.links, fPanSentSeq, port,
             ack ? "ACK" : "enable", attempt, rejected ? "rejected" : "sent",
             (unsigned long long)(ack ? panNow - fPanAt[port] : 0));
    }
  }
  if (!fPolicyOn && !fUcsiDue) {
    const uint32_t n = piano_mca_ucsi_next(&fMca, out);
    if (n) {
      note("ucsi: reading the buffer of owner 0x800b (read only)");
      piano_adsp_send(fChannel, out, n);
      fUcsiDue = now + 5000;
    }
  }
}

void PianoPower::cancelPan()
{
  piano_port_route_cancel();
  piano_mca_pan_cancel(&fMca);
  fPanDue = 0;
}

// A sleep or a full ring: the connection stands, so what the firmware is owed stays due.
void PianoPower::requeuePan(bool enable)
{
  piano_port_route_cancel();
  piano_mca_pan_requeue(&fMca);
  fPanDue = 0;
  if (enable) fMca.pan_enable = 1;
}

void PianoPower::serviceMca(uint64_t now)
{
  if (!fChannel) {serviceSource(now); stepPolicy(now); return;}
  // The channel, then the gate: like every Linux pmic_glink client, nothing is sent until msm/adsp/charger_pd reports up on the DSP's
  // service registry (PianoQrtr.c); without any answer for 60 s after the channel came up, the codec starts anyway (logged). Each
  // new charger generation (charger_pd up again) links the codec afresh, so the board configuration, the port enable and the
  // policy are all sent again (the firmware is back on its defaults; Ubuntu #18 needed the same re-send to recover).
  const bool channelChanged = __atomic_exchange_n(&fLinkChanged, 0u, __ATOMIC_ACQ_REL) != 0;
  if (channelChanged) {
    const bool up = __atomic_load_n(&fLinkUp, __ATOMIC_ACQUIRE) != 0;
    if (up != fChannelUp) {
      note("mca: PMIC_RTR_ADSP_APPS %s", up ? "up: waiting for msm/adsp/charger_pd to report up" : "down");
      fChannelUp = up;
      fChannelSinceMs = now;
      fGateTimedOut = false;
    }
  }
  uint32_t ups = 0;
  const uint32_t pd = piano_qrtr_charger_pd(&ups);
  const bool pdUp = pd == SERVREG_STATE_UP;
  if (fChannelUp && !pdUp && !fGateTimedOut && now - fChannelSinceMs >= 60000) {
    fGateTimedOut = true;
    note("mca: no 'up' from msm/adsp/charger_pd 60 s after the channel (state %s): starting without it", servreg_state_name(pd));
  }
  const bool ready = fChannelUp && (pdUp || fGateTimedOut);
  IOSimpleLockLock(fRingLock);
  const bool linkLost = fLinkLost;
  fLinkLost = false;
  IOSimpleLockUnlock(fRingLock);
  if (fWasUp && (!ready || linkLost || (pdUp && ups != fPdUpsLinked))) pianoBatteryInvalidate(this);
  if (!ready || linkLost || (pdUp && ups != fPdUpsLinked)) watchOffer(nullptr, 0);
  if (linkLost) {
    piano_mca_link(&fMca, 0);
    piano_contract_link(&fContract, 0);
    fWasUp = false;
    fRequestDue = fPanDue = fUcsiDue = 0;
  }
  if (ready && fWasUp && pdUp && ups != fPdUpsLinked) {
    IOSimpleLockLock(fRingLock);
    ++fPanEpoch;
    IOSimpleLockUnlock(fRingLock);
    note("mca: msm/adsp/charger_pd up again (generation %u): sending everything again", ups);
    piano_mca_link(&fMca, 0);
    piano_contract_link(&fContract, 0);
    fWasUp = false;
  }
  if (ready != fWasUp) {
    note("mca: %s", ready ? (pdUp ? "msm/adsp/charger_pd is up: reading the charger properties" : "reading the charger properties")
                          : "the charger is not reachable now: requests stop");
    cancelPan();
    piano_mca_link(&fMca, ready);
    piano_contract_link(&fContract, ready);
    fContractRefresh = now;
    fRequestDue = fPanDue = fUcsiDue = 0;
    fCycleStarted = now;
    fCycleDue = now + 5000;
    fWasUp = ready;
    fPdUpsLinked = ups;
  }
  const bool newSourceLink = gArgs.sourceLease && (channelChanged || gSourcePower.link != fMca.links);
  if (newSourceLink) gSourcePower.invalidate(fMca.links);
  // The only receiver is this worker. Keep the frame off its nested policy stack.
  static uint8_t data[PIANO_ADSP_MAX_MESSAGE];
  for (;;) {
    uint32_t length = 0;
    uint64_t receivedMs = 0;
    const uint32_t sleep = fHandover.snapshot();
    IOSimpleLockLock(fRingLock);
    const uint32_t panEpoch = fPanEpoch;
    bool stalePan = false;
    const bool panLost = fPanLost;
    fPanLost = false;
    if (fRingCount) {
      const auto &slot = fRing->entries[fRingHead];
      receivedMs = slot.receivedMs;
      stalePan = slot.panEpoch != panEpoch;
      length = slot.length;
      memcpy(data, fRing->entries[fRingHead].data, length);
      fRingHead = (fRingHead + 1) % kRing;
      fRingCount--;
    }
    IOSimpleLockUnlock(fRingLock);
    if (panEpoch != fPanDrained) {
      fPanDrained = panEpoch;
      cancelPan();
      fMca.pan_enable = fWasUp;   // sent when awake
    }
    // The lost message may have been a notification: the enable asks for the port again. The connector is read anew too, as after a wake.
    if (fPanSleep != sleep || panLost) {
      requeuePan(panLost && fWasUp);
      if (!(sleep & 1u)) piano_contract_refresh(&fContract);
    }
    fPanSleep = sleep;
    if (!length) break;
    if (length >= 4 && piano_contract_u32(data) == PIANO_MCA_OWNER_PAN &&
        (stalePan || !fWasUp)) continue;
    if (fPolicyOn && length >= 12 && data[0] == 0x0b && data[1] == 0x80 && !data[2] && !data[3]) {
      const uint32_t seq = fContract.seq;
      const int cr = fLink.receiveContract(fMca, fContract, now, data, length);
      if (fContract.seq != seq && fContract.status_valid)
        fHistory.connector(fContract.connected && fContract.sink, fContract.stage_connect_event);
      if (cr == 2 && fContract.pdo_fallback) logFirmwareContract();
      if (gCpSess && cr == 2 && piano_contract_status_fresh(&fContract, now) &&
          (!fContract.connected || !fContract.sink)) gCpSess->revokedAuthMs = now;
      continue;
    }
    piano_usbc_arbiter_pan(data, length);                  // a PAN updates the connector plan; it still goes on to PianoMca
    if (piano_usbc_relay_receive(data, length)) continue;   // the UCSI client's traffic (UsbcRelay.h): not PianoMca's
    const int r = piano_mca_receive(&fMca, data, length);
    if (r == McaNotified) {
      logMcaNotification(data, length);
      batteryRefreshOnNotification(fCycleStarted, fCycleDue);
    }
    if (gArgs.sourceLease && fWasUp && !newSourceLink) {
      auto &source = gSourcePower;
      if (r == McaNotified) {
        uint32_t id = 0, value = 0;
        // the firmware's own dry report (LPD notification 4, data 0) ends a wet one, as Linux's xiaomi_mca_set_moisture
        if (piano_mca_notify_fields(data, length, &id, &value) && id == 4 && !value) source.wet = false;
        switch (piano_mca_otg_notify(data, length)) {
        case McaOtgOn: {
          const PortState port = fSpmi && fCharger.found ? readPort(gIo, fCharger) : PortState{};
          if (!source.on && port.ok && port.sinkSeen && !port.sourceSeen) {
            source.notifyAt = now;
            source.notifySeq = fMca.seq;
            // the gate's own readings start over (its sampled() also needs them newer than the notification); the plug-in
            // and LPD answers stay for the firmware permit, which must not lapse mid-loan on a late notification 10
            source.boostAt = source.gateAt = source.penAt = 0;
            source.notifyCc = port.cc;
            source.on = true;
          }
          break;
        }
        case McaOtgOff:
          source.on = false;
          // only a lease our own SC8541 gate carries ends with it; the firmware permit follows the measured VBUS
          source.revoked |= source.ticket != 0 && source.ticket != source.retired && source.gate.ownsHardware();
          break;
        case McaOtgBoostChanged:
          source.boostChangeAt = now;
          break;
        case McaOtgWet:
          source.on = false;
          source.wet = true;          // until the physical detach (serviceSource)
          source.revoked |= source.ticket != 0;
          break;
        }
      } else if ((r == McaAnswer || r == McaCycleDone) && fMca.seq != source.notifySeq) {
        switch (fMca.sent_property) {
        case PIANO_MCA_OTG_BOOST: source.boostAt = now; break;
        case PIANO_MCA_OTG_GATE: source.gateAt = now; break;
        case PIANO_MCA_OTG_PLUGIN: source.pluginAt = now; break;
        case PIANO_MCA_PEN_BOOST: source.penAt = now; break;
        case PIANO_MCA_LPD_STATUS: source.dryAt = now; break;
        case PIANO_MCA_BUS_VOLTAGE: source.busAt = now; break;
        case PIANO_MCA_BUS_CURRENT: source.ibusAt = now; break;
        case PIANO_MCA_TYPEC_MODE: source.modeAt = now; break;
        case PIANO_MCA_SNK_SRC: source.snkSrcAt = now; break;
        }
      }
    }
    if (fPolicyOn && (r == McaAnswer || r == McaCycleDone))
      fHistory.reading(fMca, fLink.st, gCpSess && gCpSess->plan.owns_volt);
    if (gCpSess && (r == McaAnswer || r == McaCycleDone) && fMca.sent_property == PIANO_MCA_BUS_VOLTAGE) {
      gCpSess->busReadMs = piano_mca_has(&fMca, McaBusVoltage) ? now : 0;
    }
    if ((r == McaAnswer || r == McaCycleDone) && fMca.sent_property == PIANO_MCA_ICL && fMca.sent_opcode == PIANO_MCA_OP_READ &&
        piano_mca_has(&fMca, McaIcl) && !fMca.value[McaIcl]) {
      IOLockLock(gOfferLock);
      if (gTimes.ackAt && !gTimes.readAt) gTimes.readAt = now;
      IOLockUnlock(gOfferLock);
    }
    if (gCpSess && (r == McaAnswer || r == McaCycleDone) &&
        fMca.sent_property == PIANO_MCA_PD_VERIFIED && gCpSess->st.req_ma > PIANO_CP_BUDGET_STANDARD_MA &&
        (!piano_mca_has(&fMca, McaPdVerified) || fMca.value[McaPdVerified] != 1)) {
      gCpSess->revokedAuthMs = gMippsDoneMs;
      gCpSess->nextMs = now;
    }
    if (piano_mca_request_over(r)) fRequestDue = 0;
    if (r == McaWritten && fPolicyOn) {
      // each answer logged as it comes (several can arrive in one pass; ChargeLog::write) and handed to the policy
      if (fLog.write(fMca, fLink.st.attach_ms) || pianolog::piano_log_verbose())
        note("mca: write %s (%#x) = %u: %s (%d)", piano_mca_property_name(fMca.last_property), fMca.last_property, fMca.last_value,
             fMca.last_result == 0 ? "ok" : "refused by the firmware", fMca.last_result);
      fMca.events &= ~uint32_t(McaEvWrite);
      const bool cp = cpAnswered(now);
      if (!cp) {
        const auto &s = fLink.st;
        if (fMca.external && fMca.last_property == PIANO_MCA_PPS && s.volt_want_prop == PIANO_CHG_PPS &&
            s.volt_want_value == fMca.last_value && (s.pending & (1u << PIANO_CHG_S_VOLT)) &&
            !piano_charge_pps_expired(&s, now)) fHistory.recordPpsPair(fMca);
        fLink.answered(fMca, now);
      }
      if (gCpSess && gCpSess->plan.owns_volt && !fMca.last_result &&
          (fMca.last_property == PIANO_MCA_ICL || fMca.last_property == PIANO_MCA_FCC)) {
        gCpSess->buckCycle = fMca.cycles;
        if (fCycleDue > now + 200) fCycleDue = now + 200;
      }
    }
    if (r == McaLateWritten) {
      // the answer to a write already counted as "no answer": the firmware took (or refused) it after all
      note("mca: late answer to the write of %s (%#x) = %u: %s (%d), after the %u ms window (%u late so far)%s",
           piano_mca_property_name(fMca.last_property), fMca.last_property, fMca.last_value,
           fMca.last_result == 0 ? "ok" : "refused by the firmware", fMca.last_result, gArgs.writeMs, fMca.late_answers,
           fPolicyOn ? ": handed to the policy" : "");
      if (fPolicyOn) {
        fLink.answered(fMca, now, true);
        if (gCpSess && gCpSess->plan.owns_volt && !fMca.last_result &&
            (fMca.last_property == PIANO_MCA_ICL || fMca.last_property == PIANO_MCA_FCC)) {
          gCpSess->buckCycle = fMca.cycles;
          if (fCycleDue > now + 200) fCycleDue = now + 200;
        }
      }
    }
    if (r == McaIgnored && fMca.ignored_answers > fIgnoredSeen) {
      fIgnoredSeen = fMca.ignored_answers;
      if (fIgnoredLogged < 8) {
        fIgnoredLogged++;
        note("mca: an answer that matches no request: opcode %u, %s (%#x), sequence %u, return code %d (in flight: %u%s); %u so far",
             fMca.ignored_opcode, piano_mca_property_name(fMca.ignored_property), fMca.ignored_property, fMca.ignored_seq,
             int32_t(fMca.ignored_retcode), fMca.ignored_in_flight, fMca.ignored_in_flight ? "" : " = none", fMca.ignored_answers);
      }
    }
    if (r == McaPanDone) {
      gTimes.portMs = uint32_t(nowMs() - fPanSentAt);
      if (gTimes.portMs > gTimes.portMaxMs) gTimes.portMaxMs = gTimes.portMs;
      note("PAN link %u seq %u answer during %s port %u after %llu ms (unsequenced)", fMca.links, fPanSentSeq,
           fMca.pan_cmd == PIANO_MCA_PAN_ACK ? "ACK" : "enable", fMca.pan_port, (unsigned long long)(nowMs() - fPanSentAt));
      fPanDue = 0;
    }
    if (r == McaUcsiDone) {
      fUcsiDue = 0;
      note("ucsi: owner 0x800b answers: version %x.%x, CCI %#x, %u-byte buffer (UCSI %s), return code %u", fMca.ucsi_version >> 8,
           fMca.ucsi_version & 0xff, fMca.ucsi_cci, fMca.ucsi_bytes, fMca.ucsi_bytes > 48 ? "2.x" : "1.x", fMca.ucsi_ret);
    }
    if (r == McaUcsiNotified && fUcsiNotesLogged < 8) {
      fUcsiNotesLogged++;
      note("ucsi: notification from owner 0x800b (%u so far; nothing is sent back: %s)", fMca.ucsi_notifies,
           piano_usbc_relay_attached() ? "the UCSI client is not ready yet" : "we run no UCSI client");
    }
    if (r == McaPanNotified) {
      if (fPolicyOn) piano_contract_refresh(&fContract);
      // Read only: the notification to the port-event clients (PortEvents.c, PianoAdspContract.h; PianoDp's D2), the acknowledgement
      // already queued. Nothing to do without a client.
      const uint64_t t0 = nowMs();
      if (piano_port_publish(data, length) && nowMs() - t0 > 20)
        note("port events: the clients took %llu ms (the charger waited)", (unsigned long long)(nowMs() - t0));
      const auto port = data[12];
      fPanAt[port] = receivedMs;
      fPanSeq[port] = piano_port_seen();
      if (!port) {
        fMca.pan_hold = piano_port_route_state(fPanSeq[0]) != PianoRouteNone;
        if (!fMca.pan_hold) piano_port_route_cancel();
      }
      note("PAN link %u seq %u port %u received %llu ms, ACK queued", fMca.links, fPanSeq[port], port,
           (unsigned long long)receivedMs);
    }
    if (fContract.pdo_fallback &&
        (r == McaCycleDone || (r == McaAnswer && fMca.sent_property == PIANO_MCA_PDOS)))
      offerFirmwarePdos(r == McaCycleDone);
    if (r == McaCycleDone) {
      char line[520];
      if (fMca.cycles == 1) {
        mcaLine(line, sizeof line);
        note("first charger reading: %s", line);
      }
      // The input-path diagnostic after every cycle of the first minute (12 cycles of 5 s), then with each report.
      if (fMca.cycles <= 12) {
        diagLine(line, sizeof line);
        note("[%llus] %s", (nowMs() - fStartMs) / 1000, line);
        diagPortLine(line, sizeof line, false);
        note("[%llus] %s", (nowMs() - fStartMs) / 1000, line);
        diagPortLine(line, sizeof line, true);
        note("[%llus] %s", (nowMs() - fStartMs) / 1000, line);
      }
    }
  }
  if (!fWasUp) {servicePen(now); serviceSource(now); stepPolicy(now); stepQuiet(now); return;}
  if (fRequestDue && now >= fRequestDue) {
    const bool write = fMca.in_flight && fMca.sent_write;
    if (gCpSess) {
      piano_mca_timeout(&fMca);
      if (write && fPolicyOn && !cpAnswered(now)) fLink.answered(fMca, now);
    } else if (fPolicyOn) fLink.timeout(fMca);   // a write's timeout is the policy's answer too (-60)
    else piano_mca_timeout(&fMca);
    fRequestDue = 0;
  }
  if (fPanDue && now >= fPanDue) {
    if (fMca.pan_in_flight && panLogged(fMca.pan_tries + 1u))
      note("PAN link %u seq %u timeout attempt %u", fMca.links, fPanSentSeq, fMca.pan_tries + 1u);
    piano_mca_pan_timeout(&fMca);
    fPanDue = 0;
  }
  if (fUcsiDue && now >= fUcsiDue) {piano_mca_ucsi_timeout(&fMca); fUcsiDue = 0;}
  const bool cpActive = gCpSess &&
                        gCpSess->st.state >= PIANO_CPS_BUCK_HOLD && gCpSess->st.state <= PIANO_CPS_CV;
  const bool cpProbing = gCpSess && gCpHook &&
                         fLink.st.attached && gCpSess->st.state == PIANO_CPS_IDLE;
  if (now >= fCycleDue) {
    fCycleStarted = now;
    piano_mca_refresh(&fMca);
    fCycleDue = now + (cpActive ? 500u : fMca.source_blocks_writes ? 1000u : cpProbing ? 1500u : 5000u);
  }
  servicePen(now);
  serviceSource(now);
  stepPolicy(now);
  if (gCpSess && gCpSess->mca.cycle != fMca.cycles) {
    gCpSess->mca.capture(fMca, now, fLink.st.attach_ms, gCpSess->busReadMs, &fContract);
    // the first look after a failed authentication, before the next decision asks for the buck's 9 V
    if (cpStandardCurrent(now) && gCpSess->st.state == PIANO_CPS_IDLE && fLink.st.hv == PIANO_CHG_HV_OFF) gCpSess->nextMs = now;
  }
  pumpMca(now);
  logMcaEvents();
  stepQuiet(now);
}

// The pen transmitter's rail (PenCharger/PenSupply.h), one step.
void PianoPower::servicePen(uint64_t now)
{
  // Wired power and a USB partner come first (linux-sm8750-piano xiaomi_mca_pen_on, xiaomi_mca_poll): VBUS read below 4 V,
  // no loan, the pump at rest. A VBUS nobody could read counts as a source, as there.
  const auto &s = gSourcePower;
  // A latched pump is at rest too and stays latched until the next cable; the gate reads the chip's CHG_EN itself.
  const bool pumpIdle = !(gCpHook && (gCpHook->switching() || gCpHook->stopPending())) &&
                        !(gCpSess && gCpSess->st.state != PIANO_CPS_IDLE && gCpSess->st.state != PIANO_CPS_LATCHED);
  const bool allowed = piano_mca_has(&fMca, McaBusVoltage) && uint32_t(fMca.value[McaBusVoltage]) < pianopen::kVbusOnlineUv &&
                       !s.on && !s.outstanding && !s.gate.ownsHardware() && pumpIdle && !gMippsActive &&
                       !(fHandover.snapshot() & 1u) && !__atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE);
  const bool before = pianopen::penPowerDirty();
  pianopen::penPowerStep(fMca, {now, fWasUp, fMca.links, fMca.cycles, allowed},
                         [](bool (*fn)(void *, I2cBus &), void *ctx) {
    GaugeBus &b = gBuses[0];
    if (!b.sda.page.va || !b.scl.page.va) return false;
    takePin(b.scl); takePin(b.sda); IODelay(20);
    const I2cIo io = {&b, busSda, busScl, busReadSda, busReadScl, busDelay};
    I2cBus bus(io);
    const bool ok = fn(ctx, bus);
    givePin(b.sda); givePin(b.scl);
    return ok;
  });
  if (before != pianopen::penPowerDirty()) fLink.requestDecision();   // the policy's cancelled writes are planned again
}

// G3 (P7): the charging settle view shared by the reverse gate's inputs and the observation's POWER_SETTLED flag:
// settled = no codec write or late answer in flight, no MiPPS authentication or its cleanup pending, no charging-enable
// pulse open, the charger fix not mid-recovery; forward = the pump driver mid-switch or the session holding the source.
void PianoPower::sourceSettleView(bool &settled, bool &forward) const
{
  settled = !fMca.sent_write && !fMca.late_pending && !fMca.source_uncertain && !pianopen::penPowerDirty() &&
            !(fMca.aux && (fMca.aux->wanted || fMca.aux->in_flight)) &&
            !gMippsActive && !piano_mipps_cleanup_pending(&gMipps) && !fChgEn.pulseOpen &&
            (fFix.phase == ChargerFix::Phase::idle || fFix.phase == ChargerFix::Phase::judge);
  forward = (gCpHook && (gCpHook->switching() || gCpHook->stopPending())) ||
            (gCpSess && (gCpSess->plan.owns_volt || gCpSess->plan.handback));
}

bool PianoPower::chargingSettled() const
{
  bool settled = false, forward = false;
  sourceSettleView(settled, forward);
  return settled && !forward;
}

namespace {
// A board temperature for the log: whole degrees, "-" when it does not count.
const char *tempText(char *buf, size_t size, const piano_board_temps &t, unsigned index)
{
  if (!(t.valid & (1u << index))) return "-";
  snprintf(buf, size, "%d", t.milli_c[index] / 1000);
  return buf;
}
}  // namespace

// The USB host source lease (PianoUsbHost's ticket -> the permit it may hold for 600 ms at a time). The permit follows the
// firmware-sourced VBUS (FirmwareSource.h): piano's firmware sources a UFP partner itself and never reports the OTG boost/gate
// status our SC8541 gate waits for (docs/drivers/usb-host.md, 2026-12-06). The SC8541 reverse gate (ReverseVbus.h) steps only with
// piano-power-reverse-vbus=1 (our own manual-gate writes); the permit never needs it, and an ordinary OTG plug never arms it
// (it arms only on the firmware's OTG boost status). A charger, a host or the Mac (Rp from the partner, UCSI sink) never gets a
// ticket from PianoUsbHost and never passes the witness set.
void PianoPower::serviceSource(uint64_t now)
{
  if (!gArgs.sourceLease) return;
  auto &s = gSourcePower;
  const auto req = piano_usbc_relay_source();
  IOSimpleLockLock(fRingLock);
  const bool lostNotification = s.dropped != fDropped;
  s.dropped = fDropped;
  IOSimpleLockUnlock(fRingLock);
  if (s.link != fMca.links || !fWasUp || lostNotification) s.invalidate(fMca.links);
  if (req.ticket != s.ticket) {
    s.gate.newRequest();
    s.fw.reset();
    s.ticket = req.ticket;
    s.generation = req.generation;
    s.revoked = lostNotification;
    s.confirmBy = 0;
    s.lastWhy = FwSourceWhy::noRequest;
  }
  s.permit = 0;
  s.outstanding = false;
  const bool requested = req.ticket && req.ticket != s.retired && now < req.expires_ms &&
                         req.generation == fContract.port_generation && fWasUp;
  const bool sleeping = (fHandover.snapshot() & 1u) != 0;
  const bool shutdown = __atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE) != 0;
  if (fHandover.acked()) return;

  const bool outstanding = req.ticket && req.ticket != s.retired;
  if (!outstanding && !s.gate.ownsHardware() && !s.on) return;
  const PortState port = fSpmi && fCharger.found ? readPort(gIo, fCharger) : PortState{};
  const bool connected = port.ok && port.attached && port.sinkSeen && !port.sourceSeen;
  if (port.ok && !port.attached) s.wet = false;   // a wet notification holds until the physical detach
  if (s.on && (!connected || port.cc != s.notifyCc)) {
    s.on = false;
    s.revoked |= outstanding;
  }
  if (!outstanding && !s.gate.ownsHardware()) {
    s.fw.reset();
    return;
  }
  s.outstanding = outstanding;

  GaugeBus &pins = gBuses[0];
  const bool sc8541 = gArgs.reverseVbus && pins.sda.page.va && pins.scl.page.va;

  const uint64_t notified = s.notifyAt;
  const auto sampled = [now, notified, this](int field, uint64_t at) {
    return at && at >= notified && now >= at && now - at <= 2500 && piano_mca_has(&fMca, field);
  };
  const bool fresh = piano_contract_status_fresh(&fContract, now);
  // Command completions also notify. While CCI is pending, only an existing
  // claim may use the last status, with the live PMIC witness and bounded grace.
  const bool pending = (s.gate.ownsHardware() || s.fw.granted()) && fContract.notify_pending &&
      now >= fContract.notify_ms && now - fContract.notify_ms <= PIANO_USBC_NOTIFY_GRACE_MS &&
      fContract.status_valid && now >= fContract.updated_ms && now - fContract.updated_ms <= PIANO_CONTRACT_FRESH_MS;
  const bool contract = !fContract.connector_event && !fContract.quarantined && (fresh || pending) &&
                        fContract.connected && !fContract.sink;
  const bool route = connected && fLink.cfg.own_bus && fMca.board_done == 7 && !fQuiet.raised && contract;
  const bool detach = port.ok && !port.attached;
  // PMIC Type-C SM status (+0x0a): the two vSafe indications are exclusive.
  const uint8_t vbus = port.typec[4] & 0x60;
  const bool discharged = detach && vbus == 0x40 && sampled(McaOtgBoost, s.boostAt) && !fMca.value[McaOtgBoost];
  const bool plugin = sampled(McaOtgPlugin, s.pluginAt) && fMca.value[McaOtgPlugin] == 1;
  const bool boostDetach = s.boostChangeAt && s.pluginAt >= s.boostChangeAt &&
                           sampled(McaOtgPlugin, s.pluginAt) && fMca.value[McaOtgPlugin] == 0;
  const auto stillRequested = [this, &req](uint64_t at) {
    const auto current = piano_usbc_relay_source();
    return current.ticket == req.ticket && current.generation == req.generation && at < current.expires_ms &&
           !(fHandover.snapshot() & 1u) && !__atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE);
  };
  bool active = requested && !sleeping && !shutdown && stillRequested(nowMs());
  bool settled = false, forward = false;
  sourceSettleView(settled, forward);
  const bool gaugesFresh = fSafetyMs && now >= fSafetyMs && now - fSafetyMs <= 6500 && fAlerts.complete();
  if (detach || boostDetach) {
    s.on = false;
    s.revoked = true;
  }

  // The permit: the firmware's VBUS witnesses (FirmwareSource.h). No SC8541 access here.
  FwSourceSample fs;
  fs.wanted = active && !s.revoked;
  fs.portOk = port.ok;
  fs.attached = port.attached;
  fs.sinkSeen = port.sinkSeen;
  fs.sourceSeen = port.sourceSeen;
  fs.typecMisc = port.typec[5];
  fs.contract = contract && !fQuiet.raised;
  fs.ownBus = fLink.cfg.own_bus;
  fs.boardAcked = fMca.board_done == 7;
  fs.settled = settled;
  fs.forward = forward;
  fs.gaugesFresh = gaugesFresh;
  fs.alert = fAlerts.active() || fLink.st.contact_trip;
  fs.lostNotification = lostNotification;
  fs.wetNotified = s.wet;
  const auto reading = [now, this](int field, uint64_t at) {
    FwReading r;
    r.has = piano_mca_has(&fMca, field);
    r.ageMs = !at || now < at ? 0xffffffffu : now - at >= 0xffffffffu ? 0xfffffffeu : uint32_t(now - at);
    r.value = fMca.value[field];
    return r;
  };
  fs.plugin = reading(McaOtgPlugin, s.pluginAt);
  fs.snkSrc = reading(McaSnkSrc, s.snkSrcAt);
  fs.typecMode = reading(McaTypecMode, s.modeAt);
  fs.busUv = reading(McaBusVoltage, s.busAt);
  fs.ibusUa = reading(McaBusCurrent, s.ibusAt);
  fs.lpd = reading(McaLpd, s.dryAt);
  piano_board_temps board{};
  if (boardTemps(board, now) && board.version == PIANO_BOARD_TEMPS_VERSION) {
    for (unsigned i = 0; i < 2; ++i) {
      const unsigned index = i ? PIANO_BOARD_TEMP_CONNECTOR2 : PIANO_BOARD_TEMP_CONNECTOR;
      if (!(board.valid & (1u << index))) continue;
      fs.connValid |= 1u << i;
      fs.connMilliC[i] = board.milli_c[index];
    }
  }
  const bool wasGranted = s.fw.granted();
  const FwSourceWhy why = s.fw.step(fs);
  const bool fwPermit = why == FwSourceWhy::ok;

  // Our own SC8541 reverse gate (piano-power-reverse-vbus=1 only): unchanged; it arms only on the firmware's OTG boost status.
  const auto before = s.gate.state();
  if (sc8541) {
    const bool penOff = sampled(McaPenBoost, s.penAt) &&
                        (fMca.value[McaPenBoost] == 0 || fMca.value[McaPenBoost] == 0x20100);
    const bool boost = plugin && sampled(McaOtgBoost, s.boostAt) && fMca.value[McaOtgBoost] == 1;
    const bool gate = vbus == 0x20 && sampled(McaOtgGate, s.gateAt) && fMca.value[McaOtgGate] == 1;
    const bool dry = sampled(McaLpd, s.dryAt) && !fMca.value[McaLpd];
    const bool on = s.on && (s.gate.ownsHardware() || (now >= s.notifyAt && now - s.notifyAt <= 10000));
    takePin(pins.scl); takePin(pins.sda); IODelay(20);
    const I2cIo io = {&pins, busSda, busScl, busReadSda, busReadScl, busDelay};
    I2cBus bus(io);
    // Type-C misc (+0x0b) reports moisture and VBUS error independently of MCA.
    const bool unsafe = fLink.st.contact_trip || (port.typec[5] & 0x90) || !dry || !gaugesFresh || fAlerts.active() || lostNotification ||
                        (s.confirmBy && now >= s.confirmBy && !gate);
    s.gate.step(bus, {active, route, on && !s.revoked, settled, forward, penOff, boost, gate,
                      unsafe, discharged});
    if (s.gate.state() == ReverseVbus::State::enabled && !stillRequested(nowMs())) {
      active = false;
      s.gate.step(bus, {});
    }
    givePin(pins.sda); givePin(pins.scl);
    if (s.gate.state() != before)
      note("SC8541 reverse VBUS: ticket %u generation %u state %u", req.ticket, req.generation, unsigned(s.gate.state()));
    if (s.gate.state() == ReverseVbus::State::enabled && before != ReverseVbus::State::enabled && !s.gate.permits()) {
      s.confirmBy = now + 2000;
      piano_mca_refresh(&fMca);
    } else if (s.gate.permits()) {
      s.confirmBy = 0;
    } else if (s.gate.state() == ReverseVbus::State::held || s.gate.state() == ReverseVbus::State::isolated) {
      s.revoked = true;   // our own gate faulted or isolated: the lease ends with it
    }
  }

  if (fwPermit && active && !s.revoked && stillRequested(nowMs())) {
    s.permit = req.ticket;
    s.expires = now + 600 < req.expires_ms ? now + 600 : req.expires_ms;
  }
  if (s.permit && (!wasGranted || s.loggedTicket != req.ticket)) {
    s.loggedTicket = req.ticket;
    char t1[12], t2[12];
    note("source lease: firmware VBUS permit, ticket %u generation %u: VBUS %d mV, IBUS %d mA, plug-in %d, sink/source %d, "
         "Type-C mode %d, LPD %d, misc %#x, CC%u, connector %s/%s C%s [PianoFwSourceV1]", req.ticket, req.generation,
         fs.busUv.value / 1000, fs.ibusUa.value / 1000, fs.plugin.value & 0xff, fs.snkSrc.value, fs.typecMode.value, fs.lpd.value,
         unsigned(port.typec[5]), unsigned(port.cc), tempText(t1, sizeof t1, board, PIANO_BOARD_TEMP_CONNECTOR),
         tempText(t2, sizeof t2, board, PIANO_BOARD_TEMP_CONNECTOR2), sc8541 ? "; SC8541 gate not needed" : "");
    s.lastWhy = FwSourceWhy::ok;
  } else if (!s.permit && why != s.lastWhy && outstanding) {
    note("source lease: ticket %u %s: %s (VBUS %d mV, IBUS %d mA, plug-in %d, sink/source %d, Type-C mode %d, LPD %d, misc %#x) "
         "[PianoFwSourceV1]", req.ticket, wasGranted ? "permit DROPPED" : "waits", fwSourceWhyName(why),
         fs.busUv.has ? fs.busUv.value / 1000 : -1, fs.ibusUa.has ? fs.ibusUa.value / 1000 : -1,
         fs.plugin.has ? fs.plugin.value & 0xff : -1, fs.snkSrc.has ? fs.snkSrc.value : -1,
         fs.typecMode.has ? fs.typecMode.value : -1, fs.lpd.has ? fs.lpd.value : -1, unsigned(port.typec[5]));
    s.lastWhy = why;
  }
  // A granted permit that a measured witness ends (not a stale reading inside the hold window, which FirmwareSource tolerates)
  // ends the lease: PianoUsbHost's loan sees the permit gone at its next pass and returns the controller.
  if (wasGranted && !fwPermit && why != FwSourceWhy::noRequest) s.revoked = true;
  if (s.gate.safeForSleep() && (!active || s.revoked)) {
    s.on = false;
    s.retired = req.ticket;
  }
  const bool block = s.gate.ownsHardware() || (active && !s.revoked);
  if (bool(fMca.source_blocks_writes) != block) {
    fMca.source_blocks_writes = block;
    if (block) {
      piano_mca_refresh(&fMca);
      fCycleDue = now + 1000;
      // G3: the daily charging stack stands down for the loan (the pump exits LOAN, MiPPS starts are held); the source
      // permit confirms the settled state before it is granted.
      note("source loan: charging stand-down (cp %s, mipps %s, settled %u)", gCpSess ? "on" : "off", gArgs.mipps ? "on" : "off",
           unsigned(chargingSettled()));
    } else {
      // the loan is gone (retired, revoked or detached): the policy re-plans and the pump/MiPPS re-arm on their own
      note("source loan: stand-down lifted (settled %u)", unsigned(chargingSettled()));
    }
    fLink.requestDecision();
  }
}

// Clients (audio, sensors) hold their traffic while a charger generation is configured: from the codec's link until a whole cycle ends
// with nothing left to write and the port enable answered (or timed out), at most 60 s. Not for a cable change: the firmware runs on.
void PianoPower::stepQuiet(uint64_t now)
{
  const int e = power_quiet_step(&fQuiet, fWasUp, fMca.links, fMca.links - fRelinks, piano_mca_configured(&fMca), now, kQuietCapMs);
  if (e == PowerQuietNone) return;
  piano_adsp_quiet_set(PIANO_ADSP_QUIET_CHARGER, fQuiet.clients);
  note("quiet: %s", e == PowerQuietRaised ? fQuiet.clients ? "raised for the DSP's other clients: configuring the charger"
                                                              : "configuring the charger; the DSP's other clients go on"
                    : e == PowerQuietReleased ? "released: the charger is configured"
                    : e == PowerQuietTimedOut ? "released after 60 s with the charger not configured"
                                              : "dropped: the charger is not reachable now");
}

// ------------------------------------------------------------------------------------- piano-power-policy=1 (ChargeLink.h)
namespace {
int whole(int32_t dc) { return dc >= 0 ? dc / 10 : -((-dc + 9) / 10); }
}  // namespace

// The sleep or shutdown asked since the thread last looked (the wait in run() must not sleep through it).
bool PianoPower::policyAsked()
{
  if (!fPolicyOn || fPolicyEnded) return false;
  const bool down = __atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE) != 0;
  return fHandover.pending() || (down && !fShutdownSeen);
}

// The plan's resync (a wake; Ubuntu #18): what a rebind did, the board configuration, the port enable and the UCSI read with it.
void PianoPower::relinkMca(uint64_t now, const char *why)
{
  note("mca: %s: the charger codec is linked again (board configuration, port enable, UCSI read, every property read again)", why);
  const bool sourceUncertain = gArgs.reverseVbus &&
      (fMca.source_uncertain || fMca.sent_write || fMca.late_pending ||
       (fMca.aux && fMca.aux->in_flight && fMca.aux->write));
  cancelPan();
  pianoBatteryInvalidate(this);
  piano_mca_link(&fMca, 0);
  piano_mca_link(&fMca, 1);
  fMca.source_uncertain = sourceUncertain;
  piano_contract_link(&fContract, 1);
  fContractRefresh = now;
  fRequestDue = fPanDue = fUcsiDue = 0;
  fCycleStarted = now;
  fCycleDue = now + 5000;
}

// PianoThermal's board temperatures through its platform function (PianoBoardTemps.h): no link dependency, PianoThermal may be
// absent or inert; then every temperature is unknown, which the policy never takes for cool.
bool PianoPower::boardTemps(piano_board_temps &t, uint64_t now)
{
  if (!fThermal && now >= fThermalLookupMs) {
    fThermalLookupMs = now + 10000;
    OSDictionary *match = IOService::serviceMatching("PianoThermal");
    fThermal = match ? IOService::copyMatchingService(match) : nullptr;   // kept: a kext of the collection never unloads
    OSSafeReleaseNULL(match);
    if (fThermal) {
      note("policy: PianoThermal found: its board temperatures (battery, charger, connectors) join the rules");
    } else if (!fThermalNoted) {
      fThermalNoted = true;
      note("policy: no PianoThermal service: the board temperatures are unknown (never cool: no Rp limit); looked up every 10 s");
    }
  }
  if (!fThermal) return false;
  bzero(&t, sizeof t);
  t.version = PIANO_BOARD_TEMPS_VERSION;
  if (fThermal->callPlatformFunction("piano-thermal-board-temps", false, &t, nullptr, nullptr, nullptr) != kIOReturnSuccess) return false;
  if (t.state != fBoardStateShown || t.valid != fBoardValidShown) {
    fBoardStateShown = t.state;
    fBoardValidShown = t.valid;
    static const char *const kState[] = {"off (no piano-thermal-adc)", "starting", "running", "STOPPED"};
    char a[12], b[12], c[12], d[12];
    note("policy: board temperatures %s, valid %#x: battery %s, charger %s, connector %s, connector 2 %s C (disabled %#x)",
         t.state < 4 ? kState[t.state] : "?", t.valid, tempText(a, sizeof a, t, PIANO_BOARD_TEMP_BATTERY),
         tempText(b, sizeof b, t, PIANO_BOARD_TEMP_CHARGER), tempText(c, sizeof c, t, PIANO_BOARD_TEMP_CONNECTOR),
         tempText(d, sizeof d, t, PIANO_BOARD_TEMP_CONNECTOR2), t.disabled);
  }
  return true;
}

// The charging hold (charging-policy.md §5): no idle sleep while protected charging runs below the limit. Created on first use.
void PianoPower::setHold(bool on)
{
  if (on == fHoldOn) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root) return;
  if (!fHoldId) {
    if (!on) return;
    fHoldId = root->createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit, kIOPMDriverAssertionLevelOff, this,
                                      "com.unixnu.driver.PianoPower.charging-hold");
    if (!fHoldId) {
      if (!fHoldFailed) note("policy: the charging-hold assertion could not be created: idle sleep is not held off");
      fHoldFailed = true;
      return;
    }
  }
  root->setPMAssertionLevel(fHoldId, on ? kIOPMDriverAssertionLevelOn : kIOPMDriverAssertionLevelOff);
  fHoldOn = on;
  note("policy: charging hold %s", on ? "on: no idle sleep while protected charging runs below the limit" : "off");
}

void PianoPower::policyLine(char *line, size_t size)
{
  const PianoChargePlan &p = fLink.plan;
  const PianoChargeConfig &c = fLink.cfg;
  static const char *const kHv[] = {"5 V", "9 V asked", "9 V", "9 V blocked"};
  static const char *const kOff[] = {"", " (battery health limit)", " (battery too hot)", " (battery too cold)", " (asleep)",
                                    " (admin inhibit)", " (gauge data unavailable)", " (safety fault)", " (firmware inhibit)",
                                    " (warm voltage hold)", " (paused)", " (cell voltage hold)", " (full)"};
  char rp[24] = "";
  if (p.rp_ma) snprintf(rp, sizeof rp, ", %u mA advertised", p.rp_ma);
  snprintf(line, size,
           "policy: %s, input limit %u mA (%s%s), charge current %u mA, %s, %s%s, hold %s; %u decisions, %u writes queued, %u "
           "refused, %u relinks; Rp %s; battery health %s",
           piano_charge_class_name(p.cls), p.icl_ma, iclVote(p), rp, p.fcc_ma, kHv[p.hv < 4 ? p.hv : 0],
           p.charge ? "charging" : "not charging", kOff[p.why_off <= PIANO_CHG_OFF_FULL ? p.why_off : 0], fLink.hold ? "on" : "off", fLink.decisions,
           fLink.queuedTotal, fLink.refusedTotal, fLink.resyncs,
           !c.rp ? "not trusted" : fLink.st.rp_distrust ? "DISTRUSTED (a sag)" : "trusted",
           c.limit ? (fLink.st.hold ? "stopped at the limit" : "on") : "off");
}

// The input as the charger firmware reads it and where the steps are, with each report (under the console's 255 characters): the
// verdict lines for a charging test are this one and "battery:".
void PianoPower::inputLine(char *line, size_t size)
{
  const PianoMca &m = fMca;
  const PianoChargePlan &p = fLink.plan;
#define HAS(f) piano_mca_has(&m, f)
  static const char *const kWait[] = {"no steps", "writing", "holding", "bus low", "no current", "not used up", "at target", "cooling"};
  snprintf(line, size,
           "input: bus %d mV %d mA, limit %d mA asked, 0x2029 %d; steps %u mA (%s) of %u, ceiling %u; writes %u ok %u no answer "
           "%u late, %u unmatched",
           HAS(McaBusVoltage) ? m.value[McaBusVoltage] / 1000 : -1, HAS(McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : -1,
           HAS(McaIcl) ? m.value[McaIcl] : -1, HAS(McaAiclStatus) ? m.value[McaAiclStatus] : -1, p.ramp_ma,
           kWait[p.ramp_wait < 8 ? p.ramp_wait : 0], p.ramp_target_ma, fLink.st.ramp_ceiling_ma, m.writes_ok, m.timeouts,
           m.late_answers, m.ignored_answers);
#undef HAS
}

// The balance of each report (ChargePolicy.c piano_charge_balance, charging-policy.md §17.4), under the console's 255 characters: what
// the input brings (the firmware's bus reading: level 2 only), what both packs take, the system by difference at 90 % conversion
// (an estimate), the limit the input is held to (the request, or 0x2029 when lower) and the verdict. With `battery:` the line a
// charging run is judged by: `charging: in 2480 mA at 4720 mV (11.7 W), battery +950 mA at 4300 mV (4.1 W), system ~6.4 W; ...`.
void PianoPower::chargingLine(char *line, size_t size)
{
  const PianoMca &m = fMca;
  const bool level2 = gArgs.level >= 2;
  PianoChargeBalanceIn bi{};
  bi.input_valid = level2 && piano_mca_has(&m, McaBusVoltage) && piano_mca_has(&m, McaBusCurrent) ? 1 : 0;
  if (bi.input_valid) {
    bi.bus_mv = m.value[McaBusVoltage] / 1000;
    bi.ibus_ma = m.value[McaBusCurrent] / 1000;
  }
  const int32_t asked = level2 && piano_mca_has(&m, McaIcl) ? m.value[McaIcl] : -1;
  const int32_t aicl = level2 && piano_mca_has(&m, McaAiclStatus) ? m.value[McaAiclStatus] : -1;
  bi.limit_ma = asked > 0 ? asked : 0;
  if (aicl >= 100 && (bi.limit_ma <= 0 || aicl < bi.limit_ma)) bi.limit_ma = aicl;
  bi.battery_valid = fBattery.ok && fBattery.packs == 2 ? 1 : 0;
  bi.vbat_mv = fBattery.voltageMv;
  bi.ibat_ma = fBattery.currentMa;
  PianoChargeBalance b;
  piano_charge_balance(&bi, &b);
  // watts with one decimal, signs kept (integers only: the kernel has no floating point here)
  auto w = [](int32_t mw, char *out, size_t n) {
    const int32_t a = mw < 0 ? -mw : mw;
    snprintf(out, n, "%s%d.%d", mw < 0 ? "-" : "", int(a / 1000), int(a % 1000 / 100));
  };
  char in[16], bat[16], sys[16], restart[40] = "";
  w(b.in_mw, in, sizeof in);
  w(b.bat_mw, bat, sizeof bat);
  w(b.sys_mw, sys, sizeof sys);
  if (fPolicyOn && fLink.cfg.kick) snprintf(restart, sizeof restart, "; restarts %u", unsigned(fLink.st.kick_count));
  char state[200] = "";
  if (fWdog.located && fWdog.last.chgrOk)
    snprintf(state, sizeof state, "; CHGR state %u (%s), enable command %#04x, cfg2 %#04x%s%s", fWdog.last.state(),
             chargerStateName(fWdog.last.state()), fWdog.last.chgrCmd[2], fWdog.last.chgrCfg[1], fChgenWhy[0] ? "; chgen: " : "",
             fChgenWhy);
  if (!level2)
    snprintf(line, size, "charging: in ? (level 1: no bus reading without the DSP), battery %+d mA at %d mV (%s W); %s%s; wdog pets %u, "
             "chgen sets %u, pulses %u",
             bi.ibat_ma, bi.vbat_mv, bat, !bi.battery_valid ? "no battery reading" : bi.ibat_ma >= 50 ? "charging"
                                                                     : bi.ibat_ma <= -50 ? "draining" : "not charging", state,
             fWdog.pets, fChgEn.sets, fChgEn.pulses);
  else if (!bi.input_valid)
    snprintf(line, size, "charging: in ? (no bus reading yet), battery %+d mA at %d mV (%s W); %s%s", bi.ibat_ma, bi.vbat_mv, bat,
             piano_charge_balance_name(b.verdict), restart);
  else
    snprintf(line, size, "charging: in %d mA at %d mV (%s W), battery %+d mA at %d mV (%s W), system ~%s W; limit %d asked, 0x2029 %d, "
             "enable %d; %s%s", bi.ibus_ma, bi.bus_mv, in, bi.ibat_ma, bi.vbat_mv, bat, sys, asked, aicl,
             piano_mca_has(&m, McaChargeEnable) ? m.value[McaChargeEnable] : -1, piano_charge_balance_name(b.verdict), restart);
}

void PianoPower::logPolicy(const LinkOutcome &o, uint64_t now)
{
  const uint64_t t = (now - fStartMs) / 1000;
  const PianoChargeInput &in = fLink.in;
  const PianoChargeConfig &c = fLink.cfg;
  if (o.waitingPd) note("policy: waiting for msm/adsp/charger_pd to report up: no policy write before it");
  if (o.waitingBoard) note("policy: waiting for the board configuration to be taken (or given up) before the first policy write");
  const uint32_t e = o.events;
  if (e & PIANO_CHG_EV_GENERATION) note("policy: charger generation %u: the firmware is on its defaults, everything is sent again", in.generation);
  if (e & PIANO_CHG_EV_WAKE) note("policy: wake %u: the codec is relinked and everything is sent again", in.wakes);
  if (e & PIANO_CHG_EV_ATTACH) {
    char rp[40] = "";
    if (in.valid & PIANO_CHG_IN_TYPEC) snprintf(rp, sizeof rp, ", Type-C Rp %u mA", in.rp_ma);
    note("policy: a source is attached: bus %d mV, type %s%s", in.bus_mv, (in.valid & PIANO_CHG_IN_TYPE) ? piano_mca_type_name(in.type) : "?", rp);
  }
  if (e & PIANO_CHG_EV_TYPE) note("policy: the source's type is now %s (%d)", piano_mca_type_name(in.type), in.type);
  if ((e & PIANO_CHG_EV_DETACH) && !fLink.plan.own_bus)
    note("policy: the source is gone: restoring firmware current limits (100 mA input, 500 mA charge) where written; %s",
         fLink.st.hold ? "health inhibit stays active" : "any stop of ours is released");
  // piano-power-own-bus=1: the decisions that took the bus as our own boost's, once per change
  if (o.decided && (fLink.plan.own_bus != 0) != fOwnBusLogged) {
    fOwnBusLogged = fLink.plan.own_bus != 0;
    if (fOwnBusLogged)
      note("policy: the bus is our own (%s; bus %d mV): no source for the policy, decided as nothing attached, nothing raised "
           "[PianoOwnBusGuardV1]", piano_contract_status_fresh(&fContract, nowMs()) ? "UCSI: we are the provider" : "the PMIC: a sink's Rd, no Rp",
           (in.valid & PIANO_CHG_IN_BUS) ? in.bus_mv : -1);
    else
      note("policy: our own bus is gone: the bus is decided as a source again [PianoOwnBusGuardV1]");
  }
  if (e & PIANO_CHG_EV_HV_ASKED) note("policy: asking the PD source for 9 V (%s)", fLink.st.hv_pps ? "its PPS APDO" : "its fixed 9 V PDO");
  if (e & PIANO_CHG_EV_HV_ON) note("policy: the bus is at %d mV: 9 V on", in.bus_mv);
  if (e & PIANO_CHG_EV_HV_BLOCKED) note("policy: 9 V not reached, lost or refused: 5 V until the source is detached");
  if (e & PIANO_CHG_EV_HV_RETRY)
    note("policy: 9 V lost or not reached (%u in a row): asked again in %u s", fLink.st.hv_fails,
         unsigned((fLink.st.hv_backoff_until_ms > in.now_ms ? fLink.st.hv_backoff_until_ms - in.now_ms : 0) / 1000));
  if (e & PIANO_CHG_EV_LIMIT_STOP)
    note("policy: battery health: %d %% reached the stop (%u %%): charging stops (0x2003 = 0)", in.soc_max_pct, c.stop_pct);
  if (e & PIANO_CHG_EV_LIMIT_RESUME)
    note("policy: battery health: %d %% is down to the resume (%u %%): charging resumes", in.soc_max_pct, c.resume_pct);
  if (e & PIANO_CHG_EV_HOT) note("policy: the battery is at 55 C or more: charging stops until below 53 C");
  if (e & PIANO_CHG_EV_COLD) note("policy: the battery is below -9 C: charging stops until -7 C");
  if (e & PIANO_CHG_EV_SOC_LOST)
    note("policy: PianoBuck5VStaleV1: no fresh dual-gauge SOC; hold %u, charge vote %u, off reason %u",
         fLink.st.hold, fLink.plan.charge, fLink.plan.why_off);
  if (e & PIANO_CHG_EV_STOP_LEAK)
    note("policy: WARNING: 0x2003 reads 0 a minute after the stop and the packs still take %d mA: the bit does not stop charging "
         "here; turn piano-power-health off and report", in.ibat_ma);
  if (e & PIANO_CHG_EV_FW_DISABLED) note("policy: the firmware itself has charging disabled (0x2003 reads 0): not overridden");
  if (e & PIANO_CHG_EV_GAVE_UP) note("policy: a write refused 3 times in a row: left until the next attach, wake or generation");
  if (e & PIANO_CHG_EV_READBACK) note("policy: a value the firmware took 3 times reads back otherwise: left alone");
  if (e & PIANO_CHG_EV_REFUSED) note("policy: a computed write outside the policy's allowlist (a bug): not planned");
  if (e & PIANO_CHG_EV_WEDGE_RESYNC)
    note("policy: the firmware sees no source while the Type-C block sees one (Ubuntu #18): the codec is relinked");
  if (e & PIANO_CHG_EV_WEDGED) note("policy: WARNING: still no firmware source after two relinks; retrying with backoff");
  if (e & PIANO_CHG_EV_SLEEP) note("policy: the sleep handover began");
  if (e & PIANO_CHG_EV_RP_DISTRUST)
    note("policy: the Rp limit is not trusted on this attachment (the bus sagged below 4.5 V under it): the class rows");
  if (e & PIANO_CHG_EV_NTC_APART)
    note("policy: the battery thermistor (%d C) and the packs (%d C) are more than 10 C apart: the packs count", whole(in.t_ntc_dc),
         whole(in.t_warm_dc));
  if (e & PIANO_CHG_EV_CONN_HOT)
    note("policy: the connector is over-heated (%d / %d C): charging off and the input limit 100 mA until it reads below 55 C",
         (in.valid & PIANO_CHG_IN_CONN1) ? whole(in.t_conn1_dc) : -99, (in.valid & PIANO_CHG_IN_CONN2) ? whole(in.t_conn2_dc) : -99);
  if (e & PIANO_CHG_EV_CONN_COOL) note("policy: the connector reads below 55 C again: charging resumes, the input limit follows the source");
  // the stepped Rp limit (ChargePolicy.c ramp(), charging-policy.md §15): every step, every step back, each wait reason once a step
  const PianoChargePlan &pl = fLink.plan;
  static const char *const kBack[] = {"?", "the bus sagged below 4.5 V under it", "the source went within 30 s of the step",
                                      "the firmware refused the step three times"};
  static const char *const kWait[] = {"not stepping", "writing", "holding", "VBUS has insufficient headroom for the next step",
                                      "no bus current reading", "the input is not used up", "at the target", "cooling before a guarded retry"};
  if (e & PIANO_CHG_EV_RAMP_BACK)
    note("policy: input steps: back from %u mA: %s (bus %d mV); ceiling %u mA, guarded retry after %u s", pl.ramp_back_from_ma,
         kBack[pl.ramp_back_why < 4 ? pl.ramp_back_why : 0], pl.ramp_back_mv, pl.ramp_ceiling_ma, PIANO_CHG_RAMP_RETRY_MS / 1000);
  // the limit the input was measured against: the step, or the firmware's own (0x2029) settled below it
  char used[48] = "";
  if (pl.ramp_used_ma && pl.ramp_used_ma != (e & PIANO_CHG_EV_RAMP_STEP ? pl.ramp_from_ma : pl.ramp_ma))
    snprintf(used, sizeof used, " (the firmware's own limit 0x2029 %u mA)", pl.ramp_used_ma);
  if (e & PIANO_CHG_EV_RAMP_STEP)
    note("policy: input steps: up %u -> %u mA (towards %u mA): it held %d mV with %d mA taken%s", pl.ramp_from_ma, pl.ramp_ma,
         pl.ramp_target_ma, in.bus_mv, (in.valid & PIANO_CHG_IN_IBUS) ? in.ibus_ma : -1, used);
  if (e & PIANO_CHG_EV_RAMP_WAIT) {
    char ceiling[40] = "";
    if (pl.ramp_ceiling_ma) snprintf(ceiling, sizeof ceiling, ", temporary ceiling %u mA", pl.ramp_ceiling_ma);
    note("policy: input steps: at %u mA (towards %u mA%s): %s%s; bus %d mV, %d mA", pl.ramp_ma, pl.ramp_target_ma, ceiling,
         kWait[pl.ramp_wait < 8 ? pl.ramp_wait : 0], pl.ramp_wait == PIANO_CHG_RAMP_NOT_USED ? used : "", in.bus_mv,
         (in.valid & PIANO_CHG_IN_IBUS) ? in.ibus_ma : -1);
  }
  // the charging restart (ChargePolicy.c kick(), charging-policy.md §17)
  const uint32_t k = o.decided ? pl.kick_events : 0;   // a decision's own (the plan stays until the next one)
  if ((k & PIANO_CHG_KICK_EV_START) && fLink.st.recover_5v)
    note("policy: charging restart %u of 3: the charger chip reads idle (0x2001 = %d) for %u s with charging on (bus %d mV %d mA, both "
         "packs %d mA): 0x2003 = 0, then 1", pl.kick_count, in.chgr_status, PIANO_CHG_PMIC_IDLE_MS / 1000, in.bus_mv, in.ibus_ma,
         pl.kick_ibat_ma);
  else if (k & PIANO_CHG_KICK_EV_START)
    note("policy: charging restart %u of 3: both packs at %d mA for 20 s or more while the input has %d mA to spare (bus %d mV %d mA, "
         "limit %d, 0x2029 %d), %d %%, %d mV, %d.%d C: 0x2003 = 0, then 1", pl.kick_count, pl.kick_ibat_ma, pl.kick_spare_ma, in.bus_mv,
         in.ibus_ma, in.icl_ma, (in.valid & PIANO_CHG_IN_AICL) ? in.aicl_ma : -1, in.soc_max_pct, in.vbat_max_mv, in.t_warm_dc / 10,
         (in.t_warm_dc < 0 ? -in.t_warm_dc : in.t_warm_dc) % 10);
  if (k & PIANO_CHG_KICK_EV_RESUMED)
    note("policy: charging restart %u: 0x2003 = 1 taken again; the charge current (%u mA) is sent again; the first battery reading "
         "15 s on judges it", pl.kick_count, pl.fcc_ma);
  if (k & PIANO_CHG_KICK_EV_CHARGING)
    note("policy: charging restart %u: the packs take %+d mA now: CHARGING again", pl.kick_count, pl.kick_ibat_ma);
  if (k & PIANO_CHG_KICK_EV_NONE)
    note("policy: charging restart %u: the packs at %+d mA: no change%s", pl.kick_count, pl.kick_ibat_ma,
         k & PIANO_CHG_KICK_EV_GAVE_UP ? "; three without charging: none more until the next attach, wake or charger generation" : "");
  if (k & PIANO_CHG_KICK_EV_ABANDONED)
    note("policy: charging restart %u: a write of it was not through within a minute: given up (0x2003 = 1 stays planned until taken)",
         pl.kick_count);
  for (unsigned i = 0; i < o.readbacks; ++i) {
    const LinkReadback &r = o.readback[i];
    const bool volt = r.property == PIANO_MCA_PD_FIXED || r.property == PIANO_MCA_PPS;
    if (!r.readable)
      note("policy: %s (%#x) = %u: not readable on the cycle after the write", piano_mca_property_name(r.property), r.property, r.written);
    else if (volt)
      note("policy: the bus reads %d mV after the %s request (%#x): %s", r.read, r.property == PIANO_MCA_PPS || r.written == 9000 ? "9 V" : "5 V",
           r.written, r.agrees ? "as asked" : "NOT as asked (the policy blocks 9 V if it stays so)");
    else
      note("policy: %s (%#x) reads %d after the write of %u: %s", piano_mca_property_name(r.property), r.property, r.read, r.written,
           r.agrees ? "as written" : "NOT as written (written again after a second such read)");
  }
  if (o.refused)
    note("policy: the codec's allowlist refused %s (%#x) = %u (%u so far): not sent", piano_mca_property_name(o.refusedProperty),
         o.refusedProperty, o.refusedValue, fLink.refusedTotal);
  if (o.full) note("policy: the codec's queue is full: %u writes are planned again later", o.full);
  if (o.planChanged) {
    char line[400];
    policyLine(line, sizeof line);
    note("[%llus] %s", t, line);
  }
}

// PianoKeyboard's piano-keyboard-hall for the wake-on-plug rule (PianoKeyboard.cpp: 0 closed, 1 open): -1 unknown - no service
// (the kext is inert without piano-keyboard) or no property. Read on the attach edge only, so the lookup is not cached.
static int coverHall()
{
  int lid = -1;
  OSDictionary *match = IOService::serviceMatching("PianoKeyboard");
  if (!match) return lid;
  IOService *kb = IOService::copyMatchingService(match);
  match->release();
  if (!kb) return lid;
  OSObject *o = kb->copyProperty("piano-keyboard-hall");
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
    const unsigned v = n->unsigned32BitValue();
    lid = v <= 1u ? int(v) : -1;
  }
  OSSafeReleaseNULL(o);
  kb->release();
  return lid;
}

// External power arrived while the system is going to sleep: the kernel will not see it as a change, so the sleep is cancelled
// (WakeOnPlug.h, wopCancelsSleep). A cancelled sleep is a full wake with the display on. Any of the three attach edges asks.
void PianoPower::plugAtSleepEntry(const char *edge)
{
  pianopower::WopEntryInput in;
  in.request = fHandover.snapshot();
  if (!fPolicyOn || !(in.request & 1u)) return;   // without the policy there is no handover, so no attachedBeforeSleep
  in.gate = __atomic_load_n(&gWakeOnPlug, __ATOMIC_ACQUIRE) != 0;
  in.shutdown = fShutdownSeen || __atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE) != 0;
  in.attachedBeforeSleep = fWopAttachedBeforeSleep;
  in.lid = coverHall();
  if (!pianopower::wopCancelsSleep(in, &fWopEntryAsked)) return;
  const IOReturn r = pianopower::cancelSystemSleep("PianoPower", "external power arrived on the way into sleep");
  note("wake-on-plug: external power arrived on the way into sleep (%s): sleep cancel %s (%#x)", edge,
       r == kIOReturnSuccess ? "taken" : "refused", unsigned(r));
}

void PianoPower::wakeOnPlug(int edge)
{
  if (edge != pianopower::kWopEdgeNone) plugAtSleepEntry(pianopower::wopEdgeName(edge));
  pianopower::WopInput in;
  in.gate = __atomic_load_n(&gWakeOnPlug, __ATOMIC_ACQUIRE) != 0;
  in.edge = edge;
  in.awake = !(fHandover.snapshot() & 1u) && !fSleepReports.quiet && !fShutdownSeen &&
             __atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE) == 0;   // asleep: the wake mask of piano-sleep-wake bit 4 does it
  in.attachedBeforeSleep = fWopAttachedBeforeSleep;
  pianodark::Block *blk = fDark.block();
  in.display = blk && pianodark::valid(blk) ? (pianodark::load(blk->dark) ? 1 : 0) : -1;
  in.lid = coverHall();
  in.nowMs = sessionTimeMs();  // The 10 s display request limit spans suspend.
  const char *why = pianopower::wopDecide(in, &fWop);
  if (!why) {
    if (in.gate && edge != pianopower::kWopEdgeNone && in.awake && in.display == 1 && in.lid != 0 &&
        in.attachedBeforeSleep) {
      note("wake-on-plug: display wake suppressed (%s after wake; the source was already attached before sleep)",
           pianopower::wopEdgeName(edge));
    } else if (in.gate && edge != pianopower::kWopEdgeNone && in.awake && !blk && !fWopDisplayLogged) {
      fWopDisplayLogged = true;
      note("wake-on-plug: no dark-idle block from NativeGopDisplay: the display state is unknown, so an attach does not wake");
    }
    return;
  }
  if (IOPMrootDomain *root = getPMRootDomain()) {
    root->requestUserActive(this, why);
    note("power: wake-on-plug: display wake requested (%s)", why);
  }
}

// One pass of the policy: the gates and the decision in ChargeLink.h; here the inputs only this side has (the port, PianoThermal),
// the codec's relink, the assertion, and the sleep and shutdown acknowledgements.
void PianoPower::stepPolicy(uint64_t now)
{
  if (!fPolicyOn || fPolicyEnded) return;
  applyChargeRequest(now);
  const uint32_t sleepRequest = fHandover.snapshot();
  const bool downAsk = __atomic_load_n(&fShutdownAsk, __ATOMIC_ACQUIRE) != 0;
  if (fHandover.update(sleepRequest, now)) {
    if (fHandover.active()) {
      // A wake resync makes ChargePolicy and the connector plan report the still-attached source as a fresh attach.
      // Remember the physical attachment instead; only a real detach below makes a later attach a plug again.
      fWopAttachedBeforeSleep = fLink.st.attached != 0 || fWopPlanConsumer;
      if (gCpSess) gCpSess->nextMs = now;
      note("policy: system sleep: handing the charger over (the class's 5 V limits%s), at most 2 s",
           fLink.cfg.limit ? ", charging stopped for the sleep below the limit" : "");
    } else {
      fHistory.resume(sessionTimeMs());
      const char *why = piano_s2idle_reason_name(piano_s2idle_last_reason());
      if (!strcmp(why, "usb")) fLink.plugged();   // external power came or went
      note("policy: awake again (wake %u, %s)", sleepRequest >> 1, why);
    }
  }
  if (downAsk && !fShutdownSeen) {
    fShutdownSeen = true;
    fShutdownUntil = now + 10000;
    if (gCpSess) gCpSess->nextMs = now;
    note("policy: shutdown or restart: handing the source back at 5 V with charge protection, at most 10 s");
  }
  const bool reachable = fChannel && fWasUp;
  LinkView v;
  v.nowMs = now;
  uint32_t ups = 0;
  v.chargerPdUp = reachable && piano_qrtr_charger_pd(&ups) == SERVREG_STATE_UP;
  if (v.chargerPdUp && (!fPdWasUp || ups != fPdUpsSeen)) fPdUpMs = now;   // up now, or up again since (a DSP restart)
  fPdWasUp = v.chargerPdUp;
  fPdUpsSeen = ups;
  v.chargerPdUpMs = fPdUpMs;
  v.packs = fPack;
  v.packsFresh = fGauges && fPackMs && now >= fPackMs && now - fPackMs <= 45000;
  v.packsMs = fPackMs;
  v.heat = &fHeat;
  v.wakes = sleepRequest >> 1;
  v.willSleep = fHandover.active();
  v.shutdown = fShutdownSeen;
  v.contract = &fContract;
  v.mippsBusy = gMippsActive || piano_mipps_cleanup_pending(&gMipps);
  v.mippsCurrent = mippsExchangeCurrent();
  v.mippsFailed = buckStandardCurrent(now);
  // The pump can take the 5 V session first.
  v.cpFirst = gCpFirst && gCpSess && gCpHook;
  v.cpReserve = gCpSess && gCpHook && gCpSess->plan.reserve;
  if (piano_charge_pump(&fLink.cfg) && gCpSess && gCpHook &&
      gCpSess->st.state == PIANO_CPS_IDLE && !piano_cp_waits(&gCpSess->st)) {
    // Give the pump its first admission pass at 5 V, including the short wake safety settle.
    const bool settling = gCpSess->st.was_awake && now < gCpSess->st.awake_since_ms + PIANO_CPS_WAKE_SETTLE_MS;
    const bool firstProof = !gCpSess->proved && !(fLink.in.valid & PIANO_CHG_IN_PD_AUTH) && ChargeLink::pdAuthenticated(fMca, v.mippsCurrent);
    const bool firstStandard = !gCpSess->proved && v.mippsFailed && !(fLink.in.valid & PIANO_CHG_IN_PD_STANDARD) &&
                               CpMcaObservation::offersPps(fMca, fContract);
    if (firstProof || firstStandard) gCpSess->nextMs = now;
    v.cpFirst |= gCpSess->attachMs != fLink.st.attach_ms || settling || firstProof || firstStandard || cpMcaAuthPending(now);
  }
  if (gCpSess && (gCpSess->plan.out.req_valid & PIANO_CP_REQ_BUCK)) {
    v.cpBuckOwned = true;
    v.cpBuckIclMa = uint16_t(gCpSess->plan.out.buck_icl_ma);
    v.cpBuckFccMa = uint16_t(gCpSess->plan.out.buck_fcc_ma);
    v.cpBuckFvMv = uint16_t(gCpSess->plan.out.buck_fv_mv);
  }
  v.mippsPending = cpMcaAuthPending(now) || mippsFirstTurn(now);
  PortState port;
  piano_board_temps board;
  piano_skin_temps skin{};
  const pianodark::Block *dark = fDark.block();
  v.displayDark = dark && pianodark::valid(dark) && pianodark::load(dark->dark);
  if (reachable && fSpmi && fCharger.found && (now >= fCablePoll || fLink.due(fMca, v))) {
    port = readPort(gIo, fCharger);
    v.port = &port;
    fCablePoll = now + 1000;
  }
  if (reachable && fLink.cableRestart(fMca, fContract, v.port)) {
    if (gCpSess) {
      // A replug can fit between pump polls. Its next physical sink is a new attach
      // even when both samples showed Rp. A timed codec retry keeps this latch.
      gCpSess->wasAttached = false;
      gCpSess->nextMs = now;
      gCpSess->revokedAuthMs = now;
    }
    relinkMca(now, "physical cable change");
    ++fRelinks;
    v.mippsCurrent = v.mippsFailed = false;
  }
  if (reachable && fLink.due(fMca, v)) {
    if (!v.port && fSpmi && fCharger.found) {
      port = readPort(gIo, fCharger);
      v.port = &port;
    }
    if ((!fHandover.active() && !fShutdownSeen) ||
        (!fHandover.acked() && (!fSafetyMs || now - fSafetyMs > 8000)))
      sampleSafety(now);
    // During handover the worker skips general safety sampling until the cached read approaches its 10 s expiry.
    // A fresh post-guard CTRL2 observation also counts as fresh pump-off evidence.
    const bool cpProvedOff = gCpSess && gCpSess->drv.stop_proven && gCpSess->drv.ctrl2_valid &&
                             !gCpSess->drv.switching && now >= gCpSess->sys.now_ms && now - gCpSess->sys.now_ms <= 1500;
    v.safetyFresh = (fSafetyMs && now >= fSafetyMs && now - fSafetyMs <= 10000) || cpProvedOff;
    v.cpOff = (cpProvedOff || (((fSafetyValid & 1) || fCpCtrlHeld) && !(fCpCtrl & PIANO_CP_CHG_EN))) &&
              !(gCpSess && (gCpSess->plan.owns_volt || gCpSess->plan.handback)) &&
              !(gCpHook && gCpHook->stopPending());
    v.dtpt = fAlerts.active();
    if (boardTemps(board, now)) v.board = &board;
    heatOthers(board, v.board != nullptr, 0, now);
    if (fThermal && fLink.cfg.hv) {
      skin.version = PIANO_SKIN_TEMPS_VERSION;
      if (fThermal->callPlatformFunction("piano-thermal-skin-temps", false, &skin, nullptr, nullptr, nullptr) == kIOReturnSuccess)
        v.skin = &skin;
    }
    if (v.board && (board.valid & (1u << PIANO_BOARD_TEMP_CHARGER)) && v.chargerPdUp && !ChargeLink::chargerReadingCounts(v) &&
        fPdUpMs != fChargerEarlyNotedMs) {
      fChargerEarlyNotedMs = fPdUpMs;
      note("policy: the charger thermistor's reading (%d C) was taken %u ms before charger_pd came up: not used until a reading after "
           "it (the DSP firmware's pin)", int(board.milli_c[PIANO_BOARD_TEMP_CHARGER] / 1000),
           unsigned(board.age_ms[PIANO_BOARD_TEMP_CHARGER] > now - fPdUpMs ? board.age_ms[PIANO_BOARD_TEMP_CHARGER] - (now - fPdUpMs) : 0));
    }
  }
  LinkOutcome o;
  if (reachable) fLink.step(fMca, v, o);
  else o.handoverReady = !fLink.st.disabled && !fLink.st.pending && !(fLink.cfg.writes && fLink.cfg.limit);
  recordCharge(v, o);
  if (fLink.in.physical_detach || (o.events & PIANO_CHG_EV_DETACH)) fWopAttachedBeforeSleep = false;
  if (o.events & PIANO_CHG_EV_ATTACH) wakeOnPlug(pianopower::kWopEdgeSource);   // owner UX 12-01: the source attach edge (WakeOnPlug.h)
  // chg-events (2026-12-01): the pump session evaluates on the attach/detach edge, not on its next idle tick. serviceCp's
  // sessionDue samples runCpSession every 1000 ms while idle (its own nextMs re-arm), so the pump start, and the prompt stop
  // on an unplug, waited up to 1 s behind the decision; the deliberate safety gates stay (PIANO_CPS_WAKE_SETTLE_MS 3 s,
  // ChargePumpSession.h; the session's own nextMs).
  if (gCpSess && (o.events & (PIANO_CHG_EV_ATTACH | PIANO_CHG_EV_DETACH))) gCpSess->nextMs = now;
  if (o.decided) {
    const bool detached = fLink.in.physical_detach != 0;
    const bool stale = !detached && !(fLink.in.valid & PIANO_CHG_IN_BUS);
    const uint8_t state = (detached ? 4 : stale ? 2 : 0) | fContract.quarantined;
    if (fCableState != state) {
      fCableState = state;
      note("charge-link: %s quarantine=%u Rp=%u mA ICL=%u mA",
           detached ? "detach" : stale ? "stale link" : "live link",
           fContract.quarantined, fLink.in.rp_ma, fLink.plan.icl_ma);
    }
    if ((o.events & PIANO_CHG_EV_DETACH) && v.port && v.port->ok && !v.port->sourceSeen &&
        piano_contract_restart_quarantine(&fContract)) {
      fContractRefresh = now;
    }
    publishCharge(now, v.board);
    if (gArgs.ps) publishBattery((now - fStartMs) / 1000, v.port);
  }
  if (o.decided || o.waitingPd || o.waitingBoard || o.refused || o.full) logPolicy(o, now);
  if (o.resync) {
    const bool wake = o.events & PIANO_CHG_EV_WAKE;   // the clients start again too: they wait for the charger, as at the start
    relinkMca(now, wake ? "after the wake" : "the firmware lost the source (#18)");
    fRelinks += !wake;
  }
  setHold(reachable && fLink.hold && !fShutdownSeen);
  keepAwake(this, reachable && fLink.keepAwake() && !fShutdownSeen);
  if (gCpSess && !gCpSess->plan.sleep_ready) o.handoverReady = false;   // the pump session holds the source or the pump
  if (gCpHook && gCpHook->stopPending()) o.handoverReady = false;
  if (pianopen::penPowerDirty()) o.handoverReady = false;   // the pen boost off and the OVP gate back before the freeze
  if (!gSourcePower.gate.safeForSleep() && (fShutdownSeen || fHandover.active())) {
    o.handoverReady = false;
    if (fHandover.active() && !fHandover.acked() && now >= fHandover.deadline() &&
        pianopower::cancelSystemSleep("PianoPower", "SC8541 reverse VBUS isolation unverified") != kIOReturnSuccess)
      note("SC8541 reverse VBUS: sleep cancellation refused while isolation is unverified");
  }
  if (gMippsActive || piano_mipps_cleanup_pending(&gMipps)) o.handoverReady = false;   // MiPPS runs or owes its 0x21002 = 0
  if (fLink.cfg.writes && ((fHandover.active() && !fHandover.acked()) || (fShutdownSeen && !fPolicyEnded)) && !o.handoverReady) {
    if (!fMca.queued && !fMca.in_flight && fCycleDue > now + 200) fCycleDue = now + 200;
    if (fLink.cfg.hv_caps && fHandover.active() && !fHandover.acked() &&
        gSourcePower.gate.safeForSleep() && now >= fHandover.deadline() &&
        pianopower::cancelSystemSleep("PianoPower", "charge handover unverified") != kIOReturnSuccess)
      note("policy: sleep cancellation refused while charge handover is unverified");
  }
  if (fHandover.takeAck(o.handoverReady, now)) {
    piano_adsp_sleep_monitor();
    acknowledgeSetPowerState();
    if (!o.handoverReady) {
      fHandoverFault = true;
      setProperty("PianoChargeHandoverFault", true);
      note("buck: handover pending=1 fault=timeout recovery=required");
    }
    note("policy: sleep handover %s: acknowledged", o.handoverReady ? "done" : "not complete after 2 s");
  }
  if (fShutdownSeen && (o.handoverReady || now >= fShutdownUntil)) {
    note("policy: shutdown handover %s; the policy stops", o.handoverReady ? "done" : "not complete after 10 s");
    setHold(false);
    if (fHoldId) {
      if (IOPMrootDomain *root = getPMRootDomain()) root->releasePMAssertion(fHoldId);
      fHoldId = 0;
    }
    if (!o.handoverReady) {fHandoverFault = true; setProperty("PianoChargeHandoverFault", true);}
    fPolicyEnded = true;
    __atomic_store_n(&fShutdownDone, 1u, __ATOMIC_RELEASE);
  }
}

void PianoPower::darkChanged(void *self)
{
  PianoPower *p = static_cast<PianoPower *>(self);
  switch (p->fDark.next()) {
  case pianodark::Action::enter:
    if (!p->fDark.enterBegin()) break;
    __atomic_store_n(&p->fDarkOn, 1u, __ATOMIC_RELEASE);
    if (!p->fDark.enterEnd()) {
      __atomic_store_n(&p->fDarkOn, 0u, __ATOMIC_RELEASE);
      p->fDark.leaveDone();
      break;
    }
    p->fDark.did("dark: the policy thread's floor %u ms (lit 200 ms)", pianodark::kChargerMs);
    break;
  case pianodark::Action::leave:
    __atomic_store_n(&p->fDarkOn, 0u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)p);   // the wait in progress ends: the next one is at most 200 ms
    p->fDark.leaveDone();
    p->fDark.did("lit: the policy thread's floor 200 ms");
    break;
  case pianodark::Action::none: break;
  }
  p->fDark.value(pianodark::chargerFloorMs(200, __atomic_load_n(&p->fDarkOn, __ATOMIC_ACQUIRE) != 0));
}

void PianoPower::run()
{
  fStartMs = nowMs();
  fDark.start(pianodark::kSlotCharger, &PianoPower::darkChanged, this);   // piano-dark-idle bit 3 (machdep.piano_dark_idle)
  if (!probeSpmi()) note("continuing without the SPMI view");
  if (fSpmi) {
    startWdog();
    surveyChargerBlocks();
  }
  surveyAdsp();
  probeGauges();
  probeCp();
  if (gArgs.level >= 2 && gArgs.mipps) mippsLoadKeys();
  else setProperty("PianoMipps", gMippsText);
  // Vendor proof is awaited only where it can come: from the keys, or from the pump session's own fresh look at the source. Without
  // either, plain PD and PPS stand on their contract.
  if (!gMippsKeys.count && !(gCpSess && gCpHook)) gArgs.mipps = false;
  if (gArgs.level >= 2) startCharger();
  report();
  uint64_t reportDue = nowMs() + uint64_t(gArgs.period) * 1000;
  stage(5, "reporting");
  for (;;) {
    uint64_t now = nowMs();
    WdogWrite pet;
    if (fWdog.petIfDue(gWriter, now, &pet) && !pet.ok) wdogWriteLine("pet", pet);
    ChgEnWrite pulseOn;
    if (fChgEn.restoreIfDue(gIo, gWriter, now, &pulseOn)) chgenWriteLine((now - fStartMs) / 1000, pulseOn);
    if (fSleepReports.chargerWatchRuns(fCx.located)) {
      // the 2 s watch of the charger's state (ChargerFix.h), each tick also the recovery's turn; the recovery's own deadlines
      CxTransition x;
      const uint32_t ticks = fWatch.ticks;
      if (fWatch.tick(gIo, fCx, now, &x)) watchLine(x);
      if (fWatch.ticks != ticks || (fFix.nextDue() && now >= fFix.nextDue())) fixPoll(now);
    }
    serviceMca(now);
    serviceMipps(now);
    serviceCp(now);
    PianoUsbcObservation observed = piano_usbc_observe(&fContract, fPolicyOn,
        gArgs.ucsi && fWasUp && !fQuiet.raised, now);
    if (observed.ready && fLink.cfg.own_bus) observed.host_flags |= PIANO_USBC_HOST_OWN_BUS_GUARD;
    if (observed.ready && fMca.board_done == 7) observed.host_flags |= PIANO_USBC_HOST_BOARD_ACKED;
    if (gArgs.sourceLease) {
      // The permit needs the PMIC's Type-C block (FirmwareSource.h); the SC8541 bus only for our own reverse gate.
      if (observed.ready && fSpmi && fCharger.found) observed.host_flags |= PIANO_USBC_HOST_SOURCE_LEASE;
      // G3 (P7): the cross-driver settle acknowledgement. PianoUsbHost holds a source lease ticket only while this flag
      // is fresh — the same settled-and-not-forward condition the reverse gate requires before it arms the boost.
      if (observed.ready && chargingSettled()) observed.host_flags |= PIANO_USBC_HOST_POWER_SETTLED;
      observed.source_retired = gSourcePower.retired;
      if (observed.generation == gSourcePower.generation && fMca.links == gSourcePower.link) {
        observed.source_ticket = gSourcePower.permit;
        observed.source_expires_ms = gSourcePower.expires;
      }
    }
    piano_usbc_relay_observe(&observed);
    // The built-in contract observer exclusively owns UCSI while policy is on.
    // Otherwise the legacy relay is ready after link/quiet/probe completion.
    if (fChannel)
      piano_usbc_relay_step(fChannel, !fPolicyOn && fWasUp && !fQuiet.raised && fMca.ucsi != 1 && fMca.ucsi != 2, fMca.links, this);
    // wake-on-plug (owner UX 2026-12-01, WakeOnPlug.h): the connector plan's own connected edge with power known as ours-the-
    // consumer: the attach edge the built-in policy does not have (piano-power-policy=0). When both edges exist for one plug,
    // the 10 s bound leaves the single request; a detach is never an edge.
    PianoUsbcPlan wopPlan;
    piano_usbc_plan(&wopPlan);
    const bool wopConsumer = pianopower::wopPlanConsumer(wopPlan.valid, wopPlan.connected, wopPlan.power);
    // An invalid/resyncing plan is not a detach. A fresh committed disconnected plan is, and arms the next real attach.
    if (wopPlan.valid && !wopPlan.connected) fWopAttachedBeforeSleep = false;
    if (wopConsumer && !fWopPlanConsumer) wakeOnPlug(pianopower::kWopEdgePlan);
    fWopPlanConsumer = wopConsumer;
    // Between the sleep handover's acknowledgement and the wake: no report (the gauges' I2C idle, docs/power.md 4); after the wake
    // the one that fell due runs at once.
    if (const int q = fSleepReports.update(fPolicyOn, fHandover.active(), fHandover.acked()))
      note("policy: %s", q > 0 ? "reports paused until the wake (no gauge, Type-C or RTC read while the system goes to sleep)"
                               : "reports again (the battery, the port and the RTC read afresh)");
    if (now >= reportDue && !fSleepReports.quiet) {
      report();
      reportDue = now + uint64_t(gArgs.period) * 1000;
    }
    // W-033 A5: the pack gauges every 5 s on this thread (the reference refreshes its cache when older than 5 s), so the
    // pack-derived fields a decision publishes follow a plug or a charge start/stop within one sample and one decision. The
    // check rides this loop's existing passes (200 ms lit, 1 s dark; no deadline added to `next`, so no new wakeup), is quiet
    // while the reports are paused for a sleep (SleepReports::quiet: no gauge I2C on the way to the freeze), and stops when
    // the policy has ended. Publication stays per decision (publishBattery) and the report stays at piano-power-period. All
    // gauge samples (report, fix judge, here) are on this one thread, so fPack/fBattery/fPackMs need no lock.
    if (fGaugeCadence.due(now, fGauges && fPolicyOn && !fPolicyEnded, fSleepReports.quiet)) {
      sampleGauges(gArgs.psFields);
      fGaugeCadence.sampled(nowMs());
    }
    if (fAcRecheckDue && now >= fAcRecheckDue && gArgs.ps && !fSleepReports.quiet) {
      // piano-power-ps-acdebounce: a pending drop's next observation (the port read afresh, as a report does)
      fAcRecheckDue = 0;   // publishBattery sets it again while the drop is still pending
      PortState rp;
      const bool rpHave = fSpmi && fCharger.found;
      if (rpHave) rp = readPort(gIo, fCharger);
      publishBattery((now - fStartMs) / 1000, rpHave && rp.ok ? &rp : nullptr);
    }
    if (fReadyWarnDue && now >= fReadyWarnDue) {
      fReadyWarnDue = 0;
      if (fMca.icl_set == 0 && gArgs.write)
        note("WARNING: 3 minutes into the DSP bring-up no input limit write has taken: the charger may be held at the firmware's "
             "100 mA; reboot (or boot Ubuntu/Android) if the battery drains");
    }
    // Sleep until the next deadline or a message.
    now = nowMs();
    uint64_t next = fSleepReports.quiet ? now + 60000 : reportDue;
    if (fChannel && fWasUp) {
      if (fCycleDue && fCycleDue < next) next = fCycleDue;
      if (fRequestDue && fRequestDue < next) next = fRequestDue;
      if (fPanDue && fPanDue < next) next = fPanDue;
      if (const uint64_t wedge = fLink.wedgeDeadline(); wedge > now && wedge < next) next = wedge;
      // the policy's floor: 200 ms; piano-dark-idle bit 3: 1 s while the display is dark (200 ms during sleep/shutdown handover)
      const bool handoverActive = (fHandover.active() && !fHandover.acked()) || (fShutdownSeen && !fPolicyEnded);
      const uint32_t floorMs = pianodark::chargerFloorMs(200, !handoverActive && __atomic_load_n(&fDarkOn, __ATOMIC_ACQUIRE) != 0);
      if (fPolicyOn && now + floorMs < next) next = now + floorMs;
    }
    if (const uint64_t penDue = pianopen::penPowerDue(fWasUp); penDue && penDue < next) next = penDue;
    if (fReadyWarnDue && fReadyWarnDue < next) next = fReadyWarnDue;
    if (fAcRecheckDue && gArgs.ps && !fSleepReports.quiet && fAcRecheckDue < next) next = fAcRecheckDue;
    if (fWdog.nextDue() && fWdog.nextDue() < next) next = fWdog.nextDue();
    if (fChgEn.nextDue() && fChgEn.nextDue() < next) next = fChgEn.nextDue();
    // The watch and its recovery keep their deadlines through the pause. Only consider them when their work can run.
    const uint64_t watchDue = fSleepReports.chargerWatchDeadline(fCx.located, fWatch.nextDue(),
        gSourcePower.gate.ownsHardware() ? 0 : fFix.nextDue());
    if (watchDue && watchDue < next) next = watchDue;
    if (const uint64_t cpDue = gCpHook && !gSourcePower.gate.ownsHardware() ? gCpHook->nextDeadline() : 0) if (cpDue < next) next = cpDue;
    if (gArgs.reverseVbus && gSourcePower.gate.ownsHardware() && !fHandover.acked() && now + 200 < next) next = now + 200;
    // a ticket outstanding: the permit's 600 ms expiry needs a pass at least every 200 ms (also while the display is dark)
    if (gArgs.sourceLease && gSourcePower.outstanding && !fHandover.acked() && now + 200 < next) next = now + 200;
    if (gCpSess && fPolicyOn && !gSourcePower.gate.ownsHardware() && gCpSess->nextMs && gCpSess->nextMs < next) next = gCpSess->nextMs;
    if (gMippsActive) {const uint64_t w = gMippsWakeMs > now ? gMippsWakeMs : now + 10; if (w < next) next = w;}
    if (fHandover.active() && !fHandover.acked() && fHandover.deadline() < next) next = fHandover.deadline();
    if (fShutdownSeen && !fPolicyEnded && fShutdownUntil < next) next = fShutdownUntil;
    const uint32_t wait = next > now ? uint32_t(next - now < 60000 ? next - now : 60000) : 1;
    assert_wait_timeout((event_t)this, THREAD_UNINT, wait, kMillisecondScale);
    bool pending = __atomic_load_n(&fConfigPending, __ATOMIC_ACQUIRE) || __atomic_load_n(&fLinkChanged, __ATOMIC_ACQUIRE) != 0 || policyAsked() || pianopen::penPowerAsked() || (!fPolicyOn && piano_usbc_relay_pending());
    IOSimpleLockLock(fRingLock);
    pending |= fRingCount != 0 || (fMca.pan_hold && piano_port_route_state(fPanSeq[0]) != PianoRouteWaiting);
    IOSimpleLockUnlock(fRingLock);
    if (pending) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
}
