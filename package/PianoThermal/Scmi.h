// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: SCMI performance protocol (0x13) over the shared-memory channel the CPUCP firmware serves, with the CPUCP mailbox
// as the doorbell. Portable (no IOKit): the kext gives the loads/stores, tests/thermal_host.cpp a model of the platform.
//
// Sources (docs/drivers/thermal.md section 2):
//   - the protocol: Arm System Control and Management Interface, DEN0056 (public specification): the shared-memory transport
//     (channel status at 0x04 bit 0 "free" / bit 1 "error", channel flags 0x10 bit 0 "interrupt on completion", length 0x14 =
//     header + payload bytes, message header 0x18, payload 0x1c; a response's first payload word is the int32 status), the
//     message header (message id [7:0], type [9:8] = 0 command, protocol id [17:10], token [27:18]) and the performance domain
//     management protocol's messages (PROTOCOL_VERSION 0x0, PROTOCOL_ATTRIBUTES 0x1, PERFORMANCE_DOMAIN_ATTRIBUTES 0x3,
//     PERFORMANCE_DESCRIBE_LEVELS 0x4, PERFORMANCE_LIMITS_SET 0x5, PERFORMANCE_LIMITS_GET 0x6,
//     PERFORMANCE_LEVEL_SET 0x7, PERFORMANCE_LEVEL_GET 0x8) with their layouts, v3 (3-word
//     level entries) and v4 (5 words: value, power cost, attributes, indicative frequency kHz, level index; domain attribute bit 25
//     "level indexing mode": LEVEL_SET/GET then take/return the index);
//   - piano's DT: scmi { mboxes = <&cpucp 0>, <&cpucp 2>; shmem = <&scp-sram-section@0>, <@200> }, the SRAM at 0x17b4e000 (two
//     0x200 sections: tx, rx), mailbox@16430000 "qcom,sm8750-cpucp-mbox" reg <0x16430000 0x8000> <0x17830000 0x8000>; the cpus'
//     power-domains "perf" = <&scmi_perf 0> for cpu0-5, <&scmi_perf 1> for cpu6-7 (verified 2026-11-11);
//   - the doorbell: Linux drivers/mailbox/qcom-cpucp-mbox.c read as the specification (GPL: no code taken): a send writes any
//     value to the TX range + 0x100 + 8 * channel + 4; channel 0 -> 0x17830104;
//   - the same SoC, same addresses and the same polled use, hardware-verified on the REDMI K90 (SM8750) XNU port
//     (annibale_cpufreq.c: protocol 4.0, domains "NCC0" 16 levels 384-3532 MHz and "NCC1" 16 levels 1017-4320 MHz, level
//     indexing): facts only, see UPSTREAM.
//   - FastChannel discovery and payloads: Arm DEN0056 sections 4.5.2 and 4.5.3.13 (SCMI 3.2): DESCRIPTOR_FASTCHANNEL
//     returns attributes, rate_limit (a 32-bit minimum spacing in microseconds), the channel address/size, and for a doorbell
//     channel the doorbell address, set and preserve masks; the channel is written, a barrier, the doorbell, a barrier. A fast
//     channel lives in memory the platform designates; on this SoC that is the SCMI shared SRAM and the CPUCP tx mailbox range the
//     DT names (kSramBase/kMboxTx) and the CPUCP DCVS page the firmware itself named (kCpucpDcvsPage), for LEVEL_GET also the
//     receive half (kMboxRx), so a descriptor naming anything else is refused.
// Every mailbox wait is bounded (Channel::freeWaitUs, replyWaitUs).
#ifndef PIANO_THERMAL_SCMI_H
#define PIANO_THERMAL_SCMI_H
#include <stddef.h>
#include <stdint.h>

