// SPDX-License-Identifier: BSD-2-Clause-Patent
// The apple80211 requests (docs/drivers/wifi-menu.md section 5, milestones M1/M2): the BSD ioctls SIOCSA80211 / SIOCGA80211 that
// airportd and IO80211.framework send to a Wi-Fi interface (the private evidence notes section 2: the 40-byte
// request, the 27.3 request numbers), their answers' layouts and the handler that answers from PianoWifi's own state: the
// identity, power, channels, scan list, and (when sheng bit 0x100 is enabled) the supplicant association snapshot. Portable:
// no kernel header; the kext (PianoWifi80211.h) gives it copyin/copyout, a scratch buffer and its
// lock, and does what the answer asks for (events, the scan's completion). Host tests: tests/apple80211_host.cpp.
//
// Prior art: UniXNU-sheng package/WifiNet.cpp (our own organisation's, BSD-2-Clause-Patent, UPSTREAM), a raw SIOC[SG]A80211
// binding for iPadOS 24A446's wifid. Its layouts are used here where the 27.3 host analysis agrees and marked where it does not
// say (each struct below says which). Nothing of OpenIntelWireless (GPL) is used.
#pragma once
#include <stdint.h>
#include "WifiHw.h"   // kScanEntriesMax, kSsidMax
#include "WifiAssocSnapshot.h"
#include "WifiRegulatory.h"
#include "WifiProfile.h"
#include "WifiScanRefresh.h"
#include "WifiWmi.h"

namespace pianowifi {
namespace a80211 {

// ---------------------------------------------------------------------------------------------------------- the transport
// _IOW('i', 200, struct apple80211req) and _IOWR('i', 201, ...): 27.3 confirmed (REPORT.md 2.1).
constexpr unsigned long kSiocSA80211 = 0x802869c8UL;
constexpr unsigned long kSiocGA80211 = 0xc02869c9UL;

// The request as the ioctl carries it (64-bit user space): 27.3 confirmed, 40 bytes.
struct Req {
  char name[16];      // the BSD interface ("en2")
  int32_t type;       // the request number below
  int32_t value;      // a small value in or out (some gets answer here when no buffer is given)
  uint32_t length;    // the buffer's length (some answers set it to the length they have)
  uint32_t pad;
  uint64_t data;      // the user-space buffer
};
static_assert(sizeof(Req) == 40, "apple80211req is 40 bytes");
static_assert(__builtin_offsetof(Req, type) == 16 && __builtin_offsetof(Req, value) == 20 &&
              __builtin_offsetof(Req, length) == 24 && __builtin_offsetof(Req, data) == 32, "apple80211req's fields");

// ------------------------------------------------------------------------------------------ the request numbers (27.3)
// Decoded from 27.3's own name table (REPORT.md 2.2); 7, 8, 28, 29, 54 are from sheng's set (unchanged numbers, not re-read).
enum : int32_t {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10,
  kScanResult = 11, kCardCapabilities = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19,
  kAssociate = 20, kAssociateResult = 21, kDisassociate = 22, kStatusDevName = 23, kSupportedChannels = 27, kLocale = 28,
  kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kRsnIe = 46, kCountryCode = 51, kRadioInfo = 54,
  kGuardInterval = 55, kMcs = 57, kRsnConf = 77,
  kPmkCache = 83, kScanReqMultiple = 86, kVirtualIfCreate = 94, kVirtualIfDelete = 95, kVirtualIfRole = 96, kScanCacheClear = 90, kCurrentNetwork = 103, kLinkChangedEventData = 156, kOffloadRsn = 177,
  kMcsVht = 195, kTxNss = 196, kChannelsInfo = 207,
  kHwSupportedChannels = 254, kMaxNssForAp = 259, kLqmConfig = 337, kNss = 353, kScanControl = 360, kCurPmk = 376,
  kLqmSummary = 386,
  kGatewayAddress = 450, kRsnXe = 457, kInfraEnumerated = 512, kHeCapability = 570,
  kSuspendInterface = 606, kAggressiveEdca = 607,
};

// The name of a request for the log (the 27.3 names of the ones above; "?" for the rest, which the log gives by number).
inline const char *requestName(int32_t type)
{
  switch (type) {
  case kSsid: return "SSID";
  case kAuthType: return "AUTH_TYPE";
  case kCipherKey: return "CIPHER_KEY";
  case kChannel: return "CHANNEL";
  case kPowerSave: return "POWERSAVE";
  case kTxPower: return "TXPOWER";
  case kRate: return "RATE";
  case kBssid: return "BSSID";
  case kScanReq: return "SCAN_REQ";
  case kScanResult: return "SCAN_RESULT";
  case kCardCapabilities: return "CARD_CAPABILITIES";
  case kState: return "STATE";
  case kPhyMode: return "PHY_MODE";
  case kOpMode: return "OP_MODE";
  case kRssi: return "RSSI";
  case kNoise: return "NOISE";
  case kPower: return "POWER";
  case kAssociate: return "ASSOCIATE";
  case kAssociateResult: return "ASSOCIATE_RESULT";
  case kDisassociate: return "DISASSOCIATE";
  case kStatusDevName: return "STATUS_DEV_NAME";
  case kSupportedChannels: return "SUPPORTED_CHANNELS";
  case kLocale: return "LOCALE";
  case kDeauth: return "DEAUTH";
  case kDriverVersion: return "DRIVER_VERSION";
  case kHardwareVersion: return "HARDWARE_VERSION";
  case kRsnIe: return "RSN_IE";
  case kCountryCode: return "COUNTRY_CODE";
  case kRadioInfo: return "RADIO_INFO";
  case kGuardInterval: return "GUARD_INTERVAL";
  case kMcs: return "MCS";
  case kRsnConf: return "RSN_CONF";
  case kPmkCache: return "PMK_CACHE";
  case kScanReqMultiple: return "SCAN_REQ_MULTIPLE";
  case kScanCacheClear: return "SCANCACHE_CLEAR";
  case kVirtualIfCreate: return "VIRTUAL_IF_CREATE";
  case kVirtualIfDelete: return "VIRTUAL_IF_DELETE";
  case kGatewayAddress: return "GATEWAY_ADDRESS";
  case kVirtualIfRole: return "VIRTUAL_IF_ROLE";
  case kCurrentNetwork: return "CURRENT_NETWORK";
  case kLinkChangedEventData: return "LINK_CHANGED_EVENT_DATA";
  case kOffloadRsn: return "OFFLOAD_RSN";
  case kMcsVht: return "MCS_VHT";
  case kTxNss: return "TX_NSS";
  case kChannelsInfo: return "CHANNELS_INFO";
  case kHwSupportedChannels: return "HW_SUPPORTED_CHANNELS";
  case kMaxNssForAp: return "MAX_NSS_FOR_AP";
  case kLqmConfig: return "LQM_CONFIG";
  case kNss: return "NSS";
  case kScanControl: return "SCAN_CONTROL";
  case kCurPmk: return "CUR_PMK";
  case kLqmSummary: return "LQM_SUMMARY";
  case kRsnXe: return "RSN_XE";
  case kInfraEnumerated: return "INFRA_ENUMERATED";
  case kHeCapability: return "HE_CAPABILITY";
  case kSuspendInterface: return "SUSPEND_INTERFACE";
  case kAggressiveEdca: return "AGGRESSIVE_EDCA";
  default: return "?";
  }
}

// --------------------------------------------------------------------------------- events (kernel events, class 6 / subclass 1)
// Vendor Apple, class KEV_IEEE80211_CLASS (6), subclass 1, the data: the interface's name (16 bytes) and then the payload.
// The codes are sheng's and AirportItlwm's historical ones (REPORT.md section 4: "prior-art evidence to test", not re-decoded).
constexpr uint32_t kEventClass = 6, kEventSubclass = 1;
// This transport posts BSD kernel events, not the IO80211 internal event
// ordinal table. In 27.3 airportd's BSD callback, 11 is COUNTRY_CODE_CHANGED
// (which clears the scan cache); 15 is SCAN_CACHE_UPDATED. The synchronous
// scan/association paths also drain GET11 and poll GET21, respectively.
enum : uint32_t {
  kEvPowerChanged = 1,
  kEvSsidChanged = 2,
  kEvBssidChanged = 3,
  kEvLinkChanged = 4,
  kEvAssocDone = 9,
  kEvScanDone = 10,
  kEvCountryCodeChanged = 11,
  kEvScanCacheUpdated = 15,
  kEvDriverAvailable = 55,
};

// Link-changed event4 and GET156: 27.3 airportd/CoreWiFi consume the same 32 bytes.
struct LinkEvent {
  uint8_t down, unused0[3];
  int32_t rssi;
  uint16_t snr, noise;
  uint8_t unused1[4];
  uint8_t involuntary, unused2[3];
  uint32_t reason, subreason;
  uint8_t unused3[4];
};
static_assert(sizeof(LinkEvent) == 32 && __builtin_offsetof(LinkEvent, involuntary) == 0x10 &&
              __builtin_offsetof(LinkEvent, reason) == 0x14 && __builtin_offsetof(LinkEvent, subreason) == 0x18,
              "27.3 link event layout");

constexpr uint32_t kBsdEventHeaderSize = 24, kBsdEventNameSize = 16;
constexpr uint32_t kBsdEventMaxSize = 288; // MLEN in the pinned 27.3 kernel
constexpr uint32_t kBsdScanDoneStatus[] = {1, 0}; // diagnostic {version, status}
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(LinkEvent) <= kBsdEventMaxSize, "link kernel event fits");
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(kBsdScanDoneStatus) <= kBsdEventMaxSize, "scan kernel event fits");

struct BsdEventPayload {
  const void *data;
  uint32_t size;
};

// Power/SSID/BSSID are change notices and their values come from GETs.
// Keep ASSOC_DONE in the BSD sequence as a notice. 27.3 airportd's BSD
// callback has no event-9 payload parser and reads the join result via GET21.
struct Power {
  uint32_t version, radios, state[4];
};
static_assert(sizeof(Power) == 24, "power");

inline Power powerRecord(bool on) { return {1, 1, {on ? 1u : 0u, 0, 0, 0}}; }

// DRIVER_AVAILABLE (BSD event 55). 27.3 airportd's _bsd_80211_event_callback (0x1000723f0) reads the u32 at +8 as `available` (flags at
// +4, reason at +0x10, subreason at +0x14) into its device node's isDriverAvailable byte; __allowAutoJoinWithTrigger refuses every
// auto-join ("driver not available", DriverUnavailable) while it is 0, and a node found through interfaceAdded starts at 0 (owner
// R4, LOCATIOND-AIRPORTD-R4.md). Apple's family posts a 0xf8-byte record; flags stay 0 so no trap/minidump fields are parsed.
struct DriverAvailability {
  uint32_t version, flags, available, unused0, reason, subreason;
  uint8_t unused1[0xf8 - 24];
};
static_assert(sizeof(DriverAvailability) == 0xf8 && __builtin_offsetof(DriverAvailability, available) == 8 &&
              __builtin_offsetof(DriverAvailability, reason) == 0x10 && __builtin_offsetof(DriverAvailability, subreason) == 0x14,
              "27.3 driver availability layout");
static_assert(kBsdEventHeaderSize + kBsdEventNameSize + sizeof(DriverAvailability) <= kBsdEventMaxSize,
              "driver availability kernel event fits");

inline DriverAvailability driverAvailabilityRecord(bool available)
{
  DriverAvailability record = {};
  record.available = available ? 1u : 0u;
  return record;
}

inline bool driverAvailabilityEventRequired(bool adopted, int posted, bool usable, bool force)
{
  return adopted && (force || posted != int(usable));
}

inline BsdEventPayload bsdEventPayload(uint32_t code, const LinkEvent &link, bool scanStatus, const Power *power = nullptr,
                                       const DriverAvailability *availability = nullptr)
{
  if (code == kEvLinkChanged) return {&link, sizeof link};
  // POWER_CHANGED keeps the power structure the POWER get answers (24 bytes, well inside the BSD limit). (The v13.1b boot helper's
  // stall once blamed on its absence was the locationd wait: LOCATIOND-SSID.md.)
  if (code == kEvPowerChanged && power) return {power, sizeof *power};
  if (code == kEvDriverAvailable && availability) return {availability, sizeof *availability};
  if (code == kEvScanDone && scanStatus) return {kBsdScanDoneStatus, sizeof kBsdScanDoneStatus};
  return {nullptr, 0};
}

// Guard start() and take() with the request lock. The delayed callback posts
// one completion per accepted scan, including scans overtaken by power-off.
struct ScanCompletions {
  struct Batch { uint32_t expired = 0, current = 0; };
  bool pending() const { return expired_ || ready_ || cache_.count || radio_.count; }
  bool start(uint64_t epoch, uint64_t due, uint64_t ticket = 0) {
    const bool arm = !pending();
    if (epoch != epoch_) discardEpoch(epoch);
    if (ticket && ticket != ticket_) {
      // The worker only issues a newer ticket once the earlier one is settled.
      ready_ += radio_.count;
      radio_ = {};
      ticket_ = ticket;
    }
    Wait &wait = ticket ? radio_ : cache_;
    if (!wait.count) wait.due = due;
    ++wait.count;
    return arm;
  }
  Batch take(uint64_t epoch, uint64_t now, uint64_t &retryAt, uint64_t settled = 0) {
    if (!epoch || epoch != epoch_) discardEpoch(epoch);
    Batch ready = {expired_, ready_};
    expired_ = ready_ = 0;
    retryAt = 0;
    if (cache_.count) {
      if (now >= cache_.due) ready.current += drain(cache_);
      else retryAt = cache_.due;
    }
    if (radio_.count) {
      const uint64_t pollAt = now + WifiScanRefresh::kPollMs;
      const uint64_t next = pollAt < radio_.due ? pollAt : radio_.due;
      if (now >= radio_.due || settled >= ticket_) ready.current += drain(radio_);
      else if (!retryAt || next < retryAt) retryAt = next;
    }
    return ready;
  }

 private:
  struct Wait { uint64_t due = 0; uint32_t count = 0; };
  Wait cache_, radio_;
  uint64_t epoch_ = 0, ticket_ = 0;
  uint32_t expired_ = 0, ready_ = 0;

  static uint32_t drain(Wait &wait) {
    const uint32_t count = wait.count;
    wait = {};
    return count;
  }

  void discardEpoch(uint64_t epoch) {
    expired_ += ready_ + drain(cache_) + drain(radio_);
    ready_ = 0;
    epoch_ = epoch;
  }
};

template <typename Post>
inline void postScanCompletions(uint32_t pending, Post post)
{
  while (pending--) post(kEvScanDone);
}

// SET 20 carries one of two fixed association records.  The field meanings and offsets are
// confirmed by the 27.3 Apple80211Associate2 parser and by the Pad 6 Pro binding (PAD6P0125;
// SHENG-JOIN): the modern record has 32-bit authentication/key fields and moves the network
// prefix from 0x0c to 0x10.  The trailing bytes are opaque to us and are deliberately zeroed.
struct AssociateParameters {
  uint32_t ssid_length;
  uint8_t ssid[32];
  uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher;
  uint16_t key_flags, key_index;
  uint8_t key[64];
};
struct AssociateRequestLegacy {
  uint32_t version;
  uint16_t mode, auth_lower, auth_upper, unused;
  AssociateParameters network;
  uint8_t rest[0x250 - 0x88];
};
struct AssociateRequest27 {
  uint32_t version;
  uint16_t mode, unused;
  uint32_t auth_lower, auth_upper;
  AssociateParameters network;
  uint8_t rest[0x290 - 0x8c];
};
static_assert(sizeof(AssociateParameters) == 0x7c && offsetof(AssociateParameters, key) == 0x3c,
              "association network prefix");
static_assert(sizeof(AssociateRequestLegacy) == 592 && offsetof(AssociateRequestLegacy, network) == 0x0c,
              "legacy association layout");
static_assert(sizeof(AssociateRequest27) == 656 && offsetof(AssociateRequest27, network) == 0x10,
              "modern association layout");

// The upper authentication word of a keyed request (the 32-bit word at 0x0c of the 27.3 record): one enumerated value, not a bit
// field. The values and their names are IO80211 27.3's own, `apple80211_authtype_uppertoStr` (0x1c467af74-0x1c467b144), and
// Apple80211Associate2 writes the record's word from them (0x1c4648538 / 0x1c4648570 / 0x1c464858c; WPA3_SAE 0x1000 from
// 0x1c46484c0). This replaces the reading of 20261116-wifi-re/JOIN.md:118, "SHA256/SAE variants 0x10 and 0x40": 0x10 is FT_PSK and
// 0x40 is 8021X, so a front end keyed on 0x40 refuses the menu's WPA3 request (0x1000) and takes an enterprise request that
// carries a password for it (REA ledger 18, 2026-12-09).
enum : uint32_t {
  kAuthUpperWpa = 0x1, kAuthUpperWpaPsk = 0x2, kAuthUpperWpa2 = 0x4, kAuthUpperWpa2Psk = 0x8, kAuthUpperFtPsk = 0x10,
  kAuthUpperLeap = 0x20, kAuthUpper8021x = 0x40, kAuthUpperFt8021x = 0x80, kAuthUpperWps = 0x100, kAuthUpperWapi = 0x200,
  kAuthUpperSha256Psk = 0x400, kAuthUpperSha2568021x = 0x800, kAuthUpperWpa3Sae = 0x1000, kAuthUpperFtSae = 0x2000,
  kAuthUpperSha3848021x = 0x4000, kAuthUpperSha384Ft8021x = 0x8000, kAuthUpperAkm24 = 0x10000, kAuthUpperAkm25 = 0x20000,
};

// The name IO80211's table gives an upper-auth word (for the refusal's log line; the legacy record's word is not named by it).
inline const char *authUpperName(uint32_t upper)
{
  switch (upper) {
  case 0: return "NONE";
  case kAuthUpperWpa: return "WPA";
  case kAuthUpperWpaPsk: return "WPA_PSK";
  case kAuthUpperWpa2: return "WPA2";
  case kAuthUpperWpa2Psk: return "WPA2_PSK";
  case kAuthUpperFtPsk: return "FT_PSK";
  case kAuthUpperLeap: return "LEAP";
  case kAuthUpper8021x: return "8021X";
  case kAuthUpperFt8021x: return "FT_8021X";
  case kAuthUpperWps: return "WPS";
  case kAuthUpperWapi: return "WAPI";
  case kAuthUpperSha256Psk: return "SHA256_PSK";
  case kAuthUpperSha2568021x: return "SHA256_8021X";
  case kAuthUpperWpa3Sae: return "WPA3_SAE";
  case kAuthUpperFtSae: return "FT_SAE";
  case kAuthUpperSha3848021x: return "SHA384_8021X";
  case kAuthUpperSha384Ft8021x: return "SHA384_FT_8021X";
  case kAuthUpperAkm24: return "AKM_24";
  case kAuthUpperAkm25: return "AKM_25";
  default: return "unknown";
  }
}

// What the front end makes of a 27.3 record's upper-auth word:
// - the wpa3-sae profile (the lane piano-wifi-sae gates; it takes the passphrase, cipher 10) for WPA3_SAE and FT_SAE. FT_SAE is
//   SAE with fast transition, which the lane does not speak: the profile joins such a network by its plain SAE selector when the
//   access point offers one beside the fast-transition selector, and the lane's own security check refuses it when it does not
//   (WifiSta.h securityFits) — the rule FT_PSK has always had on the WPA2-PSK profile;
// - the WPA2-PSK profile for WPA_PSK, WPA2_PSK, FT_PSK and SHA256_PSK (with the lane on, a SHA256_PSK network is joined by the
//   PSK-SHA256 key management it asks for);
// - a refusal for every other keyed request. Keyless WPA2 and SHA256_8021X
//   select the managed profile in parseAssociate.
enum : uint32_t { kAuthPathRefused = 0, kAuthPathWpa2Psk = 1, kAuthPathSae = 2 };
constexpr uint32_t authPath27(uint32_t upper)
{
  return upper == kAuthUpperWpa3Sae || upper == kAuthUpperFtSae ? kAuthPathSae
       : upper == kAuthUpperWpaPsk || upper == kAuthUpperWpa2Psk || upper == kAuthUpperFtPsk || upper == kAuthUpperSha256Psk
         ? kAuthPathWpa2Psk : kAuthPathRefused;
}

// The legacy (592-byte) record's upper word is another encoding, whose WPA2-Personal is 0x10: its keyed requests are WPA_PSK,
// WPA2_PSK and 0x10, as before 2026-12-08, and every other word is refused (27.3's table does not name it).
constexpr uint32_t authPathLegacy(uint32_t upper)
{
  return upper == kAuthUpperWpaPsk || upper == kAuthUpperWpa2Psk || upper == kAuthUpperFtPsk ? kAuthPathWpa2Psk : kAuthPathRefused;
}

enum : uint32_t {
  kAssociateProblemNone = 0,
  kAssociateProblemLayout,
  kAssociateProblemVersion,
  kAssociateProblemAuth,
  kAssociateProblemSsid,
  kAssociateProblemKeyLength,
  kAssociateProblemCipher,
  kAssociateProblemProfile,
};

inline const char *associateProblemName(uint32_t problem)
{
  switch (problem) {
  case kAssociateProblemLayout: return "unsupported association layout";
  case kAssociateProblemVersion: return "association version is not 1";
  case kAssociateProblemAuth: return "authentication selector/flags are inconsistent";
  case kAssociateProblemSsid: return "network name length is not 1 to 32 bytes";
  case kAssociateProblemKeyLength: return "credential length is out of range";
  case kAssociateProblemCipher: return "credential cipher/length is not supported";
  case kAssociateProblemProfile: return "the association did not form a usable join profile";
  default: return "unknown association refusal";
  }
}

// ------------------------------------------------------------------------------------------------------------- the values
enum : uint32_t { kStateInit = 0, kStateScan = 1, kStateAuth = 2, kStateAssoc = 3, kStateRun = 4 };
constexpr uint32_t kOpModeStation = 1;
// PHY modes (bit masks): auto, 11a, 11b, 11g, 11n, 11ac, 11ax/HE, 11be. 27.3's _CWFDescriptionForPHYMode names bit 8
// "ax" and bit 9 "be" (REA ledger 26); HE joins must not fall back to the 11n bit in the active word.
enum : uint32_t { kPhyAuto = 0x1, kPhy11a = 0x2, kPhy11b = 0x4, kPhy11g = 0x8, kPhy11n = 0x10, kPhy11ac = 0x80,
                  kPhyHe = 0x100, kPhyBe = 0x200 };
constexpr uint32_t kPhySupported = kPhyAuto | kPhy11a | kPhy11b | kPhy11g | kPhy11n | kPhy11ac | kPhyHe;
// Channel flags: Apple's width family is 20 MHz bit 1, 40 MHz bit 2, 80 MHz bit 10 and 160 MHz bit 11; the band bits are
// 2.4 GHz bit 3 and 5 GHz bit 4. 27.3's -[CWFInterface __flagsForChannelBand:width:] writes exactly these values, and
// CWChannel/CWFChannel read bits 10/11 for 80/160 (REA ledger 26). Bit 7 remains the supported list's active (not
// passive-only) gate, not a width bit; bit 13/0x2000 stays untouched here.
enum : uint32_t { kChan20MHz = 0x2, kChan40MHz = 0x4, kChan2GHz = 0x8, kChan5GHz = 0x10, kChan80MHz = 0x400,
                  kChan160MHz = 0x800, kChanActive = 0x80 };
// Card capabilities (GET 12), one table: a bit's number is its index in the bitmap — bit b is bit b % 8 of byte b / 8 of the
// 23-byte answer. Sheng's set is what this station does (WPA2-PSK with CCMP, power save, 11n): AES, AES-CCM, power management,
// short slot, short preamble, WPA2, short guard interval at 20 MHz, TSN. 27.3 (host analysis 2026-11-14,
// docs/drivers/wifi-menu.md section 5.2): a raw 23-byte bitmap from offset 0, no version word, asked by the bind (the only
// sanity request of the ioctl path: any error fails the bind). The scan's two (27.3 IO80211 Apple80211Scan, which keeps the
// bitmap at its handle + 0x58; the facts as the upstream fork's 5b5d601 read them):
//   22: SCAN_REQ_MULTIPLE (a scan naming a list of networks, what airportd's auto-join sends for a saved hidden network) is
//       sent; without it such a scan, unless it asks for the held results, fails with -3903 before it reaches the driver;
//   46: the end of a live scan is this driver's SCAN_DONE event (10): the framework sends the request, waits for the event
//       (20 s at most) and then reads the results; without it, it reads them the moment the request returns.
// Both are always set: every live scan's SCAN_DONE goes out when its scan on the air ended (ScanCompletions and its radio
// ticket; scanEndKind below), a scan naming networks the list does not name probes for them first (WifiNameScan.h).
// Bit 73 is not set: it would keep a named scan in SCAN_REQ.
// Apple80211Associate2 consumes these bytes directly (its handle keeps the bitmap from 0x58). Its RSN/TKIP branch at
// 0x1c4648bf8 tests handle[0x58] bit 1 and returns -3903 at 0x1c4648c00 when that bit is absent. The WPA fallback at
// 0x1c4647bec tests handle[0x59] bit 5; bit 6 of that byte is the existing WPA2 gate. Keep all three advertised for the mixed
// WPA/WPA2 networks accepted by the native supplicant.
// The number airportd holds is the same index (REA ledger 18, 2026-12-09): CoreWiFi's -[CWFApple80211 capabilities:]
// (0x19be4e774, the call at 0x19be4e810) is Apple80211Get(.., 12, .., array, 0), this answer as a set of numbers. airportd ends
// a WPA3-only menu join with "WPA3-SAE security not supported for this platform" unless that set holds 75
// (-[__CWXPCInterfaceContext __allowJoinCandidate:trigger:reply:], 0x1000a1940-0x1000a1978), and Associate2 reads byte 9 bit 3
// for the same decision (0x1c4647c54-0x1c4647c58, "AUTH override set to WPA3 SAE but SAE is not supported"): 9 * 8 + 3 = 75.
// 48 and 52 are byte 6's bits 0 and 4, the two __getMFPCaps (0x1c4649340, tst #0x11) needs to derive an association's MFP from
// the access point's RSN capabilities (0x80 capable, 0xc0 required: 0x1c4648dd0-0x1c4648de0); Apple's own names for them were
// not read. The three are marked `sae`: they are advertised exactly while the SAE lane is on (State::sae, piano-wifi-sae), so
// piano-wifi-sae=0 also takes the WPA3 join out of the menu. Our kext builds its own RSN element (WifiSta.h) and does not depend
// on what Associate2 derives from them; Apple's own drivers would.
struct CapBit { uint8_t bit; const char *name; bool sae; };
constexpr uint8_t kCapTkip = 1;  // RSN group cipher 2 (TKIP), confirmed in Associate2.
constexpr uint8_t kCapWpa = 13;   // WPA fallback gate, inferred from handle+0x59 bit 5.
constexpr uint8_t kCapWpa2 = 14;  // RSN/WPA2 gate, confirmed from handle[0x59] bit 6.
constexpr uint8_t kCapNamedScan = 22, kCapDualBand = 29, kCapScanDoneEvent = 46;   // SCAN_REQ_MULTIPLE sent; the framework waits for SCAN_DONE
constexpr CapBit kCapBits[] = {
    {kCapTkip, "TKIP", false}, {2, "AES", false}, {3, "AES-CCM", false}, {6, "power management", false},
    {9, "short slot", false}, {10, "short preamble", false}, {kCapWpa, "WPA", false}, {kCapWpa2, "WPA2", false},
    {17, "short guard interval at 20 MHz", false}, {19, "TSN", false}, {kCapNamedScan, "named scans", false},
    {kCapDualBand, "dual band", false},
    {kCapScanDoneEvent, "scan-done event", false}, {48, "MFP capable", true}, {52, "MFP required", true},
    {75, "WPA3-SAE", true}};
constexpr uint32_t kCapBytes = 23;
// APPLE80211_CAP_AWDL (byte 4 bit 0): advertised exactly while PianoAwdl's VIRTUAL_IF_CREATE handler is registered
// (State::awdlEnabled); the NAN capability (bit 72) is never set, and the NAN requests stay refused (docs/drivers/wifi-awdl.md).
constexpr uint8_t kCapAwdl = 32, kCapNan = 72;
// VIRTUAL_IF_CREATE (IOC 94): 32 bytes {u32 version (0 or 1), u8 mac[6], u16 rsv, u32 role (6 = AWDL), char name[16]}.
constexpr uint32_t kVirtualIfCreateBytes = 32;
constexpr uint32_t kVirtualIfRoleAwdl = 6;
static_assert(kCapBytes * 8 > 75 && kCapWpa / 8 == 1 && kCapWpa2 / 8 == 1 && 48 / 8 == 6 && 52 / 8 == 6 && 75 / 8 == 9,
              "a capability's number is its index in the bitmap");