namespace pianothermal {
namespace scmi {

constexpr uint64_t kShmemTx = 0x17b4e000;   // scp-sram-section@0 ("tx")
constexpr uint32_t kShmemBytes = 0x200;
constexpr uint64_t kMboxTx = 0x17830000;     // mailbox@16430000's second reg
constexpr uint32_t kDoorbell = 0x100 + 8 * 0 + 4;   // channel 0
// Where the DT of this SoC puts the memory the CPUCP shares with the agent: sram@17b4e000 ("mmio-sram", reg 0x400: the tx section @0,
// the rx section @0x200) and mailbox@16430000's second reg (the CPUCP tx range, 0x8000). A fast channel the firmware describes
// must lie inside one of them or in the CPUCP DCVS page below, or it is refused before anything is mapped (mapFastChannel).
constexpr uint64_t kSramBase = 0x17b4e000, kSramBytes = 0x400, kMboxBytes = 0x8000;
// The CPUCP DCVS page: what the CPUCP firmware itself names as its fast channels. pad1 (2026-12-08, r5u9p): DESCRIBE_FASTCHANNEL
// gave channel 0x17842040 for domain 0 and 0x17842144 for domain 1, both in this one 4 KiB page. No DT of this SoC names it (the
// vendor Android DT has no reg between the tx range and cpuss-sleep-stats@17850000) and Android's kernel does not map it either;
// Linux maps whatever the firmware describes (arm_scmi driver.c scmi_common_fastchannel_init checks the size and ioremap's the
// address). The page is taken as the firmware's own and nothing wider: the rest of the 0x17840000 block stays refused.
constexpr uint64_t kCpucpDcvsPage = 0x17842000, kCpucpDcvsBytes = 0x1000;
// The receive half of the mailbox (mailbox@16430000's first reg): only its first page, only for reading, and only for LEVEL_GET.
// Receive slot i is the 64-bit word at 0x100 + 8 * i (Linux qcom-cpucp-mbox.c APSS_CPUCP_RX_MBOX_CMD). DESCRIBE_FASTCHANNEL names
// slots 3 and 4 for the level of domains 0 and 1 (pad2, 2026-12-25: 0x16430118, 0x16430120); stock takes the firmware's own limit
// from slots 5 and 6. The status, clear and enable registers (0x4400, 0x4800, 0x4c00) are outside the page.
constexpr uint64_t kMboxRx = 0x16430000;
constexpr uint32_t kMboxRxBytes = 0x1000;
constexpr uint32_t rxSlot(unsigned i) { return 0x100 + 8 * i; }
constexpr unsigned kRxLevel = 3, kRxLimit = 5;   // of domain 0; the next one is domain 1's

constexpr uint32_t kChanStatus = 0x04, kChanFlags = 0x10, kLength = 0x14, kHeader = 0x18, kPayload = 0x1c;
constexpr uint32_t kStatusFree = 1u << 0, kStatusError = 1u << 1;
constexpr unsigned kPayloadWords = (kShmemBytes - kPayload) / 4;   // 121

constexpr uint8_t kProtocolPerf = 0x13;
enum : uint8_t {
  kVersion = 0x0,
  kAttributes = 0x1,
  kMessageAttributes = 0x2,
  kDomainAttributes = 0x3,
  kDescribeLevels = 0x4,
  kLimitsSet = 0x5,
  kLimitsGet = 0x6,
  kLevelSet = 0x7,
  kLevelGet = 0x8,
  kDescribeFastchannel = 0xb,
};
constexpr uint32_t kMsgFastChannel = 1u << 0, kFcDoorbell = 1u << 0;
// PERFORMANCE_DOMAIN_ATTRIBUTES attributes
constexpr uint32_t kDomSetLimits = 1u << 31, kDomSetLevel = 1u << 30, kDomFastChannel = 1u << 27, kDomLevelIndexing = 1u << 25;

// Transport results beside the SCMI status codes (0 success, -1 not supported, -2 invalid parameters, -3 denied, -4 not found,
// -5 out of range, -6 busy, -7 comms error, -8 generic error, -9 hardware error, -10 protocol error).
enum : int32_t {
  kErrBusy = -100,        // the channel never came free (someone else's message, or the firmware is not serving it)
  kErrTimeout = -101,     // no answer in replyWaitUs
  kErrChannel = -102,     // the channel's error bit
  kErrWrongAnswer = -103, // the answer's header is not our message's
  kErrShort = -104,       // fewer return words than the message has
  kErrNoChannel = -105,
};

inline bool transportFailure(int32_t status) { return status <= kErrBusy && status >= kErrShort; }

inline const char *statusName(int32_t s)
{
  switch (s) {
    case 0: return "success";
    case -1: return "not supported";
    case -2: return "invalid parameters";
    case -3: return "denied";
    case -4: return "not found";
    case -5: return "out of range";
    case -6: return "busy";
    case -7: return "comms error";
    case -8: return "generic error";
    case -9: return "hardware error";
    case -10: return "protocol error";
    case kErrBusy: return "channel never free";
    case kErrTimeout: return "no answer";
    case kErrChannel: return "channel error";
    case kErrWrongAnswer: return "answer to another message";
    case kErrShort: return "short answer";
    case kErrNoChannel: return "no channel";
  }
  return "unknown status";
}

inline uint32_t header(uint8_t message, uint8_t protocol, uint32_t token)
{
  return uint32_t(message) | uint32_t(protocol) << 10 | (token & 0x3ff) << 18;
}
struct Header {
  uint8_t message, type, protocol;
  uint16_t token;
};
inline Header decodeHeader(uint32_t h)
{
  return {uint8_t(h & 0xff), uint8_t((h >> 8) & 3), uint8_t((h >> 10) & 0xff), uint16_t((h >> 18) & 0x3ff)};
}

// The kext's access to the channel (offsets within the tx section) and the doorbell; timing from the caller.
struct Io {
  void *context;
  uint32_t (*read)(void *context, uint32_t offset);
  void (*write)(void *context, uint32_t offset, uint32_t value);
  void (*ring)(void *context);                 // the doorbell (after a barrier)
  uint64_t (*nowUs)(void *context);
  void (*pause)(void *context, uint32_t us);   // short wait while polling
  void (*sleep)(void *context, uint32_t ms) = nullptr;  // optional thread-context wait
};

class Channel {
 public:
  Io io{};
  uint32_t freeWaitUs = 10000, replyWaitUs = 50000;
  // statistics
  uint32_t messages = 0, failures = 0, maxUs = 0;
  uint64_t totalUs = 0;
  int32_t lastError = 0;
  uint8_t lastErrorMessage = 0;
  uint32_t unanswered = 0;      // of the failures: no valid answer (kErr*), the rest are answers with an error status
  int32_t failedStatus = 0;     // the last failure, and its message
  uint8_t failedMessage = 0;
  uint64_t levelSetSpinUs = 0, levelSetSleeps = 0;