// The advertised bitmap: every bit of the table, the SAE lane's three only while `sae` (the lane's switch). Returns kCapBytes.
inline uint32_t fillCapabilities(uint8_t *out, bool sae, bool awdl = false)
{
  for (uint32_t i = 0; i < kCapBytes; ++i) out[i] = 0;
  for (const CapBit &c : kCapBits)
    if (!c.sae || sae) out[c.bit / 8] |= uint8_t(1u << (c.bit % 8));
  if (awdl) out[kCapAwdl / 8] |= uint8_t(1u << (kCapAwdl % 8));
  out[kCapNan / 8] &= uint8_t(~(1u << (kCapNan % 8)));   // never advertised
  return kCapBytes;
}

// The same set for one log line, "1 TKIP, 2 AES, ... 75 WPA3-SAE" (the lane's bits are named only while they are advertised);
// with `laneOnly`, the lane's own bits alone, "48 MFP capable, 52 MFP required, 75 WPA3-SAE" (the flip's log line).
inline void capabilityLine(char *out, uint32_t capacity, bool sae, bool laneOnly = false)
{
  uint32_t n = 0;
  if (!capacity) return;
  auto put = [&](const char *text, uint32_t length) {
    for (uint32_t i = 0; i < length && n + 1 < capacity; ++i) out[n++] = text[i];
  };
  out[0] = 0;
  for (const CapBit &c : kCapBits) {
    if (laneOnly ? !c.sae : (c.sae && !sae)) continue;
    put(n ? ", " : "", n ? 2 : 0);
    const char tens[2] = {char('0' + c.bit / 10), 0}, ones[2] = {char('0' + c.bit % 10), 0};
    if (c.bit >= 10) put(tens, 1);
    put(ones, 1);
    put(" ", 1);
    for (uint32_t i = 0; c.name[i]; ++i) put(c.name + i, 1);
  }
  out[n] = 0;
}

constexpr int kErrPowerOff = 82;      // EPWROFF on Darwin: "device power is off"
constexpr int kErrNotAssociated = 2;  // ENOENT (sheng's answer for what needs an association)
// EIO after the last scan result (sheng's; the cursor starts again). 27.3's synchronous scan ends its result loop well only on a
// get that returns exactly 5: whether the ioctl path hands it errno (then this works) or ioctl()'s -1 (then a scan over ioctls
// always fails and only a user client can end it) was not settled on the host: the M1 boot's first question
// (docs/drivers/wifi-menu.md section 5.7).
constexpr int kErrEndOfResults = 5;
constexpr int kErrUnsupported = 102;  // EOPNOTSUPP on Darwin
constexpr int kErrInval = 22, kErrFault = 14;
constexpr int kErrAccess = 13;        // EACCES: a set from a caller that may not change the radio (mayRequest)

// ---------------------------------------------------------------------------------------------------------- who may set
// Ported from the upstream fork's babc411 (BSD-2-Clause-Patent), which follows IO80211Family 1200.13.1: there
// IO80211APIUserClient::initWithTask refuses a task without com.apple.wlan.authentication and setCountryCode answers EACCES to
// a caller without it (isCallingProcessEntitled; the kernel's own process counts as entitled). airportd, ControlCenter (the
// menu bar's Wi-Fi), sharingd, configd, wifip2pd, wifivelocityd and wifianalyticsd hold it.
// The boundary here is the real one only: a set (SIOCSA80211, or the user client's set) — the radio off, a join, a leave, a
// scan, the regulatory country — is the entitled callers', the kernel's and root's (this tablet's own daemons run as root and
// sign without entitlements); every get (SIOCGA80211) stays open to every caller, as the family's are, so the menu and any UI
// keep reading. Nothing else is checked: not the process's name, not the OS build.
constexpr const char *kWlanEntitlement = "com.apple.wlan.authentication";
struct Caller {
  bool kernel = false, entitled = false, administrator = false;
};
inline int mayRequest(const Caller &c, bool set)
{
  return !set || c.kernel || c.entitled || c.administrator ? 0 : kErrAccess;
}

// ---------------------------------------------------------------------------------------------------------- the layouts
struct Channel {
  uint32_t version, channel, flags;
};
// CoreWiFi 26C5035r requests the nested form with length 16 and reads channel/flags at +8/+12.
struct ChannelAnswer {
  uint32_t version;
  Channel channel;
};
static_assert(sizeof(ChannelAnswer) == 16, "channel answer");
static_assert(sizeof(Channel) == 12, "channel");

// {version, count, channels}: 4824 bytes on 27.3 (count at 4, entries from 8, stride 12; user space does not bound the count:
// at most 401), as sheng's 24A446 list. Only the entries we have are written.
constexpr uint32_t kChannelsMax = 64;
struct ChannelList {
  uint32_t version, count;
  Channel list[kChannelsMax];
};
static_assert(sizeof(ChannelList) == 8 + 12 * kChannelsMax, "channel list");

// IO80211's CHANNELS_INFO reply is an out-of-line 0x2720-byte record on 27.3.
// The 27.3 parser (0x1c464d210) uses the count at +0x0c and indexes the byte
// arrays below with a unit stride. 0x190 is the distance between byte arrays.
constexpr uint32_t kChannelsInfoBytes = 0x2720;
constexpr uint32_t kChannelsInfoCountAt = 0x0c;
constexpr uint32_t kChannelsInfoSpecAt = 0x0e;   // u16 chanSpec[400]
constexpr uint32_t kChannelsInfoChannelAt = 0x32e;
constexpr uint32_t kChannelsInfoIndoorAt = 0x4be;
constexpr uint32_t kChannelsInfoDfsAt = 0x64e;
constexpr uint32_t kChannelsInfoPassiveAt = 0x7de;
constexpr uint32_t kChannelsInfo40At = 0x96e;
constexpr uint32_t kChannelsInfo80At = 0xafe;
constexpr uint32_t kChannelsInfoBitmapAt = 0x12d0;

constexpr uint16_t kChannelFreqs[] = {2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
                                      5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825};
constexpr uint32_t kChannelCount = sizeof(kChannelFreqs) / sizeof(kChannelFreqs[0]);

// A scan result's head: the fields to the elements are sheng's 24A446 layout, which 27.3 keeps (the element length at 0x8a, preset
// by user space to its capacity, the elements at 0x8c). 27.3's record is 2280 bytes: 2048 bytes of elements, then fields from
// 0x88c (a request identifier user space puts there itself, a timestamp, an RSN priority, the AP's PHY mode, MLO flags). The
// The caller pre-fills the complete 27.3 record (including its tail) before each get.  Return the complete record so that stale
// bytes from that prefill cannot be parsed as a second answer; fillScanResult() and the scratch buffer zero the unused tail.
struct ScanResult {
  uint32_t version;              // 0x00
  Channel channel;               // 0x04
  uint16_t noiseKnown;           // 0x10
  int16_t noise, snr, rssi;      // 0x12 0x14 0x16
  uint16_t beaconInterval;       // 0x18
  uint16_t capability;           // 0x1a
  uint8_t bssid[6];              // 0x1c
  uint8_t rateCount, unused0;    // 0x22
  uint32_t rates[15];            // 0x24
  uint8_t ssidLength;            // 0x60
  uint8_t ssid[32];              // 0x61
  uint8_t unused1[3];
  uint32_t ageMs;                // 0x84
  uint8_t flags, unused2;        // 0x88
  uint16_t elementsLength;       // 0x8a
  uint8_t elements[1024];        // 0x8c
};
constexpr uint32_t kScanResultBytes27 = 2280;   // what airportd asks with (its SCAN_RESULT and CURRENT_NETWORK buffers)
// The record's TIMESTAMP: IO80211's __addScanResultToList (0x1c4644e48) puts the u64 at 0x8d0 under "TIMESTAMP"; CoreWiFi's
// -[NSDictionary(ScanRecord) timestamp] takes it as is and -[CWFScanResult age] is (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) -
// timestamp) / 1000000 ms, which airportd's auto-join compares with its maxAge (20000 ms). Nanoseconds of mach_continuous_time.
constexpr uint32_t kScanResultTimestampAt = 0x8d0;
static_assert(kScanResultTimestampAt + 8 <= kScanResultBytes27, "timestamp inside the record");
static_assert(sizeof(ScanResult) == 1164 && __builtin_offsetof(ScanResult, rssi) == 0x16 &&
              __builtin_offsetof(ScanResult, bssid) == 0x1c && __builtin_offsetof(ScanResult, ssidLength) == 0x60 &&
              __builtin_offsetof(ScanResult, ageMs) == 0x84 && __builtin_offsetof(ScanResult, elementsLength) == 0x8a &&
              __builtin_offsetof(ScanResult, elements) == 0x8c, "scan result layout");

// POWER: {version, radios, state per radio}; 24 bytes on 27.3 as in sheng's. The set reads state[0]; airportd's set first gets the
// radio count, so radios must not be 0.


// PHY_MODE: {version, supported modes, the active mode}.
struct PhyMode {
  uint32_t version, supported, active;
};
// CoreWiFi's 27.3 VHT MCS, NSS and guard-interval getters use one versioned record.
struct VhtMcs {
  uint32_t version, index, spatialStreams, bandwidth, guardInterval;
};
static_assert(sizeof(VhtMcs) == 20, "VHT MCS layout");
// RSSI and NOISE: {version, radios (0 is an error), unit (0 dBm), per chain[4], aggregate, extension per chain[4], its aggregate}:
// 52 bytes on 27.3 as in sheng's.
struct Rssi {
  uint32_t version, radios, unit;
  int32_t chain[4], aggregate, extChain[4], extAggregate;
};
static_assert(sizeof(Rssi) == 52, "rssi");

// DRIVER_VERSION / HARDWARE_VERSION: 27.3 asks with a 384-byte buffer and reads a NUL-terminated UTF-8 string from offset 0 (no
// version word, no number checked; sheng's layout). airportd's interface set-up fails without a DRIVER_VERSION answer.
constexpr uint32_t kVersionBytes = 384;
// LQM_SUMMARY: CoreWiFi's 27.3 raw getter allocates a 0x15a0-byte reply.
constexpr uint32_t kLqmSummaryBytes = 0x15a0;
// STATUS_DEV_NAME: not asked by 27.3's bind; answered like the versions (a string from offset 0), its layout not re-read.
// COUNTRY_CODE: 3 bytes, a C string (27.3, as sheng's).
inline bool validCountryCode(uint8_t a, uint8_t b)
{
  return regCountryAlpha2(a, b);
}

inline void setRegulatoryCountry(char (&out)[3], const char *text, uint32_t length)
{
  const bool valid = text && length == 2 && validCountryCode(uint8_t(text[0]), uint8_t(text[1]));
  out[0] = valid ? text[0] : 'X';
  out[1] = valid ? text[1] : 'X';
  out[2] = 0;
}

// SCAN_REQ (the parts read; 5528 bytes on 27.3): version, BSS type, BSSID, the SSID's length at 16 and its bytes at 20, the
// scan type at 0x34 (27.3, as sheng's). Type 3 asks for the results already held: the framework reads them at once, without
// waiting for the scan's end (27.3 Apple80211Scan); "Join Other Network" sends type 1 with the name.
constexpr uint32_t kScanReqSsidLengthAt = 16, kScanReqSsidAt = 20, kScanReqTypeAt = 0x34;
constexpr uint32_t kScanTypeCached = 3;
// SCAN_REQ_MULTIPLE (5352 bytes on 27.3, filled by IO80211 __getScanData from SCAN_SSID_LIST): at 8 the number of name entries,
// from 0xc the entries, 40 bytes each {version, length, 32 bytes}: at most 9 names and then one zeroed entry (a wildcard, every
// network); the scan type at 0x200 (calibration data as the upstream fork's 5b5d601 reads it).
constexpr uint32_t kScanMultiCountAt = 8, kScanMultiEntriesAt = 0xc, kScanMultiEntryBytes = 40, kScanMultiTypeAt = 0x200;
constexpr uint32_t kScanMultiEntriesMax = kScanNamesMax + 1;
// The channels asked for (27.3 IO80211 __getScanData): a count, then 12 bytes each {version 1, channel, flags}, 400 at most. No
// channel: all of them. airportd splits one ask of the menu into the 2.4 GHz channels and then the 5 GHz ones. Channel numbers of
// the 6 GHz band start again at 1; its flag is APPLE80211_C_FLAG_6GHZ.
constexpr uint32_t kScanReqChannelCountAt = 0x44, kScanMultiChannelCountAt = 0x210, kScanChannelBytes = 12, kScanChannelsMax = 400;
constexpr uint32_t kScanChannelFlag6GHz = 0x2000;

// ------------------------------------------------------------------------------------------------- our scan list, compact
// One network of PianoWifi's scan list (the registry property piano-wifi-scan, published by level 6: PianoWifi.cpp publishScan).
struct Bss {
  uint8_t bssid[6] = {};
  uint8_t ssid[kSsidMax] = {};
  uint8_t ssidLength = 0;
  bool hidden = false;
  uint16_t channel = 0;
  uint32_t freq = 0;
  int32_t rssi = 0;
  uint16_t capability = 0;       // the beacon's capability field (0 when the list predates it: then ESS, and privacy with an RSN)
  uint16_t beaconInterval = 0;   // TU (0: 100)
  uint8_t rates[16] = {};        // as the frame carried them (bit 7: basic), 500 kb/s units
  uint8_t rateCount = 0;
  uint8_t rsn[64] = {};          // the RSN element whole (48, length, body)
  uint8_t rsnLength = 0;
  uint8_t rsnxe[18] = {};        // the RSNXE element whole (244, length, body), as the station's scan entry keeps it
  uint8_t rsnxeLength = 0;
  uint64_t heardNs = 0;           // absent from snapshots on the default path
};

struct ScanSnapshot {
  Bss bss[kScanEntriesMax];
  uint32_t count = 0;
};