  bool ready() const { return io.read && io.write && io.ring && io.nowUs && io.pause; }

  // One command of protocol 0x13: in[0..inWords) out; on return *outWords (at most what it was) return words after the status in
  // out. The SCMI status, or one of kErr*. lastError records a transport failure until the next valid response.
  int32_t call(uint8_t message, const uint32_t *in, unsigned inWords, uint32_t *out, unsigned *outWords, bool sleepAfterSpin = false)
  {
    unsigned room = outWords ? *outWords : 0;
    if (outWords) *outWords = 0;
    if (!ready()) return kErrNoChannel;
    if (inWords > kPayloadWords) return -2;
    const uint64_t start = io.nowUs(io.context);
    const uint32_t h = header(message, kProtocolPerf, token_++);
    int32_t result = 0;
    const bool levelSet = message == kLevelSet;
    const bool maySleep = levelSet && sleepAfterSpin && io.sleep;
    if (!waitFree(start, freeWaitUs, levelSet, maySleep)) {
      result = kErrBusy;
    } else {
      io.write(io.context, kChanStatus, 0);   // ours now: not free, no error
      io.write(io.context, kChanFlags, 0);    // polled: no completion interrupt
      io.write(io.context, kLength, 4 + 4 * inWords);
      io.write(io.context, kHeader, h);
      for (unsigned i = 0; i < inWords; ++i) io.write(io.context, kPayload + 4 * i, in[i]);
      io.ring(io.context);
      if (!waitFree(io.nowUs(io.context), replyWaitUs, levelSet, maySleep)) {
        result = kErrTimeout;
      } else if (io.read(io.context, kChanStatus) & kStatusError) {
        result = kErrChannel;
      } else if (io.read(io.context, kHeader) != h) {
        result = kErrWrongAnswer;
      } else {
        const uint32_t length = io.read(io.context, kLength);
        unsigned got = length >= 8 ? (length - 8) / 4 : 0;
        if (got > kPayloadWords - 1) got = kPayloadWords - 1;
        if (got > room) got = room;
        for (unsigned i = 0; i < got; ++i) out[i] = io.read(io.context, kPayload + 4 + 4 * i);
        if (outWords) *outWords = got;
        result = length >= 8 ? int32_t(io.read(io.context, kPayload)) : kErrShort;
      }
    }
    const uint64_t now = io.nowUs(io.context);
    const uint64_t us = now >= start ? now - start : 0;
    ++messages;
    totalUs += us;
    if (us > maxUs) maxUs = uint32_t(us);
    if (result != 0) {
      ++failures;
      unanswered += transportFailure(result);
      failedStatus = result;
      failedMessage = message;
    }
    lastError = transportFailure(result) ? result : 0;
    lastErrorMessage = lastError ? message : 0;
    return result;
  }

 private:
  bool waitFree(uint64_t from, uint32_t limitUs, bool countSet, bool maySleep)
  {
    constexpr uint32_t kSpinStepUs = 10, kSpinBudgetUs = 50, kSleepStepUs = 1000;
    for (uint64_t waited = 0;;) {
      if (io.read(io.context, kChanStatus) & kStatusFree) return true;
      const uint64_t now = io.nowUs(io.context);
      if (waited >= limitUs || now < from || now - from >= limitUs) return false;
      const uint64_t elapsed = now - from > waited ? now - from : waited;
      if (maySleep && elapsed >= kSpinBudgetUs && limitUs - elapsed >= kSleepStepUs) {
        ++levelSetSleeps;
        io.sleep(io.context, 1);
        waited += kSleepStepUs;
      } else {
        if (countSet) levelSetSpinUs += kSpinStepUs;
        io.pause(io.context, kSpinStepUs);
        waited += kSpinStepUs;
      }
    }
  }
  uint32_t token_ = 0;
};

// ------------------------------------------------------------------------------------------------------------- perf domains
constexpr unsigned kMaxLevels = 32;

struct Level {
  uint32_t key;        // what LEVEL_SET takes and LEVEL_GET returns (the index in indexing mode, else the value)
  uint32_t value;      // performance level value
  uint32_t khz;        // indicative frequency (v4), else value scaled by sustained kHz / sustained level, else value
  uint32_t latencyUs;  // attributes [15:0]
  uint32_t power;      // the level's power cost (word 1 of the entry; the firmware's own figure, logged at start)
};

struct Domain {
  char name[17];
  uint32_t attributes, rateLimitUs, sustainedKhz, sustainedLevel;
  bool indexing, canSet;
  uint8_t count;           // levels, slowest first
  Level levels[kMaxLevels];
  uint8_t sustained;       // index of the fastest level at or under the sustained frequency
};

struct Protocol {
  uint32_t version;        // major [31:16], minor [15:0]
  uint32_t domains;
};

inline int32_t queryProtocol(Channel &ch, Protocol &p)
{
  uint32_t out[4];
  unsigned n = 1;
  p = {};
  int32_t r = ch.call(kVersion, nullptr, 0, out, &n);
  if (r) return r;
  if (n < 1) return kErrShort;
  p.version = out[0];
  n = 4;
  r = ch.call(kAttributes, nullptr, 0, out, &n);
  if (r) return r;
  if (n < 1) return kErrShort;
  p.domains = out[0] & 0xffff;
  return 0;
}

// Insert one level, keeping them slowest first.
inline void addLevel(Domain &d, const Level &l)
{
  if (d.count >= kMaxLevels) return;
  unsigned j = d.count++;
  for (; j > 0 && d.levels[j - 1].khz > l.khz; --j) d.levels[j] = d.levels[j - 1];
  d.levels[j] = l;
}

// The levels of one DESCRIBE_LEVELS answer (out[0] = number of levels: returned [11:0], remaining [31:16]; then the entries).
// Returns the number of entries taken, or -1 when the answer is malformed. remaining is set from the answer.
inline int parseLevels(Domain &d, uint32_t version, const uint32_t *out, unsigned words, uint32_t &remaining)
{
  remaining = 0;
  if (words < 1) return -1;
  const unsigned entry = version >= 0x40000 ? 5 : 3;
  const unsigned returned = out[0] & 0xfff;
  remaining = out[0] >> 16;
  if (1 + returned * entry > words) return -1;
  for (unsigned i = 0; i < returned; ++i) {
    const uint32_t *e = out + 1 + i * entry;
    Level l{};
    l.value = e[0];
    l.power = e[1];
    l.latencyUs = e[2] & 0xffff;
    if (entry == 5 && e[3]) l.khz = e[3];
    else if (d.sustainedLevel && d.sustainedKhz) l.khz = uint32_t(uint64_t(e[0]) * d.sustainedKhz / d.sustainedLevel);
    else l.khz = e[0];
    l.key = (entry == 5 && d.indexing) ? e[4] : e[0];
    addLevel(d, l);
  }
  return int(returned);
}

inline int32_t describeDomain(Channel &ch, uint32_t version, uint32_t domain, Domain &d,
                              uint32_t (&out)[kPayloadWords - 1])
{
  __builtin_memset(&d, 0, sizeof d);
  unsigned n = 8;
  int32_t r = ch.call(kDomainAttributes, &domain, 1, out, &n);
  if (r) return r;
  if (n < 4) return kErrShort;
  d.attributes = out[0];
  d.rateLimitUs = out[1] & 0xfffff;
  d.sustainedKhz = out[2];
  d.sustainedLevel = out[3];
  d.indexing = version >= 0x40000 && (d.attributes & kDomLevelIndexing);
  d.canSet = (d.attributes & kDomSetLevel) != 0;
  if (n >= 8)
    for (unsigned i = 0; i < 16; ++i) d.name[i] = char((out[4 + i / 4] >> (8 * (i % 4))) & 0xff);
  d.name[16] = 0;
  for (uint32_t index = 0; d.count < kMaxLevels;) {
    const uint32_t in[2] = {domain, index};
    n = kPayloadWords - 1;
    r = ch.call(kDescribeLevels, in, 2, out, &n);
    if (r) return r;
    uint32_t remaining = 0;
    const int got = parseLevels(d, version, out, n, remaining);
    if (got <= 0) break;
    index += uint32_t(got);
    if (!remaining) break;
  }
  if (!d.count) return kErrShort;
  d.sustained = uint8_t(d.count - 1);
  if (d.sustainedKhz) {
    d.sustained = 0;
    for (unsigned i = 0; i < d.count; ++i)
      if (d.levels[i].khz <= d.sustainedKhz) d.sustained = uint8_t(i);
  }
  return 0;
}

// The index of a level key; -1 when the domain has no such level.
inline int indexOfKey(const Domain &d, uint32_t key)
{
  for (unsigned i = 0; i < d.count; ++i)
    if (d.levels[i].key == key) return int(i);
  return -1;
}

// DEN0056E 4.5.3.7-8. Both limits use the same wire keys as LEVEL_SET,
// maximum first. A zero SET operand leaves that bound alone.
struct Limits {
  uint32_t maxKey = 0, minKey = 0;
  int maxIndex = -1, minIndex = -1;
  int32_t status = kErrNoChannel;