// "aa:bb:cc:dd:ee:ff" (the registry's form) into six bytes; false for anything else (a masked "**" included).
inline bool parseBssid(const char *text, uint8_t out[6])
{
  if (!text) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (unsigned i = 0; i < 6; ++i) {
    const int hi = nibble(text[3 * i]), lo = hi < 0 ? -1 : nibble(text[3 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    if (i < 5 ? text[3 * i + 2] != ':' : text[3 * i + 2] != 0) return false;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return true;
}

inline uint32_t channelOfFreq(uint32_t mhz)
{
  return dot11ChannelOfFreq(mhz);
}

// The RSNXE (element 244) of a scan entry when it is whole: at least its two header bytes, no longer than the list keeps, the
// element's identifier, and a length that matches what is kept. Else 0: left out of the record.
inline uint32_t rsnxeElementBytes(const Bss &b)
{
  if (b.rsnxeLength < 2 || b.rsnxeLength > sizeof b.rsnxe || b.rsnxe[0] != PIANO_WIFI_RSNXE_ID ||
      uint32_t(b.rsnxe[1]) + 2 != b.rsnxeLength)
    return 0;
  return b.rsnxeLength;
}

inline uint32_t rsnElementBytes(const Bss &b)
{
  if (b.rsnLength < 4 || b.rsnLength > sizeof b.rsn || b.rsn[0] != kDot11ElementRsn ||
      uint32_t(b.rsn[1]) + 2 != b.rsnLength)
    return 0;
  ScanSecurity security;
  wmiParseRsn(security, b.rsn + 2, b.rsn[1]);
  return security.truncated ? 0 : b.rsnLength;
}

// `widthMhz` is the negotiated link's width, 0 when the caller does not state one: a network's own scan record and the
// supported-channel entries stay 20 MHz (their callers pass 0), while GET 4's CHANNEL answer and the joined network's scan
// record carry the associated link's width. Exactly one width bit is set: these flags name the channel's operating width, not
// what it could do.
inline void fillChannel(Channel &c, uint32_t mhz, uint32_t channel, uint32_t widthMhz = 0)
{
  c.version = 1;
  c.channel = channel ? channel : channelOfFreq(mhz);
  c.flags = (widthMhz >= 160 ? kChan160MHz : widthMhz >= 80 ? kChan80MHz :
             widthMhz >= 40 ? kChan40MHz : kChan20MHz) | (mhz >= 4900 ? kChan5GHz : kChan2GHz);
}

// The joined network's negotiated link, as the association snapshot states it (PianoWifi.cpp publishStationState: the PHY kind
// and the width the join chose): what the joined network's scan record carries beside the entry's own elements.
struct LinkCaps {
  bool ht = false, vht = false, he = false;   // the PHY the link negotiated (WifiHtVht.h PhyKind 1, 2, 3); HE carries VHT
  uint32_t widthMhz = 0;                      // the width the join chose (0: not stated, read as 20 MHz)
  bool band5 = false;                         // 5 GHz: the HE width bits are the band's
  uint8_t centerChannel = 0;
};

// The link's capability elements — HT (45), VHT (191), HE (255 with element-ID extension 35) — for the joined network's scan
// record. The dictionary IO80211 builds from a record's elements is what the system report's current network is printed from:
// 27.3's __parseIEs takes the HT element only at exactly 26 bytes (HT_CAPS_IE), the VHT one only at exactly 12 (VHT_CAPS), the
// HE one by its extension (HE_CAP), and the report prints 802.11n, ac and ax from their presence alone. (The REA r2 text's "192"
// and "197" are not these elements: 192 is the VHT operation and 197 a draft-era number, WifiHw.h.) The bodies state what the
// link proves — its PHY and its width — and otherwise the least every access point of that PHY has: one stream at MCS 0-7 and
// no optional feature. The VHT Operation element (192) carries the operating width and center segment of wide 5 GHz links.
// The access point's own capability elements do not reach the front end (the scan list keeps the rates, the RSN and
// the RSNXE), and a bit the link does not prove would be a claim about the access point. Returns the bytes written; an
// element that does not fit whole is left out, as buildElements leaves the entry's own.
inline uint32_t buildLinkCaps(const LinkCaps &link, uint8_t *out, uint32_t capacity)
{
  uint32_t n = 0;
  auto put = [&](uint8_t id, const uint8_t *body, uint32_t length) {
    if (n + 2 + length > capacity) return;
    out[n++] = id;
    out[n++] = uint8_t(length);
    for (uint32_t i = 0; i < length; ++i) out[n++] = body[i];
  };
  const bool forty = link.widthMhz >= 40;
  if (link.ht) {
    uint8_t ht[kDot11HtCapBytes] = {};
    // HT Capability Information: SM power save off (an access point's beacon always says so) and 20/40 MHz by the link's width
    // (an 80 or 160 MHz channel is built on a 40 MHz one, so those links set the bit too).
    ht[0] = uint8_t(kDot11HtCapSmPsDisabled | (forty ? kDot11HtCap40 : 0));
    // HT Supported MCS Set: receive MCS 0-7 on one stream (bit n is MCS n), the transmit set defined by it (bit 77).
    ht[3] = 0xff;
    ht[12] = 0x20;
    put(uint8_t(kDot11ElementHtCap), ht, sizeof ht);
  }
  if (link.vht) {
    uint8_t vht[kDot11VhtCapBytes] = {};
    // VHT Capabilities Info: the supported channel width set names 160 MHz by a 160 MHz link only (never 80+80); nothing else.
    vht[0] = uint8_t((link.widthMhz >= 160 ? 1u : 0u) << kDot11VhtCapWidthShift);
    // VHT Supported MCS Set: receive, then transmit: each a 16-bit map (MCS 0-7 on one stream, streams 2-8 not supported)
    // and the highest supported rate behind it (none).
    vht[4] = vht[8] = 0xfc;
    vht[5] = vht[9] = 0xff;
    put(uint8_t(kDot11ElementVhtCap), vht, sizeof vht);
    if (link.band5 && link.widthMhz >= 80 && link.centerChannel) {
      // Width 1 denotes 80 MHz, width 2 contiguous 160 MHz. The basic MCS map requires one stream at MCS 0–7.
      const uint8_t operation[] = {uint8_t(link.widthMhz >= 160 ? 2 : 1), link.centerChannel, 0, 0xfc, 0xff};
      put(uint8_t(kDot11ElementVhtOperation), operation, sizeof operation);
    }
  }
  if (link.he) {
    uint8_t he[1 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2 * kDot11HeMcsNssBytes] = {};
    const bool wide160 = link.band5 && link.widthMhz >= 160;
    he[0] = kDot11ExtIdHeCap;
    // HE PHY Capabilities byte 0: the link's width in its band. The 5 GHz bit names 40 and 80 MHz together, so a link of 40 MHz
    // or wider sets it; the 160 MHz bit stands by itself. No PPE thresholds (byte 6 stays 0): the body ends with the MCS-NSS set.
    he[1 + kDot11HeCapMacBytes] = link.band5 ? uint8_t((forty ? kDot11HeWidth4080In5G : 0) | (wide160 ? kDot11HeWidth160In5G : 0))
                                            : uint8_t(forty ? kDot11HeWidth40In2G : 0);
    // HE Supported HE-MCS And NSS Set: the 80 MHz pair (receive, then transmit: a 16-bit map each), MCS 0-7 on one stream; a
    // 160 MHz link names the 160 bit, so the set carries the 160 MHz pair behind it.
    uint32_t at = 1 + kDot11HeCapMacBytes + kDot11HeCapPhyBytes;
    for (uint32_t pair = 0; pair < (wide160 ? 2u : 1u); ++pair, at += kDot11HeMcsNssBytes)
      for (uint32_t i = 0; i < kDot11HeMcsNssBytes; i += 2) { he[at + i] = 0xfc; he[at + i + 1] = 0xff; }
    put(uint8_t(kDot11ElementExtension), he, at);
  }
  return n;
}

// The elements of a scan result, rebuilt from what the list keeps (the list does not keep the frame's elements): SSID (0), the
// supported rates (1, at most 8), the DS parameter set (3, 2.4 GHz), the extended rates (50, the rest), the RSN element (48) and
// the RSNXE (244) as the frame carried them. Enough for the menu: the name, the band, the security, and — from the RSNXE — an
// H2E-only or SAE-PK access point (IO80211 has a parser for it, _Apple80211ParseRSNXE; REA ledger 18). With `link` (the joined
// network's record only) the negotiated link's capability elements follow them (buildLinkCaps). Returns the bytes written.
inline uint32_t buildElements(const Bss &b, uint8_t *out, uint32_t capacity, bool *hasRsn = nullptr,
                              const LinkCaps *link = nullptr)
{
  uint32_t n = 0;
  auto put = [&](uint8_t id, const uint8_t *body, uint32_t length) {
    if (n + 2 + length > capacity) return;
    out[n++] = id;
    out[n++] = uint8_t(length);
    for (uint32_t i = 0; i < length; ++i) out[n++] = body[i];
  };
  put(0, b.ssid, b.ssidLength <= kSsidMax ? b.ssidLength : kSsidMax);
  const uint32_t rates = b.rateCount <= sizeof b.rates ? b.rateCount : uint32_t(sizeof b.rates);
  if (rates) put(1, b.rates, rates < 8 ? rates : 8);
  if (b.freq && b.freq < 4900) {
    const uint8_t ch = uint8_t(b.channel ? b.channel : channelOfFreq(b.freq));
    put(3, &ch, 1);
  }
  if (rates > 8) put(50, b.rates + 8, rates - 8);
  const uint32_t rsnBytes = rsnElementBytes(b);
  if (hasRsn) *hasRsn = rsnBytes != 0;
  if (rsnBytes) put(kDot11ElementRsn, b.rsn + 2, rsnBytes - 2);
  const uint32_t rsnxeBytes = rsnxeElementBytes(b);
  if (rsnxeBytes) put(uint8_t(PIANO_WIFI_RSNXE_ID), b.rsnxe + 2, rsnxeBytes - 2);
  // the joined network's record: the negotiated link's capability elements behind the entry's own
  if (link) n += buildLinkCaps(*link, out + n, capacity - n);
  return n;
}

// The bytes of a filled result to copy out.  27.3's caller asks for 0x8e8 bytes and parses fields in the tail, so both ioctl and
// user-client paths must return the full record even though our named struct contains only the common 1164-byte prefix.
inline uint32_t resultBytes(const ScanResult &) { return kScanResultBytes27; }

// The full record's TIMESTAMP is the RX time for dated entries and the read time for legacy entries or the current AP.
inline void stampScanResult(uint8_t *record, uint64_t stamp)
{
  for (unsigned i = 0; i < 8; ++i) record[kScanResultTimestampAt + i] = uint8_t(stamp >> (8 * i));
}

inline void fillScanResult(ScanResult &r, const Bss &b, const LinkCaps *link);

// The record of one network. Without `link` — every network but the joined one, and the joined one while not associated — it
// is the entry's own record: a 20 MHz channel and the entry's elements, as before the negotiated link was carried.
inline void fillScanResult(ScanResult &r, const Bss &b) { fillScanResult(r, b, nullptr); }

// With `link` (the association's negotiated link, for the joined network's record in SCAN_RESULT and CURRENT_NETWORK) the
// channel flags carry the link's width and the elements its capability elements. The system report's current network is read
// from this record alone (its dictionary's CHANNEL_FLAGS and HT_CAPS_IE / VHT_CAPS / HE_CAP), never from GET 14 or GET 4.
inline void fillScanResult(ScanResult &r, const Bss &b, const LinkCaps *link)
{
  uint8_t *raw = reinterpret_cast<uint8_t *>(&r);
  for (uint32_t i = 0; i < sizeof r; ++i) raw[i] = 0;
  r.version = 1;
  fillChannel(r.channel, b.freq, b.channel, link ? link->widthMhz : 0);
  r.noiseKnown = 1;
  r.noise = -95;
  r.rssi = int16_t(b.rssi);
  r.snr = int16_t(b.rssi > -95 ? b.rssi + 95 : 0);
  r.beaconInterval = b.beaconInterval ? b.beaconInterval : 100;
  for (unsigned i = 0; i < 6; ++i) r.bssid[i] = b.bssid[i];
  const uint32_t rates = b.rateCount < 15 ? b.rateCount : 15;
  r.rateCount = uint8_t(rates);
  for (uint32_t i = 0; i < rates; ++i) r.rates[i] = uint32_t(b.rates[i] & 0x7f) / 2;   // Mb/s (the 5.5 rate reads 5)
  r.ssidLength = b.ssidLength <= kSsidMax ? b.ssidLength : kSsidMax;
  for (uint32_t i = 0; i < r.ssidLength; ++i) r.ssid[i] = b.ssid[i];
  r.ageMs = 0;
  bool hasRsn = false;
  r.elementsLength = uint16_t(buildElements(b, r.elements, sizeof r.elements, &hasRsn, link));
  // Legacy scan entries omit capabilities. Infer ESS and privacy from the RSN.
  r.capability = uint16_t(b.capability ? b.capability : (0x1 | (hasRsn ? 0x10 : 0)));
}

// ----------------------------------------------------------------------------------------------------------- the handler
// The accept modes (machdep.piano_wifi_a80211, piano-wifi-apple80211-accept=N): what the requests airportd asks on the tablet,
// whose layouts we do not have, get. Each one switchable at run time, so one boot compares them (docs/drivers/wifi-menu.md 6).
enum : uint32_t {
  kAcceptInfraEnumerated = 0x1,   // INFRA_ENUMERATED (512) set: accepted (airportd's own value; its result was found ignored)
  kAcceptUnknownSets = 0x2,       // any other set without a handler: accepted (0), the value ignored
  kAcceptUnknownGets = 0x4,       // any other get without a handler: a zeroed buffer of the asked length (0 in req_val without one)
  kAcceptVirtualRole = 0x8,       // VIRTUAL_IF_ROLE (96) get: 0 in req_val (else refused: an answer may make the interface virtual)
};
enum : uint32_t {
  kGapChannelsInfo = 1u << 0,
  kGapCountryCode = 1u << 1,
  kGapAll = kGapChannelsInfo | kGapCountryCode,
};
constexpr uint32_t kGapDefault = kGapAll;
constexpr uint32_t kAcceptDefault = kAcceptInfraEnumerated;

// The UniXNU-sheng binding bits (`piano-wifi-sheng=MASK` at boot, `machdep.piano_wifi_sheng` at run time; each bit its own
// A/B, docs/drivers/wifi-menu.md section 9): what their macOS-27.3 en0 binding — hardware-verified on our exact OS build
// 26C5035r — does that ours does not (private evidence notes section 1). Their WifiNet.cpp /
// ShengEthernet.cpp are BSD-2-Clause-Patent prior art; nothing of their code is used here, the values and layouts are
// calibration data. Link and identity events are unconditional, and CARD_CAPABILITIES always advertises scan completion.
enum : uint32_t {
  kShengMedium = 0x1,    // SIOCGIFMEDIA answers IEEE 802.11 auto ("the framework lists wireless interfaces by this media
                         // type"): the medium dictionary carries kIOMediumIEEE80211Auto and it is the selected medium
  kShengUcKernel = 0x8,  // a user-client request's data rides inside the structure itself (a kernel buffer): byte replies
                         // are memcpy'd, not copyout'd (their macOS-27.3 EFAULT fix)
  kShengGrant = 0x10,    // NativeSandboxGrantProcess = "airportd" (their "airportd,sharingd,wifivelocityd" cannot match:
                         // our kernel's native_sandbox_grant compares the whole property with one process name)
  kShengMediaFilter = 0x20,  // SIOCGIFMEDIA answered in the interface filter outright (their non-macOS if_ioctl form), for
                             // the case the family's answer lags the selected medium
  kShengInterfaceBinding = 0x40, // interface primary/class/name/grant plus controller discovery identity A/B
  kShengInterfaceUc = 0x80,     // interface-side IOUserClientClass / open path
  kShengAssocState = 0x100,      // supplicant association state, request answers and transition kevs
};
constexpr uint32_t kShengAll = kShengMedium | kShengUcKernel | kShengGrant | kShengMediaFilter |
                               kShengInterfaceBinding | kShengInterfaceUc | kShengAssocState;

// The boot default of piano-wifi-sheng (2026-11-30, PianoWifiMediaDefaultV1): the 802.11 medium selected, nothing else. A real
// Mac's Wi-Fi interface answers SIOCGIFMEDIA with an IEEE 802.11 type in ifm_current (IONetworkingFamily takes ifm_current from
// the controller's selected medium). wifip2pd adopts an interface only when IFM_NMASK of ifm_current is IFM_IEEE80211; with the
// Ethernet medium it logs "Ignoring en0 because its not a WiFi interface" and keeps no device, and its system-power callback
// acknowledges kIOMessageSystemWillSleep only after every adopted device's handler has run: with none it never acknowledges,
// and each full -> dark wake waits out the kernel's 30 s app timeout. piano-wifi-sheng=0 at boot or machdep.piano_wifi_sheng=0
// at run time selects the Ethernet medium again (wifip2pd only re-reads the type when it starts). The model's reset() keeps 0.
constexpr uint32_t kShengBootDefault = kShengMedium;
static_assert((kShengBootDefault & ~kShengMedium) == 0, "the boot default carries the medium bit only");

// The SIOCGIFMEDIA type words (net/if_media.h, checked against it where it is included) and wifip2pd's test of ifm_current.
constexpr uint32_t kIfmNetMask = 0xe0, kIfmEther = 0x20, kIfmIeee80211 = 0x80;
constexpr bool wifip2pdAdopts(uint32_t ifmCurrent) { return (ifmCurrent & kIfmNetMask) == kIfmIeee80211; }
// The type the family answers in ifm_current: the 802.11 medium only while the apple80211 front end published it and bit 0x1 is on.
constexpr uint32_t selectedMediumNet(uint32_t sheng, bool medium11Published)
{
  return (medium11Published && (sheng & kShengMedium)) ? kIfmIeee80211 : kIfmEther;
}

// piano-wifi-ifnet2-old=1 selects the pre-D.1 synchronous/preassigned path for one A/B boot.
// The default (0, including an omitted argument) is D.1's asynchronous registration path.
constexpr uint32_t kIfnet2Old = 1u;
constexpr bool useIfnet2Old(uint32_t mode) { return (mode & kIfnet2Old) != 0; }

struct Association {
  bool associated = false;
  bool authorized = false;
  bool vht = false;                // wifi-gap: the association's PHY is VHT (the snapshot's reserved byte, PhyKind 2)
  bool he = false;                 // wifi6-he: the association's PHY is HE (PhyKind 3, opt-in piano-wifi-he)
  bool ht = false;                 // the association's PHY is HT (PhyKind 1) or a lane above it: its scan record carries HT
  uint8_t ssid[kSsidMax] = {};
  uint8_t ssidLength = 0;
  uint8_t bssid[6] = {};
  uint16_t channel = 0;
  uint32_t frequency = 0;
  uint32_t channelWidthMhz = 0;
  uint16_t phyMode = 0;
  uint16_t centerFrequencyMhz = 0;
  uint8_t spatialStreams = 0;
  uint8_t shortGuardInterval = 0;
  uint8_t peerRxStreams = 0;
  int32_t rssi = -95;
  int32_t noise = -95;
  uint32_t rate = 0;
  uint8_t authType = 1;
  uint8_t cipher = 0;
  uint8_t opMode = kOpModeStation;
  uint32_t result = 0;
  uint32_t generation = 0;
  uint32_t linkGeneration = 0;
  uint32_t state = kStateInit;
};

inline Association associationFromSnapshot(const struct piano_wifi_assoc_snapshot &raw)
{
  Association next;
  next.associated = raw.associated != 0;
  next.authorized = raw.authorized != 0;
  next.vht = raw.reserved == 2;   // the association's PHY kind (WifiHtVht.h PhyKind); 2 is VHT
  next.he = raw.reserved == 3;    // wifi6-he: 3 is HE (kPhyHe), the opt-in lane's kind
  next.ht = raw.reserved == 1 || next.vht || next.he;   // 1 is HT; the VHT and HE lanes are entered through the HT one
  next.ssidLength = raw.ssid_length <= kSsidMax ? raw.ssid_length : kSsidMax;
  for (unsigned i = 0; i < next.ssidLength; ++i) next.ssid[i] = raw.ssid[i];
  for (unsigned i = 0; i < sizeof next.bssid; ++i) next.bssid[i] = raw.bssid[i];
  next.channel = raw.channel;
  next.frequency = raw.frequency_mhz;
  next.channelWidthMhz = raw.channel_width_mhz;
  next.phyMode = raw.phy_mode;
  next.centerFrequencyMhz = raw.center_frequency_mhz;
  next.spatialStreams = raw.spatial_streams;
  next.shortGuardInterval = raw.short_guard_interval;
  next.peerRxStreams = raw.peer_rx_streams;
  next.rssi = raw.rssi_dbm;
  next.noise = raw.noise_dbm;
  next.rate = raw.rate_mbps;
  next.authType = raw.auth_type;
  next.cipher = raw.cipher;
  next.opMode = raw.op_mode ? raw.op_mode : kOpModeStation;
  next.result = raw.associate_result;
  next.generation = raw.join_generation;
  next.linkGeneration = raw.link_generation;
  next.state = raw.state;
  return next;
}

inline uint32_t operatingWidth(const Association &a)
{
  if (a.channelWidthMhz) return a.channelWidthMhz;
  switch (a.phyMode) {
  case kWmiModeVht160:
  case kWmiModeHe160: return 160;
  case kWmiModeVht80:
  case kWmiModeHe80:
  case kWmiModeHe80G: return 80;
  case kWmiModeHt40:
  case kWmiModeHt40G:
  case kWmiModeVht40:
  case kWmiModeHe40:
  case kWmiModeHe40G: return 40;
  default: return 20;
  }
}

// An HE join carries HT and VHT capabilities in addition to HE.
inline LinkCaps linkCaps(const Association &a)
{
  return {a.ht || a.vht || a.he, a.vht || a.he, a.he, operatingWidth(a), a.frequency >= 4900,
          uint8_t(channelOfFreq(a.centerFrequencyMhz))};
}

// An enterprise network is up for the system at association: its 802.1X client then talks to the user for as long as they take,
// and airportd gives a join that reports no link about ten seconds. A personal network is up with its keys. IFF_RUNNING, and with it
// DHCP, waits for the keys in both (syncRunning).
inline bool associationUp(const Association &a)
{
  return a.associated && (a.authorized || piano_wifi_managed(a.authType));
}

inline LinkEvent associationLinkEvent(const Association &next, const struct piano_wifi_assoc_snapshot &raw)
{
  LinkEvent link = {};
  link.down = !associationUp(next);
  link.rssi = next.rssi;
  link.noise = uint16_t(next.noise);
  link.involuntary = !raw.user_stop;
  if (link.down && link.involuntary) link.reason = raw.disconnect_reason;
  return link;
}

constexpr unsigned kAssociateWaitMs = 8000, kAssociateWaitStepMs = 20;

inline const char *associateWaitOutcome(const struct piano_wifi_assoc_snapshot &raw, uint32_t generation, uint64_t elapsedNs)
{
  if (raw.join_generation != generation) return "superseded";
  if (!raw.power) return "power off";
  if (raw.authorized) return "authorized";
  if (raw.associate_result == 2) return "failed";
  if (raw.associate_result == 9) return "timed out";
  if (raw.associated && raw.link_generation && piano_wifi_managed(raw.auth_type)) return "associated for system EAP";
  if (elapsedNs >= uint64_t(kAssociateWaitMs) * 1000000ull) return raw.associated ? "associated, not yet authorized" : "timeout";
  return nullptr;
}

// Event ordering shared by the kernel front end and its host contract.  ASSOC_DONE
// goes out as soon as 802.11 association is complete, SSID/BSSID/LINK-up when
// the association is up (associationUp).
struct AssociationTransition {
  bool assocDone = false;
  bool connected = false;
  bool disconnected = false;
};

inline AssociationTransition associationTransition(const Association &old, const Association &next)
{
  AssociationTransition t;
  bool bssidChanged = false, ssidChanged = old.ssidLength != next.ssidLength;
  for (unsigned i = 0; i < sizeof old.bssid; ++i) bssidChanged = bssidChanged || old.bssid[i] != next.bssid[i];
  for (unsigned i = 0; i < kSsidMax; ++i) ssidChanged = ssidChanged || old.ssid[i] != next.ssid[i];
  t.assocDone = next.associated && (!old.associated || bssidChanged || ssidChanged);
  t.connected = associationUp(next) && (!associationUp(old) || bssidChanged || ssidChanged);
  t.disconnected = !next.associated && (old.associated || old.authorized);
  return t;
}

// A new pending result0 is progress, not another link-down indication.
// Failure before association still needs a down notification; an old live
// association going away always does, independently of the result code.
inline bool associationLinkDownEvent(const Association &old, const Association &next)
{
  return associationTransition(old, next).disconnected ||
         (!next.associated && next.result != 0 && (old.result != next.result || old.generation != next.generation));
}

struct AssociationEvents {
  uint32_t codes[4] = {};
  unsigned count = 0;
};

inline AssociationEvents associationEvents(const Association &old, const Association &next, bool voluntary)
{
  AssociationEvents events;
  const auto transition = associationTransition(old, next);
  const bool down = associationLinkDownEvent(old, next);
  const bool completion = transition.assocDone ||
                          ((old.result != next.result || old.generation != next.generation) && next.result &&
                           (!down || (!voluntary && !old.authorized)));
  if (completion) events.codes[events.count++] = kEvAssocDone;
  if (transition.connected || down) {
    events.codes[events.count++] = kEvLinkChanged;
    events.codes[events.count++] = kEvSsidChanged;
    events.codes[events.count++] = kEvBssidChanged;
  }
  return events;
}

// The interface's apple80211 state (one per interface; the kext keeps it under its lock). No pointer in it: the kext keeps it in
// a data allocation.
struct State {
  bool power = true;              // requested power; the worker owns physical off/on
  Association association;        // current GET state
  Association eventAssociation;   // last notified state: GET polling never consumes an event
  uint16_t associationCapability = 0;
  uint8_t associationRsnLength = 0;
  uint8_t associationRsn[PIANO_WIFI_ASSOC_RSN_MAX] = {};
  // wifi6-he: the chip's own HE capability words (the radio kext hands them over the boundary function; empty and invalid
  // without piano-wifi-he). GET 570 answers them only while an HE association is up.
  bool heCapValid = false;
  uint32_t heCapWords[8] = {};
  bool eventPower = true;
  LinkEvent linkEvent = {};        // event4 and GET156 agree, including a voluntary leave
  uint32_t cursor = 0;            // the next SCAN_RESULT
  bool cacheCleared = false;      // SCANCACHE_CLEAR since the last SCAN_REQ: no result until the next scan
  ScanSnapshot scan;              // the scan list as of the last refresh
  uint8_t mac[6] = {};
  char country[3] = {'X', 'X', 0};   // XX until PianoWifi publishes the firmware regulatory alpha2
  uint32_t gaps = kGapDefault;       // A/B bits for this round's 207 and 51 responses
  uint32_t scanRequests = 0, resultsServed = 0, listEnds = 0, powerSets = 0;
  uint32_t accept = kAcceptDefault;   // kAccept*: how requests without a layout of ours are answered (a runtime switch, M1b)
  uint32_t acceptedUnknown = 0;   // requests answered only because of `accept`
  uint32_t sheng = 0;             // kSheng*: the UniXNU-sheng binding bits above (a runtime switch)
  bool awdlEnabled = false;       // PianoAwdl has registered a VIRTUAL_IF_CREATE handler: caps bit 32 and IOC 94
  bool sae = false;              // the SAE lane's switch (piano-wifi-sae), read before each request: the three capability bits
                                 // marked for the lane (kCapBits) are advertised exactly while it is on
  uint64_t nowNs = 0;             // the request's time (mach_continuous_time in ns): the scan records' TIMESTAMP
  uint8_t leftBssid[6] = {};      // the access point of the association that ended last, heard until leftNs: its entry in the
  uint64_t leftNs = 0;            // list is only as new as the last scan (bssHeardNs)
};

// The entry is the associated network's: its scan record carries the negotiated link. False while not associated, whatever
// address the association still holds, and for every other entry of the list while one is.
inline bool joinedBss(const State &s, const Bss &b)
{
  if (!s.association.associated) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (b.bssid[i] != s.association.bssid[i]) return false;
  return true;
}

// When an entry was last heard: 0 (now) for the joined network, whose beacons the station follows; the end of the association
// for the one it left, so that a leave does not take the network out of the list (W-645); the scan's own stamp for the others.
inline uint64_t bssHeardNs(const State &s, const Bss &b)
{
  if (!b.heardNs || joinedBss(s, b)) return 0;
  for (unsigned i = 0; i < 6; ++i)
    if (b.bssid[i] != s.leftBssid[i]) return b.heardNs;
  return s.leftNs > b.heardNs ? s.leftNs : b.heardNs;
}

// A successful SET19 must notify even when it repeats the boot-on state:
// airportd's event consumer initializes its cached power and scan clients.
// A GET observes state; it cannot substitute for this notification.
inline bool powerEventRequired(const State &s, bool power, bool acceptedSet = false)
{
  return acceptedSet || s.eventPower != power;
}

// Current GET state and last-notified state are separate: a GET arriving
// before the periodic callback cannot swallow a pending link/power event.
inline Association observeAssociation(State &s, const Association &next, bool power, bool emit)
{
  const Association old = s.eventAssociation;
  bool left = s.association.associated && !next.associated;
  for (unsigned i = 0; i < 6; ++i) left = left || (s.association.associated && s.association.bssid[i] != next.bssid[i]);
  if (left) {
    for (unsigned i = 0; i < 6; ++i) s.leftBssid[i] = s.association.bssid[i];
    s.leftNs = s.nowNs;
  }
  s.association = next;
  s.associationCapability = 0;
  s.associationRsnLength = 0;
  s.power = power;
  if (emit) { s.eventAssociation = next; s.eventPower = power; }
  return old;
}

inline Association observeAssociation(State &s, const struct piano_wifi_assoc_snapshot &raw, bool emit)
{
  const auto old = observeAssociation(s, associationFromSnapshot(raw), raw.power != 0, emit);
  s.associationCapability = raw.capability;
  s.associationRsnLength = raw.rsn_length <= sizeof raw.rsn ? raw.rsn_length : 0;
  for (unsigned i = 0; i < s.associationRsnLength; ++i) s.associationRsn[i] = raw.rsn[i];
  return old;
}

// A state as a fresh interface has it, in place (the kext's is a zeroed data allocation, too large for a temporary on the stack).
inline void reset(State &s)
{
  uint8_t *raw = reinterpret_cast<uint8_t *>(&s);
  for (uint32_t i = 0; i < sizeof s; ++i) raw[i] = 0;
  s.power = true;
  s.eventPower = true;
  s.country[0] = 'X';
  s.country[1] = 'X';
  s.gaps = kGapDefault;
  s.accept = kAcceptDefault;
  s.sheng = 0;
}

// The identity strings (the kext's; the host test passes its own).
struct Identity {
  const char *driverVersion;   // "PianoWifi 1.0 (apple80211 M1)"
  const char *hardwareVersion; // "WCN7860"
  const char *devName;         // "PianoWifi"
};

// What the kext does after the answer, outside its lock.
enum : uint32_t {
  kDoSystemKey = 0x10, kDoSystemClear = 0x20,
  kDoPowerChanged = 0x1,   // post kEvPowerChanged
  kDoScanStarted = 0x2,    // request a radio refresh and arm the scan's completion
  kDoDisassociate = 0x8,   // ask the radio worker to tear down and suppress retry
  kDoVirtualIfCreate = 0x40,  // SET 94 for role 6 (AWDL): hand (virtualIfMac, virtualIfRole) to PianoAwdl
  kDoRefreshScan = 0x4,    // (asked before the handler runs for SCAN_REQ: the kext refreshes the snapshot first)
};

struct Answer {
  int error = 0;           // the ioctl's result (0 or an errno)
  uint32_t effects = 0;    // kDo*
  uint32_t wrote = 0;      // bytes copied out (the log line's "wrote")
  bool accepted = false;   // answered by an accept mode, not by a handler of ours
  bool associationProfile = false;  // SET 20 parsed into associationProfileData below
  bool powerOn = false;            // requested SET19 state, published only by the owner
  uint16_t requestedCountry = 0;   // opt-in SET51, applied by the radio worker
  uint32_t associationProblem = kAssociateProblemNone;
  uint32_t associationLayout = 0;
  uint32_t associationHeader0 = 0;
  uint32_t associationHeader4 = 0;
  uint32_t associationHeader8 = 0;
  uint32_t associationHeaderC = 0;
  uint32_t associationCredentialLength = 0;
  uint32_t associationCredentialCipher = 0;
  bool associationHeaderValid = false;
  piano_wifi_profile associationProfileData = {};
  uint32_t virtualIfRole = 0;      // kDoVirtualIfCreate: requested virtual interface role
  uint8_t virtualIfMac[6] = {};    // kDoVirtualIfCreate: requested MAC address
};

// The user-space copies (copyin/copyout in the kext, memcpy in the host test); each returns 0 or an errno.
struct UserIo {
  void *ctx;
  int (*copyIn)(void *ctx, uint64_t from, void *to, uint32_t length);
  int (*copyOut)(void *ctx, const void *from, uint64_t to, uint32_t length);
};

// The scratch buffer the kext gives the handler (never on the stack). It holds
// the complete 27.3 scan record and the larger out-of-line CHANNELS_INFO reply.
constexpr uint32_t kScratchBytes = kChannelsInfoBytes;
static_assert(kScratchBytes >= kScanMultiTypeAt + 4, "a SCAN_REQ_MULTIPLE's head fits the scratch buffer (scanReqInfo)");
static_assert(sizeof(ScanResult) <= kScratchBytes && sizeof(ChannelList) <= kScratchBytes && kVersionBytes <= kScratchBytes &&
              kLqmSummaryBytes <= kScratchBytes, "the scratch buffer holds every answer");

namespace detail {
inline void zero(uint8_t *p, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) p[i] = 0;
}
inline void wipe(volatile uint8_t *p, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) p[i] = 0;
}
inline uint32_t clip(uint32_t a, uint32_t b) { return a < b ? a : b; }
// The answer copied into the caller's buffer, as much as fits (sheng's copy_out): a request without a buffer is refused.
inline int copyOut(Req &rq, const UserIo &io, const void *src, uint32_t size, Answer &a)
{
  if (rq.length == 0 || !rq.data) return kErrInval;
  const uint32_t n = clip(rq.length, size);
  const int e = io.copyOut(io.ctx, src, rq.data, n);
  if (!e) a.wrote = n;
  return e ? kErrFault : 0;
}
// A single value: in req_val when no buffer is given, else {version 1, value} (sheng's answer_value).
inline int value(Req &rq, const UserIo &io, uint32_t v, Answer &a)
{
  if (rq.length == 0 || !rq.data) {
    rq.value = int32_t(v);
    return 0;
  }
  const uint32_t w[2] = {1, v};
  return copyOut(rq, io, w, sizeof w, a);
}
inline int scalar(Req &rq, const UserIo &io, uint32_t v, Answer &a)
{
  rq.value = int32_t(v);
  if (!rq.length || !rq.data) return 0;
  return copyOut(rq, io, &v, sizeof v, a);
}
// Raw bytes, their own length put in req_len (sheng's answer_bytes).
inline int bytes(Req &rq, const UserIo &io, const void *src, uint32_t size, Answer &a)
{
  if (!rq.data) return kErrInval;
  const uint32_t n = clip(rq.length, size);
  rq.length = size;
  const int e = n ? io.copyOut(io.ctx, src, rq.data, n) : 0;
  if (!e) a.wrote = n;
  return e ? kErrFault : 0;
}
// A zeroed answer of the asked length (kAcceptUnknownGets), in scratch-sized pieces; 0 in req_val when no buffer is given.
inline int zeros(Req &rq, const UserIo &io, uint8_t *scratch, uint32_t scratchBytes, Answer &a)
{
  if (rq.length == 0 || !rq.data) {
    rq.value = 0;
    return 0;
  }
  zero(scratch, scratchBytes);
  const uint32_t total = clip(rq.length, 64 * 1024);
  for (uint32_t at = 0; at < total;) {
    const uint32_t n = clip(total - at, scratchBytes);
    if (io.copyOut(io.ctx, scratch, rq.data + at, n)) return kErrFault;
    at += n;
  }
  a.wrote = total;
  rq.length = total;   // what was written, as bytes() does (review F8: a request over 64 KiB is clipped)
  return 0;
}
inline int copyIn(const Req &rq, const UserIo &io, void *dst, uint32_t size)
{
  zero(static_cast<uint8_t *>(dst), size);
  if (!rq.data || !rq.length) return kErrInval;
  return io.copyIn(io.ctx, rq.data, dst, clip(rq.length, size)) ? kErrFault : 0;
}
inline uint32_t strLen(const char *s, uint32_t max)
{
  uint32_t n = 0;
  while (s && n < max && s[n]) ++n;
  return n;
}

inline void associateProblem(Answer &a, uint32_t problem, uint32_t layout)
{
  a.associationProblem = problem;
  a.associationLayout = layout;
  a.error = kErrInval;
}

// Convert airportd's association request into the profile consumed by level 7 and the
// 802.1X client.  Cipher 10 is the passphrase form; cipher 6 is the 32-byte PMK form
// and is represented as the profile's accepted 64 hexadecimal characters.  No input
// bytes are logged; the caller reports only the refusal class or length metadata.
inline bool parseAssociate(const Req &rq, const UserIo &io, Answer &a)
{
  const uint32_t layout = rq.length;
  if (layout != sizeof(AssociateRequestLegacy) && layout != sizeof(AssociateRequest27)) {
    associateProblem(a, kAssociateProblemLayout, layout);
    return false;
  }
  union {
    AssociateRequestLegacy legacy;
    AssociateRequest27 modern;
  } wire = {};
  if (copyIn(rq, io, &wire, sizeof wire)) {
    associateProblem(a, kAssociateProblemLayout, layout);
    return false;
  }
  const uint8_t *raw = reinterpret_cast<const uint8_t *>(&wire);
  auto le32 = [&](uint32_t at) {
    return uint32_t(raw[at]) | uint32_t(raw[at + 1]) << 8 | uint32_t(raw[at + 2]) << 16 |
           uint32_t(raw[at + 3]) << 24;
  };
  a.associationHeader0 = le32(0);
  a.associationHeader4 = le32(4);
  a.associationHeader8 = le32(8);
  a.associationHeaderC = le32(0x0c);
  a.associationCredentialLength = le32(0x40);
  a.associationCredentialCipher = le32(0x44);
  a.associationHeaderValid = true;
  const uint32_t version = layout == sizeof(AssociateRequest27) ? wire.modern.version : wire.legacy.version;
  const AssociateParameters *network = layout == sizeof(AssociateRequest27) ? &wire.modern.network : &wire.legacy.network;
  // Associate2 emits two version-bearing words in the modern record: the record
  // version at 0x00 and the authentication selector at 0x08 (both are one in
  // the 27.3 request).  Keep the legacy check exact, while accepting a modern
  // request whose wrapper preserved the selector word but did not preserve the
  // first word; the rest of the fixed offsets are unchanged.
  const bool modernVersion = layout == sizeof(AssociateRequest27) &&
                             (version == 1 || (version == 0 && a.associationHeader8 == 1));
  if (!modernVersion && version != 1) {
    associateProblem(a, kAssociateProblemVersion, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  // Associate2's selector is open-system (1); the upper word is the upper authentication value of a keyed request (the table
  // above): WPA2_PSK 0x08 is what a real 27.3 menu join sends (wifi-join8, "h0c 00000008"), WPA3_SAE 0x1000 its WPA3 one, and
  // authPath27 says which profile each value of the 27.3 record makes. The legacy record's word is another encoding (its
  // WPA2-Personal is 0x10): there WPA_PSK 0x02, WPA2_PSK 0x08 and 0x10 are the keyed requests, as before 2026-12-08, and
  // nothing else is. Reject a keyed request without an accepted word and an open request with any.
  const uint32_t selector = layout == sizeof(AssociateRequest27) ? a.associationHeader8 : uint32_t(wire.legacy.auth_lower);
  const uint32_t flags = layout == sizeof(AssociateRequest27) ? a.associationHeaderC : uint32_t(wire.legacy.auth_upper);
  const bool modern = layout == sizeof(AssociateRequest27);
  const uint32_t path = modern ? authPath27(flags) : authPathLegacy(flags);
  const bool managed = modern && !network->key_length &&
      (flags == kAuthUpperWpa2 || flags == kAuthUpperSha2568021x);
  if (selector != 1 || (network->key_length ? path == kAuthPathRefused : flags != 0 && !managed)) {
    associateProblem(a, kAssociateProblemAuth, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->ssid_length < 1 || network->ssid_length > kSsidMax) {
    associateProblem(a, kAssociateProblemSsid, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->key_length > sizeof network->key) {
    associateProblem(a, kAssociateProblemKeyLength, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  if (network->key_length && !((network->key_cipher == 6 && network->key_length == 32) ||
                               (network->key_cipher == 10 && network->key_length >= 8 && network->key_length <= 63))) {
    associateProblem(a, kAssociateProblemCipher, layout);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  piano_wifi_profile &p = a.associationProfileData;
  p.magic = PIANO_WIFI_PROFILE_MAGIC;
  p.version = PIANO_WIFI_PROFILE_VERSION;
  // The menu's WPA3 request (WPA3_SAE, FT_SAE) becomes the WPA3-SAE profile, the lane piano-wifi-sae gates at the level-7
  // boundary; the profile rule below refuses a derived PMK in it (a raw PSK is the WPA2 credential). Every other keyed request
  // stays WPA2-PSK.
  p.security = managed ? (flags == kAuthUpperWpa2 ? PianoWifiSecEnterprise : PianoWifiSecEnterprise256)
               : !network->key_length ? PianoWifiSecOpen : path == kAuthPathSae ? PianoWifiSecSae : PianoWifiSecWpa2Psk;
  p.ssid_len = uint8_t(network->ssid_length);
  for (uint32_t i = 0; i < network->ssid_length; ++i) p.ssid[i] = network->ssid[i];
  bool bssid = false;
  for (unsigned i = 0; i < sizeof p.bssid; ++i) {
    p.bssid[i] = network->bssid[i];
    bssid = bssid || network->bssid[i] != 0;
  }
  if (bssid) p.flags |= PianoWifiProfileBssid;
  if (network->key_cipher == 6 && network->key_length == 32) {
    static const char hex[] = "0123456789abcdef";
    p.psk_len = 64;
    for (uint32_t i = 0; i < 32; ++i) {
      p.psk[2 * i] = uint8_t(hex[network->key[i] >> 4]);
      p.psk[2 * i + 1] = uint8_t(hex[network->key[i] & 0xf]);
    }
  } else if (network->key_length) {
    p.psk_len = uint8_t(network->key_length);
    for (uint32_t i = 0; i < network->key_length; ++i) p.psk[i] = network->key[i];
  }
  const char *problem = piano_wifi_profile_problem(&p, sizeof p);
  if (problem) {
    associateProblem(a, kAssociateProblemProfile, layout);
    piano_wifi_profile_wipe(&p);
    wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
    return false;
  }
  a.associationProfile = true;
  a.associationProblem = kAssociateProblemNone;
  a.associationLayout = layout;
  wipe(reinterpret_cast<volatile uint8_t *>(&wire), sizeof wire);
  return true;
}
}  // namespace detail

// The channels this station scans (level 6's list: WifiLink.h, 2.4 GHz 1-13 and the 5 GHz non-radar ones).
inline uint32_t fillChannelList(ChannelList &out, const RegulatorySnapshot *regulatory = nullptr)
{
  detail::zero(reinterpret_cast<uint8_t *>(&out), sizeof out);
  out.version = 1;
  out.count = regulatory ? regulatory->count : kChannelCount;
  static_assert(kWmiChanListMax <= kChannelsMax, "regulatory list fits the Apple channel list");
  for (uint32_t i = 0; i < out.count; ++i) {
    const uint32_t freq = regulatory ? regulatory->channels[i].frequency : kChannelFreqs[i];
    fillChannel(out.list[i], freq, 0);
    if (!regulatory || !regulatory->channels[i].passive) out.list[i].flags |= kChanActive;
  }
  return 8 + 12 * out.count;
}

// The 27.3 CHANNELS_INFO parser reads only the prefix selected by count. Keep
// every reserved byte zero. The channel bitmap uses the same 20-MHz flags as GET27/254.
inline uint32_t fillChannelsInfo(uint8_t *out, uint32_t capacity, const RegulatorySnapshot *regulatory = nullptr)
{
  if (!out || capacity < kChannelsInfoBytes) return 0;
  detail::zero(out, kChannelsInfoBytes);
  out[0] = 1;   // version
  const uint16_t count = uint16_t(regulatory ? regulatory->count : kChannelCount);
  out[kChannelsInfoCountAt] = uint8_t(count);
  out[kChannelsInfoCountAt + 1] = uint8_t(count >> 8);
  for (uint32_t i = 0; i < count; ++i) {
    Channel channel;
    fillChannel(channel, regulatory ? regulatory->channels[i].frequency : kChannelFreqs[i], 0);
    const bool is5g = (channel.flags & kChan5GHz) != 0;
    const uint16_t spec = uint16_t((is5g ? 0xd000u : 0x1000u) | (channel.channel & 0xffu));
    out[kChannelsInfoSpecAt + i * 2u] = uint8_t(spec & 0xffu);
    out[kChannelsInfoSpecAt + i * 2u + 1u] = uint8_t(spec >> 8);
    uint32_t bitmap = channel.flags;
    if (!regulatory || !regulatory->channels[i].passive) bitmap |= kChanActive;
    out[kChannelsInfoChannelAt + i] = uint8_t(channel.channel);
    if (regulatory) {
      out[kChannelsInfoIndoorAt + i] = regulatory->channels[i].indoor;
      out[kChannelsInfoDfsAt + i] = regulatory->channels[i].radar;
      out[kChannelsInfoPassiveAt + i] = regulatory->channels[i].passive;
      // wifi-gap (20261130-gap-wifi-bands): the channel's width facts. GAPS.md 20261116-wifi-re: the 27.3 parser feeds
      // +0x96e/+0xafe to CHANNELINFO_40MHZ/80MHZ (booleans) — all zeros before, because nothing wrote them; there is no 160
      // byte in that parser. The widest real channel block the domain allows decides (WifiAssoc.h regChannelMaxBw).
      out[kChannelsInfo40At + i] = regulatory->channels[i].maxBwMhz >= 40 ? 1 : 0;
      out[kChannelsInfo80At + i] = regulatory->channels[i].maxBwMhz >= 80 ? 1 : 0;
    } else {
      if (is5g && channel.channel != 165) out[kChannelsInfo40At + i] = out[kChannelsInfo80At + i] = 1;
    }
    for (unsigned byte = 0; byte < sizeof bitmap; ++byte)
      out[kChannelsInfoBitmapAt + i * sizeof(uint32_t) + byte] = uint8_t(bitmap >> (8 * byte));
  }
  return kChannelsInfoBytes;
}

// One request. `scratch` holds kScratchBytes. The kext refreshes s.scan first for a SCAN_REQ / SCAN_REQ_MULTIPLE set.
inline Answer handle(State &s, const Identity &id, bool set, Req &rq, const UserIo &io, uint8_t *scratch,
                     const RegulatorySnapshot *regulatory = nullptr, bool countrySet = false)
{
  using namespace detail;
  Answer a;
  zero(scratch, kScratchBytes);
  uint32_t *w = reinterpret_cast<uint32_t *>(scratch);
  if (set) {
    switch (rq.type) {
    case kVirtualIfCreate: {   // wifip2pd asks en0 for awdl0
      if (!s.awdlEnabled) { a.error = kErrUnsupported; return a; }
      uint8_t req[kVirtualIfCreateBytes] = {};
      if (rq.length < sizeof req) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, req, sizeof req))) return a;
      const auto u32 = [&](uint32_t at) {
        return uint32_t(req[at]) | uint32_t(req[at + 1]) << 8 | uint32_t(req[at + 2]) << 16 | uint32_t(req[at + 3]) << 24;
      };
      uint8_t macOr = 0;
      for (unsigned i = 0; i < 6; ++i) macOr |= req[4 + i];
      // 26C5035r's wifip2pd sends version 0 or 1 with role 6 (the donor's live observation).
      if (u32(0) > 1u || u32(12) != kVirtualIfRoleAwdl || macOr == 0u) { a.error = kErrInval; return a; }
      a.virtualIfRole = u32(12);
      for (unsigned i = 0; i < 6; ++i) a.virtualIfMac[i] = req[4 + i];
      a.effects |= kDoVirtualIfCreate;
      return a;
    }
    case kPower: {
      Power p;
      if (rq.length < sizeof p) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, &p, sizeof p))) return a;
      if (p.version != 1 || p.radios != 1 || p.state[0] > 1) { a.error = kErrInval; return a; }
      a.powerOn = p.state[0] != 0;
      ++s.powerSets;
      a.effects |= kDoPowerChanged;
      return a;
    }
    case kScanReq:
    case kScanReqMultiple: {
      if (!s.power) {
        a.error = kErrPowerOff;
        return a;
      }
      // Accepted at once; the answer is the whole list, read after the scan's end (CARD_CAPABILITIES bit 46: the kext's
      // SCAN_DONE, scanEndKind). A live scan runs on the radio meanwhile, one naming networks the list does not name probes
      // for them (scanAskProbes, WifiNameScan.h). The held results (type 3) are the list now.
      s.cursor = 0;
      s.cacheCleared = false;
      ++s.scanRequests;
      a.effects |= kDoScanStarted;
      return a;
    }
    case kScanCacheClear:
      s.scan.count = 0;
      s.cursor = 0;
      s.cacheCleared = true;
      return a;
    case kCountryCode: {
      // SET51 is version1 + alpha2/NUL/pad (8 bytes), unlike GET51.
      uint8_t country[8];
      if (rq.length != sizeof country) { a.error = kErrInval; return a; }
      if ((a.error = copyIn(rq, io, country, sizeof country))) return a;
      if (country[0] != 1 || country[1] || country[2] || country[3] || !validCountryCode(country[4], country[5]) || country[6]) {
        a.error = kErrInval;
        return a;
      }
      if (countrySet) {
        if (country[7] || !isoCountryAlpha2(country[4], country[5])) a.error = kErrInval;
        else a.requestedCountry = countryAlpha2Word(country[4], country[5]);
        return a;
      }
      const char *applied = regulatory ? regulatory->country : s.country;
      if ((regulatory && (!regulatory->valid || (applied[0] == 'X' && applied[1] == 'X'))) ||
          country[4] != uint8_t(applied[0]) || country[5] != uint8_t(applied[1])) a.error = kErrUnsupported;
      return a;
    }
    case kLocale:
    case kPowerSave:
      return a;   // accepted, nothing to change in M1
    case kAssociate:
      if (!s.power) { a.error = kErrPowerOff; return a; }
      // Parse the complete request before acknowledging it.  The front end hands the
      // resulting profile to PianoWifi's level-7 machine after this lock is released.
      a.associationProfile = false;
      a.associationProblem = kAssociateProblemNone;
      a.associationLayout = rq.length;
      (void)parseAssociate(rq, io, a);
      if (a.associationProfile) {
        a.error = 0;
      }
      return a;
    case kDisassociate:
    case kDeauth:
      // Disassociate accepts no data or the extended {version, reason, flush}
      // record. Reason is an Apple policy value, not an IEEE reason to put on air.
      if (rq.length) {
        uint32_t leave[4];
        const uint32_t bytes = rq.type == kDeauth ? 16u : 12u;
        if (rq.length < bytes) { a.error = kErrInval; return a; }
        if ((a.error = copyIn(rq, io, leave, bytes))) return a;
        if (leave[0] != 1) { a.error = kErrInval; return a; }
        if (rq.type == kDisassociate && leave[2]) {
          s.scan.count = s.cursor = 0;
          s.cacheCleared = true;
        }
      }
      a.effects |= kDoDisassociate;
      return a;
    case kCipherKey:
      if (s.association.associated && piano_wifi_managed(s.association.authType)) {
        // Read only the fixed native header here. The verified caller supplies
        // the PMK prefix outside the state lock. Preauthentication is not a join.
        uint32_t fields[4] = {};
        if (rq.length < sizeof fields) { a.error = kErrInval; return a; }
        if ((a.error = copyIn(rq, io, fields, sizeof fields))) return a;
        if (fields[2] != 9) a.error = kErrUnsupported;
        else if (fields[3] || !s.association.linkGeneration) a.error = kErrInval;
        else if (!fields[1]) a.effects |= kDoSystemClear;
        else if (fields[1] == 64 && rq.length >= sizeof fields + fields[1]) a.effects |= kDoSystemKey;
        else a.error = kErrInval;
        return a;
      }
      [[fallthrough]];
    case kAuthType:
    case kRsnIe:
      // The native supplicant owns the join.  airportd may still issue these
      // legacy commands while binding; accept them as an idempotent request
      // and report the real link through the following gets/events.
      a.error = 0;
      return a;
    case kInfraEnumerated:
      if (s.accept & kAcceptInfraEnumerated) {
        a.accepted = true;
        ++s.acceptedUnknown;
        return a;
      }
      a.error = kErrUnsupported;
      return a;
    default:
      if (s.accept & kAcceptUnknownSets) {
        a.accepted = true;
        ++s.acceptedUnknown;
        return a;
      }
      a.error = kErrUnsupported;
      return a;
    }
  }
  switch (rq.type) {
  case kDriverVersion:
  case kHardwareVersion:
  case kStatusDevName: {   // a NUL-terminated string from offset 0, the rest of the buffer zeros
    const char *text = rq.type == kDriverVersion ? id.driverVersion : rq.type == kHardwareVersion ? id.hardwareVersion : id.devName;
    const uint32_t n = strLen(text, kVersionBytes - 1);
    for (uint32_t i = 0; i < n; ++i) scratch[i] = uint8_t(text[i]);
    a.error = copyOut(rq, io, scratch, kVersionBytes, a);
    return a;
  }
  case kCardCapabilities: {
    fillCapabilities(scratch, s.sae, s.awdlEnabled);   // the table kCapBits (22 and 46 always); its three SAE-lane bits follow the lane
    a.error = bytes(rq, io, scratch, kCapBytes, a);
    return a;
  }
  case kPower: {
    const Power p = powerRecord(s.power);
    a.error = copyOut(rq, io, &p, sizeof p, a);
    return a;
  }
  case kLinkChangedEventData:
    a.error = copyOut(rq, io, &s.linkEvent, sizeof s.linkEvent, a);
    return a;
  case kState:
    a.error = value(rq, io, s.association.state, a);
    return a;
  case kOpMode:
    a.error = value(rq, io, s.association.opMode, a);
    return a;
  case kPhyMode: {
    const uint32_t active = s.association.associated ? (s.association.he ? kPhyHe : s.association.vht ? kPhy11ac : kPhy11n) : 0;
    // CoreWiFi requests 12 bytes and uses PHYMODE_ACTIVE from +8. Scalar callers read the mask directly.
    const PhyMode reply = {1, kPhySupported, active};
    a.error = rq.length == sizeof reply && rq.data ? copyOut(rq, io, &reply, sizeof reply, a) : scalar(rq, io, active, a);
    return a;
  }
  case kNoise: {
    Rssi *r = reinterpret_cast<Rssi *>(scratch);
    r->version = 1;
    r->radios = 1;
    for (int i = 0; i < 4; ++i) r->chain[i] = r->extChain[i] = s.association.noise;
    r->aggregate = r->extAggregate = s.association.noise;
    a.error = copyOut(rq, io, r, sizeof *r, a);
    return a;
  }
  case kRssi:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    { Rssi *r = reinterpret_cast<Rssi *>(scratch); r->version = 1; r->radios = 1; r->unit = 0;
      for (int i = 0; i < 4; ++i) r->chain[i] = r->extChain[i] = s.association.rssi;
      r->aggregate = r->extAggregate = s.association.rssi;
      a.error = copyOut(rq, io, r, sizeof *r, a); }
    return a;
  case kChannel: {
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    ChannelAnswer reply = {1, {}};
    fillChannel(reply.channel, s.association.frequency, s.association.channel, operatingWidth(s.association));
    if (rq.length == 0 || !rq.data) a.error = value(rq, io, s.association.channel, a);
    else if (rq.length == sizeof reply) a.error = copyOut(rq, io, &reply, sizeof reply, a);
    else a.error = copyOut(rq, io, &reply.channel, sizeof reply.channel, a);
    return a;
  }
  case kRate:
    a.error = s.association.associated ? scalar(rq, io, s.association.rate, a) : kErrNotAssociated;
    return a;
  case kNss:
    a.error = scalar(rq, io, s.association.associated ? s.association.spatialStreams : 0, a);
    return a;
  case kGuardInterval:
    a.error = scalar(rq, io, s.association.associated ? s.association.shortGuardInterval : 0, a);
    return a;
  case kMcs:
    // Firmware's rate history does not supply a measured MCS index.
    a.error = scalar(rq, io, 0, a);
    return a;
  case kMcsVht: {
    VhtMcs reply = {1, 0, 0, 0, 0};
    if (s.association.associated) {
      reply.spatialStreams = s.association.spatialStreams;
      reply.bandwidth = operatingWidth(s.association);
      reply.guardInterval = s.association.shortGuardInterval;
    }
    a.error = rq.length >= sizeof reply && rq.data ? copyOut(rq, io, &reply, sizeof reply, a) : scalar(rq, io, 0, a);
    return a;
  }
  case kTxNss: {
    const uint32_t nss = s.association.associated ? s.association.spatialStreams : 0;
    // CoreWiFi's direct GET asks for a four-byte scalar. Also support the versioned reply.
    a.error = s.association.associated && rq.length == sizeof nss ? scalar(rq, io, nss, a) : value(rq, io, nss, a);
    return a;
  }
  case kMaxNssForAp:
    a.error = value(rq, io, s.association.associated ? s.association.peerRxStreams : 0, a);
    return a;
  case kLqmConfig:
    a.error = value(rq, io, 0, a);
    return a;
  case kLqmSummary:
    // The offsets and units for transmit telemetry in this raw reply are unverified.
    a.error = copyOut(rq, io, scratch, kLqmSummaryBytes, a);
    return a;
  case kSsid:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    a.error = bytes(rq, io, s.association.ssid, s.association.ssidLength, a);
    return a;
  case kBssid:
    a.error = s.association.associated ? bytes(rq, io, s.association.bssid, sizeof s.association.bssid, a) : kErrNotAssociated;
    return a;
  case kCurrentNetwork:
    if (!s.association.associated) { a.error = kErrNotAssociated; return a; }
    { Bss b = {};
      for (uint32_t i = 0; i < s.scan.count; ++i) {
        const Bss &candidate = s.scan.bss[i];
        bool same = true;
        for (unsigned j = 0; j < 6; ++j) same = same && candidate.bssid[j] == s.association.bssid[j];
        if (same) { b = candidate; break; }
      }
      for (unsigned i = 0; i < 6; ++i) b.bssid[i] = s.association.bssid[i];
      b.ssidLength = s.association.ssidLength; for (unsigned i = 0; i < b.ssidLength; ++i) b.ssid[i] = s.association.ssid[i];
      b.channel = s.association.channel; b.freq = s.association.frequency; b.rssi = s.association.rssi;
      // The selected network can come from a newer scan than the front end's
      // snapshot, or the user can clear that snapshot during association.
      if (s.associationCapability) b.capability = s.associationCapability;
      if (s.associationRsnLength && s.associationRsnLength <= sizeof b.rsn) {
        b.rsnLength = s.associationRsnLength;
        for (unsigned i = 0; i < b.rsnLength; ++i) b.rsn[i] = s.associationRsn[i];
      }
      if (s.association.authType != 1) b.capability |= kDot11CapEss | kDot11CapPrivacy;
      if (s.association.authType == 1) {
        b.capability = uint16_t((b.capability | 0x1) & ~0x10u);
        b.rsnLength = 0;
      }
      if (!b.rateCount) {
        b.rateCount = 1;
        b.rates[0] = uint8_t(s.association.rate > 63 ? 126 : s.association.rate * 2);
      }
      // the joined network's record: the negotiated link's width and capability elements
      const LinkCaps link = linkCaps(s.association);
      ScanResult *r = reinterpret_cast<ScanResult *>(scratch); fillScanResult(*r, b, &link);
      stampScanResult(scratch, s.nowNs);
      a.error = copyOut(rq, io, r, resultBytes(*r), a); }
    return a;
  case kAuthType:
    w[0] = 1; w[1] = 1; w[3] = 0;
    w[2] = s.association.authType == PianoWifiSecEnterprise ? uint32_t(kAuthUpperWpa2)
        : s.association.authType == PianoWifiSecEnterprise256 ? uint32_t(kAuthUpperSha2568021x)
        : s.association.authType == 2 ? 0x10u : 0u;
    a.error = copyOut(rq, io, w, 16, a);
    return a;
  case kRsnIe:
    a.error = s.association.associated ? kErrUnsupported : kErrNotAssociated;
    return a;
  case kAssociateResult:
    a.error = value(rq, io, s.association.result, a);
    return a;
  case kVirtualIfRole:   // an answer may make airportd take the interface for a virtual one: refused unless kAcceptVirtualRole
    if (s.accept & kAcceptVirtualRole) {
      a.accepted = true;
      ++s.acceptedUnknown;
      a.error = value(rq, io, 0, a);
      return a;
    }
    a.error = kErrUnsupported;
    return a;
  case kCountryCode: {
    if (!(s.gaps & kGapCountryCode)) {
      a.error = kErrUnsupported;
      return a;
    }
    char country[3];
    if (regulatory) setRegulatoryCountry(country, regulatory->country, 2);
    a.error = bytes(rq, io, regulatory ? country : s.country, 3, a);
    return a;
  }
  case kChannelsInfo:
    if (!(s.gaps & kGapChannelsInfo)) {
      a.error = kErrUnsupported;
      return a;
    }
    a.error = copyOut(rq, io, scratch, fillChannelsInfo(scratch, kScratchBytes, regulatory), a);
    return a;
  case kSupportedChannels:
  case kHwSupportedChannels: {
    ChannelList *l = reinterpret_cast<ChannelList *>(scratch);
    const uint32_t n = fillChannelList(*l, regulatory);
    a.error = copyOut(rq, io, l, n, a);
    return a;
  }
  case kScanResult: {
    if (!s.power) {
      a.error = kErrPowerOff;
      return a;
    }
    uint64_t heardNs = 0;
    while (!s.cacheCleared && s.cursor < s.scan.count) {
      const Bss &b = s.scan.bss[s.cursor];
      heardNs = bssHeardNs(s, b);
      if (!scanExpired(heardNs, s.nowNs)) break;
      ++s.cursor;
    }
    if (s.cacheCleared || s.cursor >= s.scan.count) {
      s.cursor = 0;
      ++s.listEnds;
      a.error = kErrEndOfResults;
      return a;
    }
    ScanResult *r = reinterpret_cast<ScanResult *>(scratch);
    // the joined network's entry carries the negotiated link (its width and PHY); every other record is the entry's own
    const Bss &b = s.scan.bss[s.cursor];
    const LinkCaps link = linkCaps(s.association);
    fillScanResult(*r, b, joinedBss(s, b) ? &link : nullptr);
    const uint64_t stamp = heardNs && heardNs < s.nowNs ? heardNs : s.nowNs;
    r->ageMs = uint32_t((s.nowNs - stamp) / 1000000);
    stampScanResult(scratch, stamp);
    a.error = copyOut(rq, io, r, resultBytes(*r), a);
    if (a.error) return a;   // the cursor stays where it is: a faulted record is asked for again (review 2026-11-14 F9)
    ++s.cursor;
    ++s.resultsServed;
    return a;
  }
  case kHeCapability:
    // wifi6-he (opt-in): the chip's HE capability, {version, MAC capability word, its extension, PHY capability words 0-2,
    // the MCS supports of the two bands}. Only while an HE association is up and the radio handed its words over; without
    // the lane this falls to the default below, exactly the answer before wifi6-he (zero-filled or unsupported).
    if (s.association.associated && s.association.he && s.heCapValid) {
      w[0] = 1;
      for (unsigned i = 0; i < 8; ++i) w[1 + i] = s.heCapWords[i];
      a.error = copyOut(rq, io, w, 36, a);
      return a;
    }
    [[fallthrough]];
  default:
    if (s.accept & kAcceptUnknownGets) {
      a.accepted = true;
      ++s.acceptedUnknown;
      a.error = zeros(rq, io, scratch, kScratchBytes, a);
      return a;
    }
    a.error = kErrUnsupported;
    return a;
  }
}

// What a SCAN_REQ or SCAN_REQ_MULTIPLE asks for that this driver acts on: the names (none: every network; a name the buffer
// does not hold whole, or of 0 or more than 32 bytes, counts as none) and the scan type (0xffffffff: not read — a short
// buffer). It holds the networks' names (the owner's environment): the kext keeps it in its own object, never on a stack, and
// wipes it once the request is answered (scanAskWipe).
struct ScanAsk {
  uint32_t nameCount = 0;
  uint8_t nameLength[kScanNamesMax] = {};
  uint8_t names[kScanNamesMax][kSsidMax] = {};
  uint32_t scanType = 0xffffffffu;
  ScanChannels channels = kScanEveryChannel;   // none in the request, or a request too short to say: every channel
};
static_assert(sizeof(ScanAsk::names) == kScanNamesMax * kSsidMax, "the names are packed as the radio's pool reads them");

// Reads the request's buffer through `io`, into `scratch` (at least kScanMultiTypeAt + 4 bytes).
inline void scanReqInfo(const Req &rq, const UserIo &io, ScanAsk &ask, uint8_t *scratch)
{
  ask = ScanAsk();
  const bool multiple = rq.type == kScanReqMultiple;
  const uint32_t typeAt = multiple ? kScanMultiTypeAt : kScanReqTypeAt;
  if (rq.length < (multiple ? kScanMultiEntriesAt : kScanReqSsidAt) || detail::copyIn(rq, io, scratch, typeAt + 4)) return;
  auto word = [scratch](uint32_t at) {
    return uint32_t(scratch[at]) | uint32_t(scratch[at + 1]) << 8 | uint32_t(scratch[at + 2]) << 16 |
           uint32_t(scratch[at + 3]) << 24;
  };
  auto take = [&](uint32_t lengthAt, uint32_t bytesAt) {
    const uint32_t length = word(lengthAt);
    if (!length || length > kSsidMax || rq.length < bytesAt + length || ask.nameCount == kScanNamesMax) return;
    ask.nameLength[ask.nameCount] = uint8_t(length);
    for (uint32_t i = 0; i < length; ++i) ask.names[ask.nameCount][i] = scratch[bytesAt + i];
    ++ask.nameCount;
  };
  if (!multiple) {
    take(kScanReqSsidLengthAt, kScanReqSsidAt);
  } else {
    const uint32_t entries = word(kScanMultiCountAt);
    for (uint32_t k = 0; entries <= kScanMultiEntriesMax && k < entries; ++k) {
      const uint32_t at = kScanMultiEntriesAt + k * kScanMultiEntryBytes;
      if (rq.length < at + 8) break;
      take(at + 4, at + 8);
    }
  }
  if (rq.length >= typeAt + 4) ask.scanType = word(typeAt);

  const uint32_t countAt = multiple ? kScanMultiChannelCountAt : kScanReqChannelCountAt, listAt = countAt + 4;
  if (rq.length < listAt || io.copyIn(io.ctx, rq.data + countAt, scratch, 4)) return;
  const uint32_t count = word(0), bytes = count * kScanChannelBytes;
  static_assert(kScanChannelsMax * kScanChannelBytes <= kScratchBytes, "the channel list fits the scratch buffer");
  if (!count || count > kScanChannelsMax || rq.length - listAt < bytes || io.copyIn(io.ctx, rq.data + listAt, scratch, bytes)) return;
  ask.channels = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t channel = word(i * kScanChannelBytes + 4), flags = word(i * kScanChannelBytes + 8);
    if (!channel || channel > 177 || flags & kScanChannelFlag6GHz) continue;
    ask.channels |= scanChannelOfFreq(channel == 14 ? 2484 : channel < 14 ? 2407 + 5 * channel : 5000 + 5 * channel);
  }
}

// Whether an access point of the list says the name (a network that hides its name says none). Only an entry SCAN_RESULT would
// hand over counts: one that is too old answers nobody, so its name is probed for (W-645).
inline bool scanListNames(const State &s, const uint8_t *name, uint32_t length)
{
  for (uint32_t i = 0; i < s.scan.count; ++i) {
    const Bss &b = s.scan.bss[i];
    if (b.hidden || b.ssidLength != length || scanExpired(bssHeardNs(s, b), s.nowNs)) continue;
    bool same = true;
    for (uint32_t k = 0; k < length && same; ++k) same = b.ssid[k] == name[k];
    if (same) return true;
  }
  return false;
}

// Whether a scan goes on the air (the radio on, and not the held results): every live scan does, and its end is reported when
// the radio's scan ended (scanEndKind).
inline bool scanAskLive(const State &s, const ScanAsk &ask) { return s.power && ask.scanType != kScanTypeCached; }

// The names of a live scan that the held list does not say, into `probe` (their count returned): an access point that hides its
// name answers only a probe request that carries it, so the radio's scan for this one probes for them (WifiNameScan.h).
inline uint32_t scanAskProbes(const State &s, const ScanAsk &ask, ScanAsk &probe)
{
  probe = ScanAsk();
  probe.scanType = ask.scanType;
  if (!scanAskLive(s, ask)) return 0;
  for (uint32_t k = 0; k < ask.nameCount && k < kScanNamesMax; ++k) {
    if (scanListNames(s, ask.names[k], ask.nameLength[k])) continue;
    probe.nameLength[probe.nameCount] = ask.nameLength[k];
    for (uint32_t i = 0; i < kSsidMax; ++i) probe.names[probe.nameCount][i] = ask.names[k][i];
    ++probe.nameCount;
  }
  return probe.nameCount;
}

inline void scanAskWipe(ScanAsk &ask)
{
  volatile uint8_t *raw = reinterpret_cast<volatile uint8_t *>(&ask);
  for (uint32_t i = 0; i < sizeof ask; ++i) raw[i] = 0;
}

// The SCAN_DONE (10) the front end owes a live SCAN_REQ / SCAN_REQ_MULTIPLE it accepted, now that the framework waits for it
// before it reads the results (CARD_CAPABILITIES bit 46):
//   held:  the held results (type 3): none — the framework does not wait for them, and a SCAN_DONE nobody waits for would end
//          the next live scan's wait before that scan ran; the radio is not asked either;
//   now:   the radio did not take the scan (not usable, its cooldown): at once, the list as it is;
//   radio: the radio's ticket: when the radio's scan ended and its list was published (ScanCompletions), WifiScanRefresh::kWaitMs
//          at most;
//   named: the same for a scan for names, which may wait for a running scan first: WifiScanRefresh::kNameWaitMs at most.
enum ScanEndKind : uint32_t { kScanEndHeld = 0, kScanEndNow, kScanEndRadio, kScanEndNamed };
inline ScanEndKind scanEndKind(uint32_t scanType, uint64_t ticket, bool named)
{
  return scanType == kScanTypeCached ? kScanEndHeld : !ticket ? kScanEndNow : named ? kScanEndNamed : kScanEndRadio;
}
// The longest the front end waits for that end (ms from the request); 0: at once. Not asked for kScanEndHeld.
inline uint64_t scanEndWaitMs(ScanEndKind kind)
{
  return kind == kScanEndNamed ? WifiScanRefresh::kNameWaitMs : kind == kScanEndRadio ? WifiScanRefresh::kWaitMs : 0;
}

// The user client's request data may ride inside the structure the client passed — kernel memory the kext holds — instead of
// at a user address; their macOS-27.3 finding is that copyout of it faults (their EFAULT fix: memcpy). True, and the offset
// within [base, base+bytes), when the whole of [at, at+n) lies there; the checks are overflow-safe (an at below base or an
// end above bytes cannot wrap into a match).
inline bool shengKernelBuffer(uint64_t at, uint32_t n, const void *base, uint32_t bytes, uint32_t &offset)
{
  // A null/empty descriptor is not a kernel buffer.  Do not turn (nullptr, 0)
  // into a successful match that would call memcpy with a null destination.
  if (!base || !bytes) return false;
  const uint64_t b = reinterpret_cast<uintptr_t>(base);
  if (at < b) return false;
  const uint64_t into = at - b;
  if (into > bytes || n > bytes - into) return false;
  offset = uint32_t(into);
  return true;
}

// ------------------------------------------------------------------------------------------- the log: one line per kind
// A request's kind for the log: its number, direction, length and result. The kext logs each kind once (and counts the rest).
struct Seen {
  static constexpr uint32_t kMax = 192;
  uint64_t keys[kMax] = {};
  uint32_t count = 0, overflow = 0;
  void clear()
  {
    for (uint32_t i = 0; i < kMax; ++i) keys[i] = 0;
    count = overflow = 0;
  }
  // true the first time a kind is seen (and remembered); false after (and when the table is full: counted in overflow)
  bool first(int32_t type, bool set, uint32_t length, int error)
  {
    // The length is folded, not cut (review F10: two requests of the same kind whose lengths differ above 16 bits were one).
    const uint32_t folded = (length ^ (length >> 16)) & 0xffffu;
    const uint64_t key = uint64_t(uint32_t(type)) << 32 | uint64_t(set ? 1u : 0u) << 31 | uint64_t(folded) << 8 |
                         uint64_t(uint32_t(error) & 0xffu);
    for (uint32_t i = 0; i < count; ++i)
      if (keys[i] == key) return false;
    if (count == kMax) {
      ++overflow;
      return false;
    }
    keys[count++] = key;
    return true;
  }
};

}  // namespace a80211
}  // namespace pianowifi