  int mhz(const Domain &d, int index) const
  {
    return index < 0 || index >= d.count ? -1 : int(d.levels[index].khz / 1000);
  }
};

inline Limits limitsGet(Channel &ch, const Domain &d, uint32_t domain)
{
  Limits result;
  uint32_t out[2];
  unsigned n = 2;
  result.status = ch.call(kLimitsGet, &domain, 1, out, &n);
  if (!result.status && n < 2) result.status = kErrShort;
  if (!result.status) {
    result.maxKey = out[0];
    result.minKey = out[1];
    result.maxIndex = indexOfKey(d, out[0]);
    result.minIndex = indexOfKey(d, out[1]);
  }
  return result;
}

// Only widen the inherited CPU range or one we verified ourselves. A new
// firmware cap may be a platform power or thermal restriction. Leave it alone.
// Selection, thermal cuts and ordinary LEVEL_SET remain the governor's job.
struct CpuLimits {
  Limits range;
  bool inherited = false;
  uint32_t attempts = 0;
  int32_t setStatus = 0;

  void start(Channel &ch, const Domain &d, uint32_t domain)
  {
    range = limitsGet(ch, d, domain);
    inherited = d.canSet && (d.attributes & kDomSetLimits) && range.maxIndex >= 0;
  }

  void refresh(Channel &ch, const Domain &d, uint32_t domain)
  {
    const Limits next = limitsGet(ch, d, domain);
    if (next.status || next.maxKey != range.maxKey) inherited = false;
    range = next;
  }

  // Called only on a guarded governor request, after both clusters' cuts.
  // Return true if the snapshot changed or was refreshed, even on failure.
  bool widen(Channel &ch, const Domain &d, uint32_t domain, unsigned target, unsigned ceiling)
  {
    if (!inherited || !d.canSet || !(d.attributes & kDomSetLimits) || ch.lastError ||
        target > ceiling || ceiling >= d.count || range.maxIndex < 0 || target <= unsigned(range.maxIndex)) return false;
    const uint32_t key = d.levels[ceiling].key;
    if (!key) return false;
    refresh(ch, d, domain);
    if (!inherited) return true;
    const uint32_t in[] = {domain, key, 0};
    ++attempts;
    setStatus = ch.call(kLimitsSet, in, 3, nullptr, nullptr);
    if (setStatus) {
      inherited = false;  // no repeated writes after refusal or ambiguous completion
      if (transportFailure(setStatus)) {
        range = {};
        range.status = setStatus;
      }
      return true;
    }
    range = limitsGet(ch, d, domain);
    inherited = !range.status && range.maxKey == key;
    return true;
  }
};

inline int32_t levelGet(Channel &ch, const Domain &d, uint32_t domain, int &index)
{
  uint32_t out[1];
  unsigned n = 1;
  index = -1;
  const int32_t r = ch.call(kLevelGet, &domain, 1, out, &n);
  if (r) return r;
  if (n < 1) return kErrShort;
  index = indexOfKey(d, out[0]);
  return 0;
}

inline int32_t levelSet(Channel &ch, const Domain &d, uint32_t domain, unsigned index, bool sleepAfterSpin = false)
{
  if (index >= d.count) return -2;
  const uint32_t in[2] = {domain, d.levels[index].key};
  unsigned n = 0;
  return ch.call(kLevelSet, in, 2, nullptr, &n, sleepAfterSpin);
}

inline void ioBarrier()
{
#if defined(__aarch64__)
  __asm__ volatile("dsb sy" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

struct FastChannelDesc {
  bool valid = false;
  bool hasDoorbell = false;
  uint8_t dbWidth = 0;
  uint32_t rateLimitUs = 0;
  uint32_t chanSize = 0;
  uint64_t chanAddr = 0;
  uint64_t dbAddr = 0;
  uint64_t dbSet = 0;
  uint64_t dbPreserve = 0;
};

struct DomainFastChannels {
  FastChannelDesc set;
  FastChannelDesc get;
  int32_t setStatus = -1;
  int32_t getStatus = -1;
};

inline int32_t messageAttributes(Channel &ch, uint8_t messageId, uint32_t &attributes)
{
  attributes = 0;
  const uint32_t in = messageId;
  uint32_t out[1]{};
  unsigned n = 1;
  const int32_t r = ch.call(kMessageAttributes, &in, 1, out, &n);
  if (r) return r;
  if (n < 1) return kErrShort;
  attributes = out[0];
  return 0;
}

inline int32_t describeFastChannel(Channel &ch, uint32_t domain, uint8_t messageId, uint32_t validSize,
                                   bool forceFastAttribute, FastChannelDesc &fc)
{
  fc = {};
  uint32_t msgAttr = 0;
  int32_t r = messageAttributes(ch, messageId, msgAttr);
  if (r) return r;
  if (!(msgAttr & kMsgFastChannel) && !forceFastAttribute) return -1;

  const uint32_t in[2] = {domain, messageId};
  uint32_t out[11]{};
  unsigned n = 11;
  r = ch.call(kDescribeFastchannel, in, 2, out, &n);
  if (r) return r;
  if (n < 5) return kErrShort;

  const uint32_t attr = out[0];
  const uint64_t chanAddr = uint64_t(out[2]) | (uint64_t(out[3]) << 32);
  const uint32_t chanSize = out[4];
  if (chanSize != validSize || !chanAddr || chanAddr % alignof(uint32_t) || chanAddr > UINT64_MAX - chanSize) return -2;

  FastChannelDesc desc{};
  desc.rateLimitUs = out[1];   // rate_limit: the whole word, in microseconds (a mask here would wrap a limit >= 2^20 us to a small one)
  desc.chanSize = chanSize;
  desc.chanAddr = chanAddr;
  if (attr & kFcDoorbell) {
    if (messageId == kLevelGet) return -2;
    if (n < 11) return kErrShort;
    const uint64_t dbAddr = uint64_t(out[5]) | (uint64_t(out[6]) << 32);
    const uint8_t width = uint8_t(1u << ((attr >> 1) & 3u));
    if (!dbAddr || dbAddr % width || dbAddr > UINT64_MAX - width ||
        (dbAddr < chanAddr + chanSize && chanAddr < dbAddr + width)) return -2;
    desc.hasDoorbell = true;
    desc.dbWidth = width;
    desc.dbAddr = dbAddr;
    desc.dbSet = uint64_t(out[7]) | (uint64_t(out[8]) << 32);
    desc.dbPreserve = uint64_t(out[9]) | (uint64_t(out[10]) << 32);
  }
  desc.valid = true;
  fc = desc;
  return 0;
}

inline void describeDomainFastChannels(Channel &ch, const Domain &d, uint32_t domain, DomainFastChannels &out)
{
  out = {};
  if (!(d.attributes & kDomFastChannel)) return;
  out.getStatus = describeFastChannel(ch, domain, kLevelGet, 4, true, out.get);
  if (d.canSet) out.setStatus = describeFastChannel(ch, domain, kLevelSet, 4, false, out.set);
}

template <typename T>
inline void writeDoorbell(volatile void *db, uint64_t set, uint64_t preserve)
{
  auto *reg = static_cast<volatile T *>(db);
  const T mask = T(preserve);
  const T kept = mask ? T(*reg & mask) : 0;
  *reg = T(set) | kept;
}

constexpr uint32_t kWordUs = 12000;   // the firmware has taken a word within 10 ms (docs section 18.4)
struct FastChannel {
  volatile uint32_t *chan = nullptr;
  volatile void *db = nullptr;
  uint8_t dbWidth = 0;
  uint64_t dbSet = 0;
  uint64_t dbPreserve = 0;
  uint32_t rateLimitUs = 0;
  uint64_t lastWriteUs = 0;
  bool wrote = false;
  unsigned last = 0;           // the level last written, once `wrote`

  // A level that is sure to be a new word for the firmware, which may look for a change only: `index`, or the one below it. Below
  // the slowest there is none: then the one above, and the slowest again with the write after.
  unsigned anew(unsigned index) const { return !wrote || last != index ? index : index ? index - 1 : 1; }

  bool ready() const
  {
    if (!chan || reinterpret_cast<uintptr_t>(chan) % alignof(uint32_t)) return false;
    if (!db) return dbWidth == 0;
    return (dbWidth == 1 || dbWidth == 2 || dbWidth == 4 || dbWidth == 8) &&
           reinterpret_cast<uintptr_t>(db) % dbWidth == 0;
  }
};

// [pa, pa + bytes) inside [base, base + size), without overflow.
inline bool inRange(uint64_t pa, uint32_t bytes, uint64_t base, uint64_t size)
{
  return pa >= base && bytes <= size && pa - base <= size - bytes;
}

// The firmware's descriptor may only name memory the DT of this SoC gives to the CPUCP (the SCMI shared SRAM, the CPUCP tx mailbox
// range) or the one DCVS page the firmware itself named (kCpucpDcvsPage). Anything else (a bogus descriptor) would map an unrelated
// page of MMIO or DRAM and the doorbell would write to it.
inline bool fastChannelRangeOk(uint64_t pa, uint32_t bytes)
{
  return inRange(pa, bytes, kSramBase, kSramBytes) || inRange(pa, bytes, kMboxTx, kMboxBytes) ||
         inRange(pa, bytes, kCpucpDcvsPage, kCpucpDcvsBytes);
}

// Map a descriptor the firmware described: the channel, then its doorbell. map(pa, bytes) is the kext's MMIO mapping (0 when it
// fails), unmap(pa) releases a mapping map() made. `reads`: a LEVEL_GET channel, which may lie in the receive page too. Both
// addresses are checked against the SoC's windows first and nothing is mapped for an address outside them; when the doorbell is
// refused or fails after the channel mapped, that map is released again. The result is ready() when both are mapped; refused
// receives the address that was refused (0 when the map itself failed).
template <typename Map, typename Unmap>
inline FastChannel mapFastChannel(const FastChannelDesc &desc, Map map, Unmap unmap, uint64_t &refused, bool reads = false)
{
  refused = 0;
  FastChannel fc{};
  if (!desc.valid) return fc;
  if (!fastChannelRangeOk(desc.chanAddr, desc.chanSize) && !(reads && inRange(desc.chanAddr, desc.chanSize, kMboxRx, kMboxRxBytes))) {
    refused = desc.chanAddr;
    return fc;
  }
  if (desc.hasDoorbell && !fastChannelRangeOk(desc.dbAddr, desc.dbWidth)) {
    refused = desc.dbAddr;
    return fc;
  }
  const uintptr_t chan = map(desc.chanAddr, desc.chanSize);
  if (!chan) return fc;
  uintptr_t db = 0;
  if (desc.hasDoorbell) {
    db = map(desc.dbAddr, desc.dbWidth);
    if (!db) {
      unmap(desc.chanAddr);
      return {};
    }
  }
  fc.chan = reinterpret_cast<volatile uint32_t *>(chan);
  fc.db = reinterpret_cast<volatile void *>(db);
  fc.dbWidth = desc.dbWidth;
  fc.dbSet = desc.dbSet;
  fc.dbPreserve = desc.dbPreserve;
  fc.rateLimitUs = desc.rateLimitUs;
  if (fc.ready()) return fc;
  if (db) unmap(desc.dbAddr);
  unmap(desc.chanAddr);
  return FastChannel{};
}

// As for LEVEL_GET over the mailbox, unknown keys are not usable samples.
inline bool fastLevelGet(const FastChannel &fc, const Domain &d, int &index)
{
  if (!fc.ready()) return false;
  const uint32_t key = *fc.chan;
  ioBarrier();
  index = indexOfKey(d, key);
  return index >= 0;
}

inline bool fastLevelSet(FastChannel &fc, const Domain &d, unsigned index, uint64_t nowUs)
{
  if (!fc.ready() || !d.canSet || index >= d.count || index >= kMaxLevels) return false;
  if (fc.wrote && nowUs >= fc.lastWriteUs && nowUs - fc.lastWriteUs < fc.rateLimitUs) return false;

  *fc.chan = d.levels[index].key;
  ioBarrier();
  switch (fc.dbWidth) {
    case 1: writeDoorbell<uint8_t>(fc.db, fc.dbSet, fc.dbPreserve); break;
    case 2: writeDoorbell<uint16_t>(fc.db, fc.dbSet, fc.dbPreserve); break;
    case 4: writeDoorbell<uint32_t>(fc.db, fc.dbSet, fc.dbPreserve); break;
    case 8: writeDoorbell<uint64_t>(fc.db, fc.dbSet, fc.dbPreserve); break;
  }
  if (fc.db) ioBarrier();
  fc.lastWriteUs = nowUs;
  fc.wrote = true;
  fc.last = index;
  return true;
}

inline int32_t requestLevel(Channel &ch, FastChannel *fc, const Domain &d, uint32_t domain,
                            unsigned index, bool sleepAfterSpin)
{
  if (!d.canSet || index >= d.count || index >= kMaxLevels) return -2;
  if (fc && ch.io.nowUs && fastLevelSet(*fc, d, index, ch.io.nowUs(ch.io.context))) return 0;
  return levelSet(ch, d, domain, index, sleepAfterSpin);
}

// The fastest level at or under khz (0 when even the slowest is faster), the slowest at or over khz (the fastest when none is).
inline unsigned fastestAtMost(const Domain &d, uint32_t khz)
{
  unsigned found = 0;
  for (unsigned i = 0; i < d.count; ++i)
    if (d.levels[i].khz <= khz) found = i;
  return found;
}
inline unsigned slowestAtLeast(const Domain &d, uint32_t khz)
{
  for (unsigned i = 0; i < d.count; ++i)
    if (d.levels[i].khz >= khz) return i;
  return d.count ? d.count - 1 : 0;
}

}  // namespace scmi
}  // namespace pianothermal

#endif
