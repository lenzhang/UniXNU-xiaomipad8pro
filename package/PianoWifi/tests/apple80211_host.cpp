// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the apple80211 requests (WifiApple80211.h, docs/drivers/wifi-menu.md section 5): the layouts' sizes and offsets,
// a model of user space (a buffer at a fake user address, copyin/copyout by memcpy, a fault for an address outside it) asking
// what airportd's bind and the menu ask, and the answers read back field by field: the identity, the power off/on and what it
// stops, the channel list, a scan and its results until the end, the cache clear, the not-associated answers, the unknown
// request, the scan list's address parse and the rebuilt elements, the log's one-line-per-kind table, which callers may set
// (mayRequest), and a scan's names, the ones the radio probes for and the end the front end owes it (scanReqInfo, scanEndKind).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. apple80211_host.cpp -o /tmp/apple80211_host && /tmp/apple80211_host
#include "WifiApple80211.h"
#include "PianoWifiUcTransport.h"
#include "WifiLink.h"
#include "WifiSta.h"
#include "WifiUserControl.h"
#if defined(__has_include) && __has_include(<net/if_media.h>) && !defined(PIANO_WIFI_NO_IF_MEDIA_H)
#include <net/if_media.h>   // the SIOCGIFMEDIA type words wifip2pd tests (PianoWifiMediaDefaultV1)
#else
// BSD/Darwin net/if_media.h values (cross-checked against the real header by PianoWifi80211.h in the kext build).
constexpr uint32_t IFM_ETHER = 0x00000020;
constexpr uint32_t IFM_IEEE80211 = 0x00000080;
constexpr uint32_t IFM_AUTO = 0;
constexpr uint32_t IFM_FDX = 0x00100000;
constexpr uint32_t IFM_NMASK = 0x000000e0;
#endif
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

using namespace pianowifi;
using namespace pianowifi::a80211;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// User space: one buffer at a made-up address.
struct User {
  static constexpr uint64_t kBase = 0x16f000000ull;
  std::vector<uint8_t> mem = std::vector<uint8_t>(8192, 0xa5);
  bool inside(uint64_t at, uint32_t n) const { return at >= kBase && at + n <= kBase + mem.size(); }
};
static int userIn(void *ctx, uint64_t from, void *to, uint32_t n)
{
  User &u = *static_cast<User *>(ctx);
  if (!u.inside(from, n)) return 14;
  std::memcpy(to, u.mem.data() + (from - User::kBase), n);
  return 0;
}
static int userOut(void *ctx, const void *from, uint64_t to, uint32_t n)
{
  User &u = *static_cast<User *>(ctx);
  if (!u.inside(to, n)) return 14;
  std::memcpy(u.mem.data() + (to - User::kBase), from, n);
  return 0;
}

// The IOUserClient SET path owns the staged descriptor in kernel memory.  Its
// copy pair deliberately uses the real address of that allocation, matching
// PianoWifi80211::ucIn's memcpy fallback rather than the fake user address.
struct KernelBuffer {
  std::vector<uint8_t> mem = std::vector<uint8_t>(0x3c30, 0);
  uint64_t base() const { return reinterpret_cast<uint64_t>(mem.data()); }
  bool inside(uint64_t at, uint32_t n) const { return at >= base() && at - base() <= mem.size() && uint64_t(n) <= mem.size() - (at - base()); }
};
static int kernelIn(void *ctx, uint64_t from, void *to, uint32_t n)
{
  KernelBuffer &b = *static_cast<KernelBuffer *>(ctx);
  if (!b.inside(from, n)) return 14;
  std::memcpy(to, b.mem.data() + (from - b.base()), n);
  return 0;
}
static int kernelOut(void *ctx, const void *from, uint64_t to, uint32_t n)
{
  KernelBuffer &b = *static_cast<KernelBuffer *>(ctx);
  if (!b.inside(to, n)) return 14;
  std::memcpy(b.mem.data() + (to - b.base()), from, n);
  return 0;
}

static const Identity kId = {"PianoWifi 1.0 (apple80211 M1)", "WCN7860", "PianoWifi"};

struct Rig {
  User user;
  UserIo io{&user, userIn, userOut};
  State st;
  std::vector<uint8_t> scratch = std::vector<uint8_t>(kScratchBytes);
  Req rq{};
  const RegulatorySnapshot *regulatory = nullptr;
  Answer ask(bool set, int32_t type, uint32_t length, bool buffer = true)
  {
    std::memset(&rq, 0, sizeof rq);
    std::strcpy(rq.name, "en2");
    rq.type = type;
    rq.length = length;
    rq.data = buffer ? User::kBase : 0;
    return handle(st, kId, set, rq, io, scratch.data(), regulatory);
  }
  uint32_t u32(uint32_t at) const
  {
    uint32_t v;
    std::memcpy(&v, user.mem.data() + at, 4);
    return v;
  }
  const uint8_t *at(uint32_t off) const { return user.mem.data() + off; }
  void put16(uint32_t off, uint16_t v) { std::memcpy(user.mem.data() + off, &v, 2); }
  void put32(uint32_t off, uint32_t v) { std::memcpy(user.mem.data() + off, &v, 4); }
  uint32_t wpaFlags = 0x08;   // the upper-auth word of a real 27.3 menu join (wifi-join8 console: "h0c 00000008")
  Answer associate(uint32_t layout = sizeof(AssociateRequest27), uint32_t cipher = 10, uint32_t keyLength = 13)
  {
    std::memset(user.mem.data(), 0, layout);
    const uint32_t network = layout == sizeof(AssociateRequest27) ? 0x10 : 0x0c;
    put32(0, 1);                         // Associate2 record version
    if (layout == sizeof(AssociateRequest27)) {
      put16(4, 2);                       // mode
      put32(8, 1);                       // authentication selector/version word
      put32(0x0c, wpaFlags);             // WPA2/RSN flags for this fixture (0x08 = the captured 27.3 menu join, wifi-join8)
    } else {
      put16(4, 2);                       // legacy mode
      put16(6, 1);                       // open-system selector
      put16(8, 0x10);                    // WPA2-Personal flag
    }
    put32(network, 4);                   // SSID length (the bytes are test-only)
    std::memcpy(user.mem.data() + network + 4, "test", 4);
    const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::memcpy(user.mem.data() + network + 0x24, bssid, sizeof bssid);
    if (keyLength) {
      put32(network + 0x2c, 1);          // credential version
      put32(network + 0x30, keyLength);
      put32(network + 0x34, cipher);
      for (uint32_t i = 0; i < keyLength; ++i) user.mem[network + 0x3c + i] = uint8_t('a' + (i % 20));
    }
    return ask(true, kAssociate, layout);
  }
};

// Replay the request/effect/owner/notification boundary, rather than merely
// checking handle's effect bit. A synchronous OFF completes the modeled
// physical park before it returns and requests the accepted-SET event.
struct PowerRig : Rig {
  WifiUserControl owner;
  WifiBootPower bootGuard;
  PowerRig() { bootGuard.enabled = false; } // existing unrestricted-lifecycle replays
  unsigned powerEvents = 0, downEvents = 0;
  void publish(bool acceptedPowerSet = false) {
    const bool on = owner.reportedPower(owner.read());
    const bool notify = powerEventRequired(st, on, acceptedPowerSet);
    Association next = st.association;
    if (!owner.allowed(owner.read())) { next = {}; next.result = 2; }
    const Association old = observeAssociation(st, next, on, true);
    if (notify) ++powerEvents;
    if (associationLinkDownEvent(old, next)) {
      ++downEvents;
      st.linkEvent = {};
      st.linkEvent.down = 1; // explicit local leave: involuntary/reason remain zero
    }
  }
  Answer control(int32_t type, uint32_t length) {
    Answer a = ask(true, type, length);
    if (!a.error && (a.effects & (kDoPowerChanged | kDoDisassociate))) {
      if (a.effects & kDoDisassociate) owner.disconnect();
      else if (!bootGuard.setPower(owner, a.powerOn)) a.error = EBUSY;
      else if (!a.powerOn) owner.radioOff(owner.read());
      publish(!a.error && (a.effects & kDoPowerChanged) != 0);
    }
    return a;
  }
  void setPowerRecord(bool on) {
    std::memset(user.mem.data(), 0, sizeof(Power));
    put32(0, 1); put32(4, 1); put32(8, on ? 1 : 0);
  }
  bool getPower() {
    const Answer a = ask(false, kPower, sizeof(Power));
    CHECK(!a.error && a.wrote == 24 && u32(0) == 1 && u32(4) == 1);
    CHECK(u32(12) == 0 && u32(16) == 0 && u32(20) == 0);
    // Apple80211GetPower: any nonzero state among the returned radios is ON.
    bool on = false;
    for (uint32_t i = 0; i < u32(4) && i < 4; ++i) on |= u32(8 + 4 * i) != 0;
    return on;
  }
};

static void testPowerAndAvailabilityEvents()
{
  CHECK(kEvPowerChanged == 1 && kEvDriverAvailable == 55);
  Rig r;
  for (bool on : {false, true}) {
    const Power power = powerRecord(on);
    const DriverAvailability availability = driverAvailabilityRecord(on);
    const uint8_t powerBytes[24] = {1, 0, 0, 0, 1, 0, 0, 0, uint8_t(on)};
    const uint8_t availabilityBytes[248] = {0, 0, 0, 0, 0, 0, 0, 0, uint8_t(on)};
    const LinkEvent link = {};
    const auto event1 = bsdEventPayload(1, link, true, &power, &availability);
    const auto event55 = bsdEventPayload(55, link, true, &power, &availability);
    CHECK(event1.data == &power && event1.size == sizeof powerBytes);
    CHECK(event55.data == &availability && event55.size == sizeof availabilityBytes);
    CHECK(std::memcmp(&power, powerBytes, sizeof powerBytes) == 0);
    CHECK(std::memcmp(&availability, availabilityBytes, sizeof availabilityBytes) == 0);
    CHECK(kBsdEventHeaderSize + kBsdEventNameSize + event1.size == 64);
    CHECK(kBsdEventHeaderSize + kBsdEventNameSize + event55.size == kBsdEventMaxSize);
    const auto missing1 = bsdEventPayload(1, link, true, nullptr, &availability);
    const auto missing55 = bsdEventPayload(55, link, true, &power);
    CHECK(!missing1.data && !missing1.size && !missing55.data && !missing55.size);

    observeAssociation(r.st, Association{}, on, false);
    for (uint32_t length : {1u, 8u, 9u, 23u, 24u, 25u}) {
      std::memset(r.user.mem.data(), 0xa5, 26);
      const Answer get = r.ask(false, kPower, length);
      const uint32_t copied = length < sizeof powerBytes ? length : sizeof powerBytes;
      CHECK(!get.error && get.wrote == copied && std::memcmp(r.at(0), powerBytes, copied) == 0);
      for (uint32_t i = copied; i < 26; ++i) CHECK(*r.at(i) == 0xa5);
    }
    CHECK(r.ask(false, kPower, 0).error == kErrInval);
    CHECK(r.ask(false, kPower, 24, false).error == kErrInval);
    std::memcpy(r.user.mem.data(), powerBytes, sizeof powerBytes);
    const unsigned sets = r.st.powerSets;
    CHECK(r.ask(true, kPower, 23).error == kErrInval);
    CHECK(r.ask(true, kPower, 24, false).error == kErrInval);
    r.put32(4, 2);
    CHECK(r.ask(true, kPower, 24).error == kErrInval);
    r.put32(4, 1);
    r.put32(8, 2);
    CHECK(r.ask(true, kPower, 24).error == kErrInval);
    CHECK(r.st.powerSets == sets);
  }

  WifiUserControl owner;
  State state;
  bool adopted = false, firmwareReady = false;
  int posted = -1;
  std::vector<bool> powerEvents, availabilityEvents;
  auto sample = [&](bool emit = true, bool acceptedSet = false, bool forceAvailable = false) {
    const bool power = owner.reportedPower(owner.read());
    const bool notify = powerEventRequired(state, power, acceptedSet);
    observeAssociation(state, Association{}, power, emit);
    if (!emit) return;
    if (notify) powerEvents.push_back(power);
    const bool usable = firmwareReady && !owner.radioStop();
    if (driverAvailabilityEventRequired(adopted, posted, usable, forceAvailable)) {
      posted = int(usable);
      availabilityEvents.push_back(usable);
    }
  };
  sample(true, false, true);
  CHECK(availabilityEvents.empty()); // no airportd adopter
  adopted = true;
  sample(true, false, true);
  sample();
  CHECK(availabilityEvents == std::vector<bool>{false});
  firmwareReady = true;
  sample();
  sample(true, true, true); // repeated SET19 ON and adoption by a new daemon
  CHECK((availabilityEvents == std::vector<bool>{false, true, true}));
  CHECK(powerEvents == std::vector<bool>{true});

  for (unsigned cycle = 0; cycle < 3; ++cycle) {
    const auto powerCount = powerEvents.size();
    const auto availabilityCount = availabilityEvents.size();
    const uint32_t off = owner.setPower(false);
    sample();
    CHECK(state.power && powerEvents.size() == powerCount);
    CHECK(availabilityEvents.size() == availabilityCount + 1 && !availabilityEvents.back());
    firmwareReady = false;
    owner.radioOff(off);
    sample(false);
    sample(false);
    CHECK(!state.power && state.eventPower && powerEvents.size() == powerCount);
    sample(true, true);
    CHECK(powerEvents.size() == powerCount + 1 && !powerEvents.back());
    sample();
    CHECK(powerEvents.size() == powerCount + 1 && availabilityEvents.size() == availabilityCount + 1);

    owner.setPower(true);
    sample(true, true);
    CHECK(powerEvents.size() == powerCount + 2 && powerEvents.back());
    CHECK(availabilityEvents.size() == availabilityCount + 1);
    firmwareReady = true;
    sample();
    sample();
    CHECK(availabilityEvents.size() == availabilityCount + 2 && availabilityEvents.back());
  }
}

static Bss network(uint8_t last, const char *name, uint32_t freq, int32_t rssi, bool rsn)
{
  Bss b;
  const uint8_t addr[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, last};
  std::memcpy(b.bssid, addr, 6);
  b.ssidLength = uint8_t(std::strlen(name));
  std::memcpy(b.ssid, name, b.ssidLength);
  b.freq = freq;
  b.channel = uint16_t(channelOfFreq(freq));
  b.rssi = rssi;
  const uint8_t rates[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6c};
  std::memcpy(b.rates, rates, sizeof rates);
  b.rateCount = sizeof rates;
  if (rsn) {   // RSN: version 1, group CCMP, one pairwise CCMP, one AKM PSK, capabilities 0
    const uint8_t e[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};
    std::memcpy(b.rsn, e, sizeof e);
    b.rsnLength = sizeof e;
  }
  return b;
}

struct RegulatoryRule {
  uint32_t low, high, bandwidth = 20, flags = 0;
};

static std::vector<uint8_t> regulatoryEvent(const char *country, bool extended, uint32_t lower, uint32_t upper,
                                           std::initializer_list<RegulatoryRule> rules)
{
  const uint32_t ruleWords = extended ? kRegRuleExtWords : kRegRuleWords;
  const uint32_t stride = kWmiTlvHeaderBytes + ruleWords * 4;
  std::vector<uint8_t> message(512);
  WmiWriter writer;
  wmiBegin(writer, message.data(), uint32_t(message.size()), extended ? kWmiEvtRegChanListCcExt : kWmiEvtRegChanListCc);
  auto *fixed = wmiStruct(writer, extended ? kWmiTagRegChanListCcExtEvent : kWmiTagRegChanListCcEvent,
                          extended ? kRegExtEventWords : kRegEventWords);
  wmiPut(fixed, 2, uint8_t(country[0]) | uint32_t(uint8_t(country[1])) << 8);
  wmiPut(fixed, 3, 1);
  wmiPut(fixed, 12, lower);
  wmiPut(fixed, 13, upper);
  if (extended) wmiPut(fixed, kRegExtEventWords - 15, uint32_t(rules.size()) - lower - upper);
  auto *array = wmiTlv(writer, kWmiTagArrayStruct, uint32_t(rules.size()) * stride);
  for (const auto &rule : rules) {
    wmiPut(array, 0, ruleWords * 4 | uint32_t(extended ? kWmiTagRegRuleExt : kWmiTagRegRule) << kWmiTlvTagShift);
    wmiPut(array, 1, rule.low | rule.high << 16);
    wmiPut(array, 2, rule.bandwidth);
    wmiPut(array, 3, rule.flags);
    array += stride;
  }
  message.resize(wmiEnd(writer));
  return message;
}

static void checkRegulatoryAnswers(Rig &rig, const char *country, std::initializer_list<Channel> channels)
{
  CHECK(rig.ask(false, kCountryCode, 3).wrote == 3);
  CHECK(std::memcmp(rig.at(0), country, 3) == 0);
  for (const auto request : {kSupportedChannels, kHwSupportedChannels}) {
    const auto reply = rig.ask(false, request, sizeof(ChannelList));
    CHECK(!reply.error && reply.wrote == 8 + sizeof(Channel) * channels.size());
    CHECK(rig.u32(0) == 1 && rig.u32(4) == channels.size());
    uint32_t offset = 8;
    for (const auto &channel : channels) {
      CHECK(rig.u32(offset) == 1);
      CHECK(rig.u32(offset + 4) == channel.channel && rig.u32(offset + 8) == channel.flags);
      offset += sizeof(Channel);
    }
  }
  const auto reply = rig.ask(false, kChannelsInfo, kChannelsInfoBytes);
  CHECK(!reply.error && reply.wrote == kChannelsInfoBytes);
  CHECK((rig.u32(kChannelsInfoCountAt) & 0xffff) == channels.size());
  uint32_t index = 0;
  for (const auto &channel : channels) {
    CHECK(*rig.at(kChannelsInfoChannelAt + index) == channel.channel);
    CHECK(rig.u32(kChannelsInfoBitmapAt + index * 4) == channel.flags);
    CHECK(*rig.at(kChannelsInfoPassiveAt + index) == !(channel.flags & kChanActive));
    CHECK(*rig.at(kChannelsInfoDfsAt + index) == (channel.channel == 52));
    CHECK(*rig.at(kChannelsInfoIndoorAt + index) == (channel.channel == 36));
    CHECK(!*rig.at(kChannelsInfo40At + index) && !*rig.at(kChannelsInfo80At + index));
    ++index;
  }
  CHECK(!*rig.at(kChannelsInfoChannelAt + index));
}

static void testRegulatorySnapshot()
{
  Rig rig;
  rig.user.mem.resize(kChannelsInfoBytes);
  Link link;
  const auto first = regulatoryEvent("DE", true, 1, 4, {{2402, 2422}, {5170, 5190, 20, kRegRuleFlagIndoorOnly | kRegRuleFlagNoIr},
      {5250, 5270, 20, kRegRuleFlagRadar}, {5490, 5510, 20, kRegRuleFlagNo20Mhz}, {5735, 5755, 20, kRegRuleFlagDisabled},
      {5945, 7125, 80}});
  const auto later = regulatoryEvent("JP", false, 1, 0, {{2462, 2482}});
  const auto empty = regulatoryEvent("GB", false, 0, 0, {});
  const auto receive = [&](const auto &event) { linkdetail::onEvent(link, event.data(), uint32_t(event.size()), 0); };
  const auto setCountry = [&](const char *country) {
    const uint8_t wire[] = {1, 0, 0, 0, uint8_t(country[0]), uint8_t(country[1]), 0, 0};
    std::memcpy(rig.user.mem.data(), wire, sizeof wire);
    return rig.ask(true, kCountryCode, sizeof wire).error;
  };

  // The default options still use the legacy property, fixed channels and permissive WMI fallback.
  receive(empty);
  linkdetail::afterPre(link, kLinkRegWait, 0);
  CHECK(link.chanList.count == kAssocChannelCount && !link.chanListFromEvent);
  setRegulatoryCountry(rig.st.country, "DE", 2);
  CHECK(rig.ask(false, kCountryCode, 3).wrote == 3 && std::memcmp(rig.at(0), "DE", 3) == 0);
  CHECK(setCountry("DE") == 0 && setCountry("JP") == kErrUnsupported);
  for (const auto request : {kSupportedChannels, kHwSupportedChannels}) {
    CHECK(rig.ask(false, request, sizeof(ChannelList)).wrote == 8 + 12 * 22);
    CHECK(rig.u32(4) == 22 && rig.u32(16) == (kChan20MHz | kChan2GHz | kChanActive));
  }
  CHECK(rig.ask(false, kChannelsInfo, kChannelsInfoBytes).wrote == kChannelsInfoBytes);
  CHECK((rig.u32(kChannelsInfoCountAt) & 0xffff) == 22);
  CHECK(*rig.at(kChannelsInfoChannelAt + 1) == 2 && *rig.at(kChannelsInfoChannelAt + 13) == 36 &&
        *rig.at(kChannelsInfoChannelAt + 21) == 165);
  CHECK(rig.u32(kChannelsInfoBitmapAt) == (kChan20MHz | kChan2GHz | kChanActive));

  renew(link);
  static RegulatoryPublication publication;
  link.options.regSnap = true;
  link.options.regulatoryGeneration = publication.begin();
  link.options.regulatoryChanged = [](uint64_t generation, const RegDomain &domain, const ChanList &list) {
    publication.update(generation, domain, list);
  };
  rig.regulatory = &publication.snapshot();
  linkdetail::afterPre(link, kLinkRegWait, 0);
  CHECK(!link.chanList.count && !link.request.channelCount && !link.chanListFromEvent);
  checkRegulatoryAnswers(rig, "XX", {});
  CHECK(!rig.regulatory->valid && !rig.regulatory->changedSince(0));
  CHECK(setCountry("DE") == kErrUnsupported && setCountry("XX") == kErrUnsupported);

  receive(first);
  const Channel active24{1, 1, kChan20MHz | kChan2GHz | kChanActive};
  const Channel passive5{1, 36, kChan20MHz | kChan5GHz};
  const Channel dfs5{1, 52, kChan20MHz | kChan5GHz};
  checkRegulatoryAnswers(rig, "DE", {active24, passive5, dfs5});
  const uint64_t notified = rig.regulatory->revision;
  CHECK(rig.regulatory->valid && rig.regulatory->changedSince(0));
  CHECK(kEvCountryCodeChanged == 11 && !bsdEventPayload(kEvCountryCodeChanged, {}, true).size);
  CHECK(setCountry("DE") == 0 && setCountry("JP") == kErrUnsupported);
  CHECK(rig.ask(true, kCountryCode, 3).error == kErrInval);
  CHECK(link.chanList.count == 3 && link.request.channelCount == 3 && link.chanListDirty);
  CHECK(link.request.channels[0] == 2412 && link.request.channels[1] == 5180 && link.request.channels[2] == 5260);

  const auto rejectWord = [&](uint32_t word, uint32_t value) {
    auto rejected = first;
    wmiPut(rejected.data() + kWmiCmdHeaderBytes, word, value);
    receive(rejected);
  };
  rejectWord(1, 1);                          // failed status
  rejectWord(2, 1);                          // wrong PHY
  rejectWord(3, 0);                          // invalid alpha2
  rejectWord(4, 0);                          // no PHY
  rejectWord(14, kRegRulesMax + 1);          // too many 5 GHz rules
  rejectWord(kRegExtEventWords - 14, 2);      // missing extended rules
  rejectWord(0, kRegEventWords * 4 | uint32_t(kWmiTagRegChanListCcExtEvent) << kWmiTlvTagShift);
  rejectWord(kRegExtEventWords + 2, (kRegRuleExtWords * 4) | uint32_t(kWmiTagRegRule) << kWmiTlvTagShift);
  rejectWord(kRegExtEventWords + 2, (kRegRuleWords * 4) | uint32_t(kWmiTagRegRuleExt) << kWmiTlvTagShift);
  rejectWord(kRegExtEventWords + 3, 2422u | 2402u << 16);    // reversed range
  auto truncated = first;
  truncated.pop_back();
  receive(truncated);
  auto trailing = first;
  trailing.push_back(0);
  receive(trailing);
  CHECK(link.badMessages == 12 && !rig.regulatory->changedSince(notified));
  checkRegulatoryAnswers(rig, "DE", {active24, passive5, dfs5});
  CHECK(setCountry("DE") == 0 && setCountry("JP") == kErrUnsupported);

  receive(later);
  checkRegulatoryAnswers(rig, "JP", {{1, 13, kChan20MHz | kChan2GHz | kChanActive}});
  CHECK(rig.regulatory->changedSince(notified));
  CHECK(setCountry("DE") == kErrUnsupported && setCountry("JP") == 0);
  const uint64_t beforeSleep = rig.regulatory->revision;
  const uint64_t beforeSleepGeneration = link.options.regulatoryGeneration;
  publication.invalidate();   // sleepoff / radio power-down
  checkRegulatoryAnswers(rig, "XX", {});
  CHECK(!rig.regulatory->valid && rig.regulatory->changedSince(beforeSleep));
  CHECK(setCountry("JP") == kErrUnsupported && setCountry("XX") == kErrUnsupported);
  receive(later);   // a late event via the stopped transport
  checkRegulatoryAnswers(rig, "XX", {});
  link.options.regulatoryGeneration = publication.begin();   // new firmware after reset
  CHECK(link.options.regulatoryGeneration != beforeSleepGeneration);
  CHECK(!publication.update(beforeSleepGeneration, link.reg, link.chanList));
  checkRegulatoryAnswers(rig, "XX", {});
  receive(empty);
  checkRegulatoryAnswers(rig, "GB", {});
  CHECK(rig.regulatory->valid && !link.chanList.count && !link.request.channelCount);
  CHECK(setCountry("GB") == 0 && setCountry("JP") == kErrUnsupported);

  receive(regulatoryEvent("00", true, 0, 0, {{5945, 7125, 80}}));
  checkRegulatoryAnswers(rig, "XX", {});
  CHECK(rig.regulatory->valid && !link.chanList.count && !link.request.channelCount);
  CHECK(setCountry("XX") == kErrUnsupported);
  receive(regulatoryEvent("JP", true, 1, 1, {{2402, 2482}, {5170, 5835}, {5945, 7125, 80}}));
  CHECK(link.chanList.count == kAssocChannelCount);
  CHECK(rig.ask(false, kChannelsInfo, kChannelsInfoBytes).wrote == kChannelsInfoBytes);
  CHECK((rig.u32(kChannelsInfoCountAt) & 0xffff) == kAssocChannelCount);
  CHECK(*rig.at(kChannelsInfoChannelAt + kAssocChannelCount - 1) == 165);
  CHECK(!*rig.at(kChannelsInfoChannelAt + kAssocChannelCount));
  const uint64_t beforeReset = rig.regulatory->revision;
  link.options.regulatoryGeneration = publication.begin();   // reset while a nonempty domain is published
  checkRegulatoryAnswers(rig, "XX", {});
  CHECK(!rig.regulatory->valid && rig.regulatory->changedSince(beforeReset));
  receive(empty);
  Sta sta;
  sta.env.reg = &link.reg;
  sta.env.chanList = &link.chanList;
  sta.env.regSnap = true;
  StaChoice choice;
  choice.freq = 2412;
  WmiScanRequest scan;
  stadetail::planScan(sta, 2, scan);
  CHECK(!scan.channelCount && !stadetail::channelFacts(sta, choice));
  sta.env.regSnap = false;
  stadetail::planScan(sta, 2, scan);
  CHECK(scan.channelCount == kScanChannelCount24 + kScanChannelCount5);
  CHECK(stadetail::channelFacts(sta, choice));
}

// PianoWifiMediaDefaultV1 (2026-11-30): without piano-wifi-sheng the 802.11 medium is selected, and it is the type wifip2pd
// keeps as a Wi-Fi device ((ifm_current & IFM_NMASK) == IFM_IEEE80211, its "Ignoring en0 because its not a WiFi interface"
// otherwise). The Ethernet answer stays reachable: piano-wifi-sheng=0, machdep.piano_wifi_sheng=0, or no apple80211 front end.
static void testMediaDefault()
{
  CHECK(kShengBootDefault == kShengMedium);
  CHECK(kIfmNetMask == IFM_NMASK && kIfmEther == IFM_ETHER && kIfmIeee80211 == IFM_IEEE80211);
  CHECK(wifip2pdAdopts(IFM_IEEE80211 | IFM_AUTO));
  CHECK(!wifip2pdAdopts(IFM_ETHER | IFM_AUTO | IFM_FDX));   // the medium of sheng mode 0: what wifip2pd ignored
  CHECK(!wifip2pdAdopts(0));
  CHECK(selectedMediumNet(kShengBootDefault, true) == IFM_IEEE80211);
  CHECK(selectedMediumNet(0, true) == IFM_ETHER);                       // piano-wifi-sheng=0 / the sysctl at 0
  CHECK(selectedMediumNet(kShengBootDefault, false) == IFM_ETHER);      // no 802.11 medium published (no apple80211 front end)
  CHECK(selectedMediumNet(kShengAll & ~kShengMedium, true) == IFM_ETHER);   // no other bit selects it
  // the request model keeps its own reset at 0: the boot default is the kext's, applied after reset()
  State st;
  reset(st);
  CHECK(st.sheng == 0);
}

// wifi-gap (20261130-gap-wifi-bands): CHANNELS_INFO's 40MHZ/80MHZ byte arrays carry the domain's AUTO-BW merged width per
// channel (CN's 5150-5350 merge puts the 80 byte on 36-64; the 27.3 parser has no 160 byte), and PHY_MODE's active mode
// follows the association's PHY (11ax on HE, 11ac on VHT, 11n otherwise; 0 idle). Ledger 26 pins Apple's literal bit values.
static void testWifiGapWidthsAndPhy()
{
  RegulatorySnapshot snap;
  snap.valid = true;
  snap.country[0] = 'C';
  snap.country[1] = 'N';
  const uint16_t freqs[] = {2412, 2472, 5180, 5260, 5320, 5745, 5825};
  const uint32_t widths[] = {40, 40, 80, 80, 80, 80, 20};
  snap.count = sizeof freqs / sizeof freqs[0];
  for (uint32_t i = 0; i < snap.count; ++i)
    snap.channels[i] = {freqs[i], false, freqs[i] >= 5260 && freqs[i] <= 5320, false, widths[i]};
  uint8_t info[kChannelsInfoBytes];
  CHECK(fillChannelsInfo(info, sizeof info, &snap) == kChannelsInfoBytes);
  for (uint32_t i = 0; i < snap.count; ++i) {
    CHECK(info[kChannelsInfoChannelAt + i] == channelOfFreq(freqs[i]));
    CHECK(info[kChannelsInfo40At + i] == (widths[i] >= 40));
    CHECK(info[kChannelsInfo80At + i] == (widths[i] >= 80));
    CHECK(info[kChannelsInfoDfsAt + i] == (freqs[i] >= 5260 && freqs[i] <= 5320));
  }
  // without a snapshot: the same arrays, one byte a channel; no 2.4 GHz channel claims 40 or 80 MHz, and 5 GHz ones do but 165
  CHECK(fillChannelsInfo(info, sizeof info, nullptr) == kChannelsInfoBytes);
  CHECK(info[0] == 1 && info[kChannelsInfoChannelAt + 4] == 5 && info[kChannelsInfoChannelAt + 5] == 6);
  CHECK(info[kChannelsInfo40At] == 0 && info[kChannelsInfo80At] == 0 && info[kChannelsInfo40At + 13] == 1 &&
        info[kChannelsInfo80At + 13] == 1 && info[kChannelsInfo80At + 21] == 0);
  auto spec = [&](unsigned i) { return uint16_t(info[kChannelsInfoSpecAt + 2 * i] | info[kChannelsInfoSpecAt + 2 * i + 1] << 8); };
  CHECK(spec(0) == 0x1001 && spec(13) == (0xd000 | 36));
  // the active PHY mode of an association, and Apple's exact 27.3 bit vocabulary (REA ledger 26)
  CHECK(a80211::kPhyHe == 0x100 && kPhyBe == 0x200 && (kPhySupported & a80211::kPhyHe) && !(kPhySupported & kPhyBe));
  CHECK(kChan20MHz == 0x2 && kChan40MHz == 0x4 && kChan80MHz == 0x400 && kChan160MHz == 0x800 && kChanActive == 0x80);
  Rig r;
  CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(4) == kPhySupported && r.u32(8) == 0);
  r.st.association.associated = true;
  CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(8) == kPhy11n);
  r.st.association.vht = true;
  CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(8) == kPhy11ac);
  piano_wifi_assoc_snapshot raw = {};
  raw.associated = 1;
  raw.reserved = 3;   // WifiHtVht.h PhyKind HE
  r.st.association = associationFromSnapshot(raw);
  CHECK(r.st.association.he && !r.st.association.vht);
  CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(4) == kPhySupported && r.u32(8) == a80211::kPhyHe);
  CHECK(r.ask(false, 14, 4).wrote == 4 && r.u32(0) == 0x100);
  r.st.association.associated = false;
  CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(8) == 0);

  // A record of a network that is not the joined one never inherits the associated link's width: the two-argument fillScanResult
  // passes widthMhz=0, so it stays a 20 MHz channel (the joined one's record carries the link: testJoinedRecordCarriesTheLink).
  Bss bss = {};
  bss.freq = 5180;
  bss.channel = 36;
  ScanResult scan;
  fillScanResult(scan, bss);
  CHECK(scan.channel.flags == (kChan20MHz | kChan5GHz));
}

static void testPhyTelemetryAndLqmShapes()
{
  Rig r;
  piano_wifi_assoc_snapshot raw = {};
  raw.version = PIANO_WIFI_ASSOC_SNAPSHOT_VERSION;
  raw.associated = 1;
  raw.reserved = pianowifi::kPhyHe;
  raw.phy_mode = kWmiModeHe80;
  raw.channel_width_mhz = 80;
  raw.rate_mbps = 54;
  raw.spatial_streams = 2;
  raw.short_guard_interval = 1;
  raw.peer_rx_streams = 4;
  r.st.association = associationFromSnapshot(raw);
  CHECK(r.ask(false, 8, 4).wrote == 4 && r.u32(0) == 54);
  CHECK(r.ask(false, 8, 0, false).error == 0 && r.rq.value == 54);
  for (int32_t type : {kTxNss, kMaxNssForAp, kLqmConfig}) {
    const uint32_t expected = type == kTxNss ? 2 : type == kMaxNssForAp ? 4 : 0;
    Answer a = r.ask(false, type, 0, false);
    CHECK(a.error == 0 && !a.accepted && uint32_t(r.rq.value) == expected && r.st.acceptedUnknown == 0);
    a = r.ask(false, type, 8);
    CHECK(a.error == 0 && a.wrote == 8 && !a.accepted && r.u32(0) == 1 && r.u32(4) == expected && r.st.acceptedUnknown == 0);
  }
  for (int32_t type : {55, 57, 196, 353}) {
    const uint32_t expected = type == 55 ? 1 : type == 57 ? 0 : 2;
    Answer a = r.ask(false, type, 0, false);
    CHECK(a.error == 0 && !a.accepted && uint32_t(r.rq.value) == expected);
    a = r.ask(false, type, 4);
    CHECK(a.error == 0 && a.wrote == 4 && !a.accepted && r.u32(0) == expected);
  }
  Answer vht = r.ask(false, 195, 20);
  CHECK(vht.error == 0 && vht.wrote == 20 && !vht.accepted && r.u32(0) == 1 && r.u32(4) == 0 &&
        r.u32(8) == 2 && r.u32(12) == 80 && r.u32(16) == 1 && r.at(20)[0] == 0xa5);
  CHECK(r.ask(false, 195, 0, false).error == 0 && r.rq.value == 0);
  raw.spatial_streams = 1;
  r.st.association = associationFromSnapshot(raw);
  CHECK(r.ask(false, 353, 4).error == 0 && r.u32(0) == 1);
  r.st.association.associated = false;
  CHECK(r.ask(false, 8, 4).error == kErrNotAssociated);
  CHECK(r.ask(false, 353, 4).error == 0 && r.u32(0) == 0);
  for (int32_t type : {55, 57, 195, 196, 259})
    CHECK(r.ask(false, type, 0, false).error == 0 && r.rq.value == 0);
  CHECK(r.ask(false, 195, 20).error == 0 && r.u32(0) == 1 && r.u32(4) == 0 &&
        r.u32(8) == 0 && r.u32(12) == 0 && r.u32(16) == 0);
  CHECK(r.ask(false, 196, 4).wrote == 4 && r.u32(0) == 1);
  CHECK(kLqmSummaryBytes == 5536);
  Answer a = r.ask(false, kLqmSummary, kLqmSummaryBytes);
  CHECK(a.error == 0 && a.wrote == kLqmSummaryBytes && !a.accepted && r.st.acceptedUnknown == 0);
  for (uint32_t i = 0; i < kLqmSummaryBytes; ++i) CHECK(r.at(i)[0] == 0);
  CHECK(r.at(kLqmSummaryBytes)[0] == 0xa5);   // exactly the reply, no scratch overrun into the caller's next byte
  a = r.ask(false, kLqmSummary, 16);
  CHECK(a.error == 0 && a.wrote == 16 && r.u32(0) == 0 && r.u32(12) == 0);
  a = r.ask(false, kLqmSummary, 0, false);
  CHECK(a.error == kErrInval && !a.accepted && r.st.acceptedUnknown == 0);
}

static void testSleepAwareScanResults()
{
  Rig r;
  r.st.power = true;
  r.st.scan.count = 4;
  constexpr uint64_t heard = 1000000000ull;
  r.st.nowNs = heard + kBssRetentionNs;
  for (unsigned i = 0; i < r.st.scan.count; ++i) {
    Bss &b = r.st.scan.bss[i];
    b.bssid[5] = uint8_t(i + 1);
    b.freq = 2437;
  }
  r.st.scan.bss[0].heardNs = heard - 1;  // expired while asleep
  r.st.scan.bss[1].heardNs = heard;      // exactly 120 s old
  r.st.scan.bss[2].heardNs = heard - 1;  // old but currently joined
  r.st.association.associated = true;
  r.st.association.bssid[5] = 3;

  auto result = [&] (uint8_t last, uint32_t age, uint64_t stamp) {
    CHECK(!r.ask(false, kScanResult, kScanResultBytes27).error);
    CHECK(*r.at(0x1c + 5) == last && r.u32(0x84) == age);
    uint64_t actual;
    std::memcpy(&actual, r.at(kScanResultTimestampAt), sizeof actual);
    CHECK(actual == stamp);
  };
  result(2, 120000, heard);
  result(3, 0, r.st.nowNs);
  result(4, 0, r.st.nowNs); // legacy snapshot without a timestamp
  CHECK(r.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);

  // A second read after time has passed must not make the old record fresh again.
  r.st.nowNs += 1000000;
  result(3, 0, r.st.nowNs);
  r.st.association.associated = false;
  r.st.cursor = 0;
  result(4, 0, r.st.nowNs);
}

// ---- the joined network's scan record carries the negotiated link (the Wi-Fi PHY report, REA r2) ----
// The system report's "Current Network Information" is read from the dictionary IO80211 builds from a scan record's elements:
// 27.3's __parseIEs takes the HT element (45) only at exactly 26 bytes (HT_CAPS_IE), the VHT one (191) only at exactly 12
// (VHT_CAPS), the HE one (255) by its element-ID extension 35 (HE_CAP), and the report names n, ac and ax by their presence
// alone; the width is the record's channel flags (0x2, 0x4, 0x400, 0x800). Both were read statically from the 27.3 shared cache
// and the host's reporter; `reportCaps` is what they take, element for element.
struct CapsSeen { bool ht = false, vht = false, he = false; uint32_t htAt = 0, vhtAt = 0, heAt = 0; };

static CapsSeen reportCaps(const ScanResult &r)
{
  CapsSeen s;
  for (uint32_t at = 0; at + 2 <= r.elementsLength;) {
    const uint8_t *e = r.elements + at;
    const uint32_t bytes = 2u + e[1];
    if (bytes > r.elementsLength - at) break;
    if (e[0] == 45 && e[1] == 26) { s.ht = true; s.htAt = at; }
    if (e[0] == 191 && e[1] == 12) { s.vht = true; s.vhtAt = at; }
    if (e[0] == 255 && e[1] >= 1 && e[2] == 35) { s.he = true; s.heAt = at; }
    at += bytes;
  }
  return s;
}

static bool elementIs(const ScanResult &r, uint32_t at, std::initializer_list<uint8_t> bytes)
{
  return at + bytes.size() <= r.elementsLength && std::memcmp(r.elements + at, bytes.begin(), bytes.size()) == 0;
}

// Four networks around the joined one (index 1); the association is the snapshot's, as the front end takes it. `kind` is the
// PHY the join negotiated (WifiHtVht.h PhyKind: 0 legacy, 1 HT, 2 VHT, 3 HE), `widthMhz` the width it chose.
struct JoinedRig : Rig {
  JoinedRig(uint8_t kind, uint16_t widthMhz, uint32_t freq = 5180, uint16_t phyMode = 0, uint16_t centerMhz = 0)
  {
    st.scan.bss[0] = network(1, "two-four", 2437, -61, true);
    st.scan.bss[1] = network(2, "joined", freq, -48, true);
    st.scan.bss[2] = network(3, "other-five", 5240, -55, true);
    const uint8_t h2e[] = {244, 2, 0x20, 0x00};
    std::memcpy(st.scan.bss[2].rsnxe, h2e, sizeof h2e);
    st.scan.bss[2].rsnxeLength = sizeof h2e;
    st.scan.bss[3] = network(4, "open", 5180, -70, false);
    st.scan.count = 4;
    piano_wifi_assoc_snapshot raw = {};
    raw.version = PIANO_WIFI_ASSOC_SNAPSHOT_VERSION;
    raw.power = raw.associated = raw.authorized = 1;
    raw.state = kStateRun;
    raw.ssid_length = st.scan.bss[1].ssidLength;
    std::memcpy(raw.ssid, st.scan.bss[1].ssid, raw.ssid_length);
    std::memcpy(raw.bssid, st.scan.bss[1].bssid, sizeof raw.bssid);
    raw.channel = st.scan.bss[1].channel;
    raw.frequency_mhz = st.scan.bss[1].freq;
    raw.rssi_dbm = st.scan.bss[1].rssi;
    raw.reserved = kind;
    raw.channel_width_mhz = widthMhz;
    raw.phy_mode = phyMode;
    raw.center_frequency_mhz = centerMhz;
    st.association = associationFromSnapshot(raw);
  }
  // The next SCAN_RESULT is exactly the entry's own record: what the two-argument fillScanResult writes, the timestamp
  // included, and not one byte more (the whole 27.3 record against a zeroed one).
  bool nextIsOwnRecord()
  {
    const uint32_t i = st.cursor;
    std::memset(user.mem.data(), 0xa5, user.mem.size());
    if (ask(false, kScanResult, kScanResultBytes27).error) return false;
    std::vector<uint8_t> want(kScanResultBytes27, 0);
    ScanResult own = {};
    fillScanResult(own, st.scan.bss[i]);
    std::memcpy(want.data(), &own, sizeof own);
    stampScanResult(want.data(), st.nowNs);
    return std::memcmp(user.mem.data(), want.data(), kScanResultBytes27) == 0 && user.mem[kScanResultBytes27] == 0xa5;
  }
  // SCAN_RESULT into `out`: false when the list ended
  bool next(ScanResult &out)
  {
    if (ask(false, kScanResult, kScanResultBytes27).error) return false;
    std::memcpy(&out, at(0), sizeof out);
    return true;
  }
};

// HT Capabilities as the joined record carries it: 20 MHz (0x0c) or 20/40 (0x0e) in the capability information, SM power save
// off; then the same 24 bytes for every width.
static const uint8_t kLinkHtBody[] = {0, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static bool linkHtIs(const ScanResult &r, uint32_t at, bool forty)
{
  return r.elements[at] == 45 && r.elements[at + 1] == 26 && r.elements[at + 2] == (forty ? 0x0e : 0x0c) &&
         std::memcmp(r.elements + at + 4, kLinkHtBody, sizeof kLinkHtBody) == 0;
}

// SCAN_RESULT and CURRENT_NETWORK records of the joined network: the negotiated link's three elements and its width flag; the
// other networks' records exactly what they were.
static void testJoinedRecordCarriesTheLink()
{
  constexpr uint32_t kWidths = kChan20MHz | kChan40MHz | kChan80MHz | kChan160MHz;
  // HE80 with no explicit width: GET 4 and the joined record use the radio's PHY mode.
  {
    JoinedRig r(3, 0, 5180, 18, 5210);
    CHECK(r.st.association.he && !r.st.association.vht && r.st.association.channelWidthMhz == 0);
    CHECK(r.ask(false, 4, 12).wrote == 12 && r.u32(0) == 1 && r.u32(4) == 36 && r.u32(8) == 0x410 &&
          r.at(12)[0] == 0xa5);
    CHECK(r.ask(false, 4, 16).wrote == 16 && r.u32(0) == 1 && r.u32(4) == 1 && r.u32(8) == 36 && r.u32(12) == 0x410);
    ScanResult got = {};
    CHECK(r.nextIsOwnRecord());   // (d) the 2.4 GHz network before it: the entry's own record
    CHECK(r.next(got) && got.bssid[5] == 2);
    const CapsSeen seen = reportCaps(got);
    CHECK(seen.ht && seen.vht && seen.he);
    CHECK(got.channel.flags == (kChan80MHz | kChan5GHz) && (got.channel.flags & kWidths) == kChan80MHz);
    // The entry's SSID, rates and RSN element precede the link elements.
    CHECK(seen.htAt == 8 + 10 + 6 + 22 && elementIs(got, 0, {0, 6, 'j', 'o', 'i', 'n', 'e', 'd'}));
    CHECK(elementIs(got, 8, {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24}));
    CHECK(elementIs(got, 18, {50, 4, 0x30, 0x48, 0x60, 0x6c}) && got.elements[24] == 48);
    // HT Capabilities (45): the link's 20/40 bit (set: an 80 MHz channel is built on a 40 MHz one) and SM power save off in the
    // capability information, A-MPDU parameters 0, the receive MCS set every HT access point has (0-7 on one stream) with the
    // transmit set defined by it, nothing else
    CHECK(linkHtIs(got, seen.htAt, true));
    // VHT Capabilities (191): 160 MHz not in the width set; receive, then transmit: MCS 0-7 on one stream, no highest rate
    CHECK(seen.vhtAt == seen.htAt + 28 &&
          elementIs(got, seen.vhtAt, {191, 12, 0, 0, 0, 0, 0xfc, 0xff, 0, 0, 0xfc, 0xff, 0, 0}));
    CHECK(elementIs(got, seen.vhtAt + 14, {192, 5, 1, 42, 0, 0xfc, 0xff}));
    // HE Capabilities (255, extension 35): no MAC capability, the 40/80 MHz bit of 5 GHz in PHY byte 0, the 80 MHz MCS-NSS pair
    CHECK(seen.heAt == seen.vhtAt + 21 &&
          elementIs(got, seen.heAt, {255, 22, 35, 0, 0, 0, 0, 0, 0, 0x04, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfc, 0xff, 0xfc, 0xff}));
    CHECK(got.elementsLength == seen.heAt + 24);
    // CURRENT_NETWORK (the other lane that builds a record of the joined network): the same link
    CHECK(!r.ask(false, kCurrentNetwork, kScanResultBytes27).error);
    ScanResult now = {};
    std::memcpy(&now, r.at(0), sizeof now);
    CHECK(now.channel.flags == (kChan80MHz | kChan5GHz) && now.elementsLength == got.elementsLength &&
          std::memcmp(now.elements, got.elements, got.elementsLength) == 0);
    // (d) the two behind it: the one with the RSNXE spelled as before the change, then the open one
    CHECK(r.next(got) && got.bssid[5] == 3);
    const uint8_t own[] = {0, 10, 'o', 't', 'h', 'e', 'r', '-', 'f', 'i', 'v', 'e', 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
                           0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c,
                           48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0,
                           244, 2, 0x20, 0};
    CHECK(got.elementsLength == sizeof own && std::memcmp(got.elements, own, sizeof own) == 0);
    CHECK(got.channel.flags == (kChan20MHz | kChan5GHz));
    CHECK(r.nextIsOwnRecord() && r.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);
  }

  // ---- (b) an n join at 20 MHz: HT alone and the 20 MHz flag; a 40 MHz one on 2.4 GHz sets the HT element's 20/40 bit
  {
    JoinedRig r(1, 20);
    CHECK(!r.st.association.vht && !r.st.association.he && r.st.association.channelWidthMhz == 20);
    ScanResult got = {};
    CHECK(r.nextIsOwnRecord() && r.next(got) && got.bssid[5] == 2);
    const CapsSeen seen = reportCaps(got);
    CHECK(seen.ht && !seen.vht && !seen.he);
    CHECK(got.channel.flags == (kChan20MHz | kChan5GHz) && (got.channel.flags & kWidths) == kChan20MHz);
    CHECK(seen.htAt == 46 && linkHtIs(got, seen.htAt, false) && got.elementsLength == seen.htAt + 28);
    CHECK(!r.ask(false, kCurrentNetwork, kScanResultBytes27).error);
    ScanResult now = {};
    std::memcpy(&now, r.at(0), sizeof now);
    CHECK(now.channel.flags == (kChan20MHz | kChan5GHz) && now.elementsLength == got.elementsLength &&
          std::memcmp(now.elements, got.elements, got.elementsLength) == 0);
    JoinedRig wide(1, 40, 2437);
    CHECK(wide.nextIsOwnRecord() && wide.next(got) && got.bssid[5] == 2);
    const CapsSeen s40 = reportCaps(got);
    CHECK(s40.ht && !s40.vht && !s40.he && got.channel.flags == (kChan40MHz | kChan2GHz));
    CHECK(linkHtIs(got, s40.htAt, true));
  }

  // ---- an ac join at 80 MHz: HT and VHT, no HE; a legacy join: no element, the record is the entry's own
  {
    JoinedRig r(2, 80, 5180, kWmiModeVht80, 5210);
    ScanResult got = {};
    CHECK(r.nextIsOwnRecord() && r.next(got));
    const CapsSeen seen = reportCaps(got);
    CHECK(seen.ht && seen.vht && !seen.he && got.channel.flags == (kChan80MHz | kChan5GHz));
    CHECK(seen.vhtAt == seen.htAt + 28 && got.elementsLength == seen.vhtAt + 21);
    CHECK(elementIs(got, seen.vhtAt + 14, {192, 5, 1, 42, 0, 0xfc, 0xff}));
    JoinedRig legacy(0, 20);
    for (unsigned i = 0; i < 4; ++i) CHECK(legacy.nextIsOwnRecord());
    CHECK(legacy.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);
  }

  // ---- (c) not associated: the entry that carries the idle association's address is the entry's own record and
  // CURRENT_NETWORK is refused; so is every record while the associated address is not in the list
  {
    JoinedRig r(3, 80);
    r.st.association.associated = false;
    for (unsigned i = 0; i < 4; ++i) CHECK(r.nextIsOwnRecord());
    CHECK(r.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == kErrNotAssociated);
    JoinedRig away(3, 160);
    away.st.association.bssid[0] ^= 0xff;
    for (unsigned i = 0; i < 4; ++i) CHECK(away.nextIsOwnRecord());
  }

  // ---- 160 MHz: both width sets name it and the HE element carries the 160 MHz MCS-NSS pair; 20 MHz names no width;
  // 2.4 GHz's 40 MHz is the HE 2.4 GHz bit
  {
    JoinedRig r(3, 160, 5180, kWmiModeHe160, 5250);
    ScanResult got = {};
    CHECK(r.nextIsOwnRecord() && r.next(got));
    const CapsSeen seen = reportCaps(got);
    CHECK(seen.ht && seen.vht && seen.he && got.channel.flags == (kChan160MHz | kChan5GHz));
    CHECK(linkHtIs(got, seen.htAt, true));
    CHECK(elementIs(got, seen.vhtAt, {191, 12, 0x04, 0, 0, 0, 0xfc, 0xff, 0, 0, 0xfc, 0xff, 0, 0}));
    CHECK(elementIs(got, seen.vhtAt + 14, {192, 5, 2, 50, 0, 0xfc, 0xff}));
    CHECK(elementIs(got, seen.heAt, {255, 26, 35, 0, 0, 0, 0, 0, 0, 0x0c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                     0xfc, 0xff, 0xfc, 0xff, 0xfc, 0xff, 0xfc, 0xff}));
    CHECK(got.elementsLength == seen.heAt + 28);
    JoinedRig narrow(3, 20);
    CHECK(narrow.nextIsOwnRecord() && narrow.next(got));
    const CapsSeen twenty = reportCaps(got);
    CHECK(twenty.ht && twenty.vht && twenty.he && got.channel.flags == (kChan20MHz | kChan5GHz));
    CHECK(linkHtIs(got, twenty.htAt, false));
    CHECK(elementIs(got, twenty.vhtAt, {191, 12, 0, 0, 0, 0}));
    CHECK(elementIs(got, twenty.heAt, {255, 22, 35, 0, 0, 0, 0, 0, 0, 0, 0}));
    JoinedRig two(3, 40, 2437);
    CHECK(two.nextIsOwnRecord() && two.next(got));
    const CapsSeen forty = reportCaps(got);
    CHECK(forty.he && got.channel.flags == (kChan40MHz | kChan2GHz) && linkHtIs(got, forty.htAt, true));
    CHECK(elementIs(got, forty.heAt, {255, 22, 35, 0, 0, 0, 0, 0, 0, 0x02, 0}));
  }

  // ---- (e) the elements stay inside the record's element area: the widest entry the list keeps (a 32-byte name, 16 rates, an
  // RSN element of 64 bytes, an RSNXE of 18) on an HE 160 MHz link
  {
    JoinedRig r(3, 160, 5180, kWmiModeHe160, 5250);
    Bss &full = r.st.scan.bss[1];
    std::memset(full.ssid, 'x', kSsidMax);
    full.ssidLength = kSsidMax;
    std::memset(full.rates, 0x82, sizeof full.rates);
    full.rateCount = sizeof full.rates;
    uint8_t *rsn = full.rsn;
    std::memset(rsn, 0, sizeof full.rsn);
    rsn[0] = 48;
    rsn[1] = sizeof full.rsn - 2;
    rsn[2] = 1;
    rsn[5] = 0x0f; rsn[6] = 0xac; rsn[7] = 4;    // the group suite: CCMP
    rsn[8] = 4;                                  // four pairwise suites
    for (unsigned i = 0; i < 4; ++i) { rsn[10 + 4 * i + 1] = 0x0f; rsn[10 + 4 * i + 2] = 0xac; rsn[10 + 4 * i + 3] = 4; }
    rsn[26] = 3;                                 // three AKMs
    for (unsigned i = 0; i < 3; ++i) { rsn[28 + 4 * i + 1] = 0x0f; rsn[28 + 4 * i + 2] = 0xac; rsn[28 + 4 * i + 3] = 2; }
    rsn[42] = 1;                                 // one PMKID
    std::memset(rsn + 44, 0x5a, 16);
    rsn[61] = 0x0f; rsn[62] = 0xac; rsn[63] = 6; // the group-management suite: BIP
    full.rsnLength = sizeof full.rsn;
    std::memset(full.rsnxe, 0x33, sizeof full.rsnxe);
    full.rsnxe[0] = 244;
    full.rsnxe[1] = sizeof full.rsnxe - 2;
    full.rsnxeLength = sizeof full.rsnxe;
    r.st.association.ssidLength = kSsidMax;   // the joined network's name in the association, the same 32 bytes
    std::memset(r.st.association.ssid, 'x', kSsidMax);
    CHECK(rsnElementBytes(full) == sizeof full.rsn && rsnxeElementBytes(full) == sizeof full.rsnxe);
    CHECK(r.nextIsOwnRecord());
    std::memset(r.user.mem.data(), 0, r.user.mem.size());
    ScanResult got = {};
    CHECK(r.next(got) && got.bssid[5] == 2);
    // The name, rates, RSN and RSNXE precede HT, VHT Capabilities, VHT Operation and HE.
    CHECK(got.elementsLength == (2 + kSsidMax) + 10 + 10 + 64 + 18 + 28 + 14 + 7 + 28);
    CHECK(got.elementsLength < sizeof got.elements && got.elementsLength < 0x801);   // IO80211's bound: at most 2048
    const CapsSeen seen = reportCaps(got);
    CHECK(seen.ht && seen.vht && seen.he && got.channel.flags == (kChan160MHz | kChan5GHz));
    // every element whole, and the walk ending exactly at the length
    for (uint32_t at = 0; at < got.elementsLength; at += 2u + got.elements[at + 1])
      CHECK(at + 2 + got.elements[at + 1] <= got.elementsLength);
    // past the elements to the end of the 27.3 record: zeros but the timestamp, and nothing after the record
    bool clean = true;
    for (uint32_t i = 0x8c + got.elementsLength; i < kScanResultBytes27; ++i) {
      const bool stamp = i >= kScanResultTimestampAt && i < kScanResultTimestampAt + 8;
      if (!stamp && r.at(i)[0] != 0) clean = false;
    }
    CHECK(clean && r.at(kScanResultBytes27)[0] == 0);
    CHECK(!r.ask(false, kCurrentNetwork, kScanResultBytes27).error);
    ScanResult now = {};
    std::memcpy(&now, r.at(0), sizeof now);
    CHECK(now.elementsLength == got.elementsLength && std::memcmp(now.elements, got.elements, got.elementsLength) == 0);
    CHECK(r.nextIsOwnRecord() && r.nextIsOwnRecord());   // (d) the two behind the widest one
    // Smaller buffers omit each element that does not fit intact.
    const LinkCaps link = linkCaps(r.st.association);
    CHECK(link.ht && link.vht && link.he && link.widthMhz == 160 && link.band5);
    uint8_t out[256];
    std::memset(out, 0xee, sizeof out);
    const uint32_t all = buildElements(full, out, sizeof out, nullptr, &link);
    CHECK(all == got.elementsLength && std::memcmp(out, got.elements, all) == 0);
    const uint32_t base = all - 28 - 14 - 7 - 28;
    struct Room { uint32_t capacity, kept; };
    const Room rooms[] = {{all - 1, base + 28 + 14 + 7}, {base + 28 + 14 + 6, base + 28 + 14},
                          {base + 28 + 13, base + 28 + 7}, {base + 27, base + 14 + 7}, {base - 1, base - 18 + 14}};
    // every element kept is one of the record's, whole (a later element may sit where a skipped one would have been)
    auto keptAreTheRecords = [&](uint32_t kept) {
      bool ok = true;
      for (uint32_t at = 0; at < kept; at += 2u + out[at + 1]) {
        const uint32_t bytes = 2u + out[at + 1];
        const bool whole = at + bytes <= kept;
        bool found = false;
        for (uint32_t g = 0; whole && g + bytes <= got.elementsLength; g += 2u + got.elements[g + 1])
          found = found || std::memcmp(got.elements + g, out + at, bytes) == 0;
        ok = ok && whole && found;
      }
      return ok;
    };
    for (const Room &room : rooms) {
      std::memset(out, 0xee, sizeof out);
      const uint32_t kept = buildElements(full, out, room.capacity, nullptr, &link);
      bool untouched = true;
      for (uint32_t i = kept; i < sizeof out; ++i) untouched = untouched && out[i] == 0xee;
      CHECK(kept == room.kept && keptAreTheRecords(kept) && untouched);
    }
  }
}

// Who may set (mayRequest, the upstream fork's babc411 on this tree's boundary): the entitled processes, the kernel and root set
// anything (the radio, a join, the country); everyone else nothing; every caller gets.
static void testCallers()
{
  const Caller other, root{false, false, true}, entitled{false, true, false}, kernel{true, false, false};
  for (int32_t type : {int32_t(kPower), int32_t(kAssociate), int32_t(kDisassociate), int32_t(kScanReq),
                       int32_t(kScanReqMultiple), int32_t(kCountryCode), int32_t(kScanCacheClear)}) {
    (void)type;   // the gate is the same for every request: a set changes the radio, a get does not
    CHECK(mayRequest(other, false) == 0 && mayRequest(other, true) == kErrAccess);
    CHECK(mayRequest(entitled, true) == 0 && mayRequest(kernel, true) == 0 && mayRequest(root, true) == 0);
    CHECK(mayRequest(entitled, false) == 0 && mayRequest(kernel, false) == 0 && mayRequest(root, false) == 0);
  }
  const Caller rootEntitled{false, true, true};
  CHECK(mayRequest(rootEntitled, true) == 0);
  CHECK(kErrAccess == EACCES && std::strcmp(kWlanEntitlement, "com.apple.wlan.authentication") == 0);
}

// The names a scan asks for (scanReqInfo for SCAN_REQ and SCAN_REQ_MULTIPLE), those of them the list does not name
// (scanAskProbes: the radio probes for them, WifiNameScan.h), and the end the front end owes each scan (scanEndKind).
static void testScanAsks()
{
  Rig r;
  auto multi = [&r](std::initializer_list<const char *> names, uint32_t type, uint32_t length) {
    std::memset(r.user.mem.data(), 0, 0x400);
    r.put32(kScanMultiCountAt, uint32_t(names.size()));
    uint32_t k = 0;
    for (const char *n : names) {
      const uint32_t at = kScanMultiEntriesAt + k++ * kScanMultiEntryBytes;
      r.put32(at, 1);
      r.put32(at + 4, uint32_t(std::strlen(n)));
      std::memcpy(r.user.mem.data() + at + 8, n, std::strlen(n));
    }
    r.put32(kScanMultiTypeAt, type);
    r.rq = {};
    r.rq.type = kScanReqMultiple;
    r.rq.length = length;
    r.rq.data = User::kBase;
  };
  ScanAsk ask;
  // SCAN_REQ_MULTIPLE: the names in order, the trailing wildcard (length 0) skipped, the type at 0x200
  multi({"home", "office-hidden", ""}, 1, 5352);
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 2 && ask.nameLength[0] == 4 && std::memcmp(ask.names[0], "home", 4) == 0 &&
        ask.nameLength[1] == 13 && std::memcmp(ask.names[1], "office-hidden", 13) == 0 && ask.scanType == 1);
  // nine names and the wildcard: all nine; a count past ten is not believed (no name at all)
  multi({"n1", "n2", "n3", "n4", "n5", "n6", "n7", "n8", "n9", ""}, 0, 5352);
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == kScanNamesMax && ask.nameLength[8] == 2 && ask.names[8][1] == '9');
  r.put32(kScanMultiCountAt, kScanMultiEntriesMax + 1);
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 0 && ask.scanType == 0);
  // a name longer than 32 bytes, or one the buffer does not hold whole, counts as none; the others stand
  multi({"ok", "x", "tail"}, 1, 5352);
  r.put32(kScanMultiEntriesAt + kScanMultiEntryBytes + 4, 33);
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 2 && ask.nameLength[0] == 2 && ask.nameLength[1] == 4);
  multi({"first", "second"}, 1, kScanMultiEntriesAt + kScanMultiEntryBytes + 8 + 3);   // the second's bytes cut short
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 1 && ask.nameLength[0] == 5 && ask.scanType == 0xffffffffu);   // and no type that short
  multi({"first"}, 1, kScanMultiEntriesAt - 1);   // shorter than the entries: nothing read
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 0 && ask.scanType == 0xffffffffu);
  // SCAN_REQ: a name of more than 32 bytes is none; no name is every network
  std::memset(r.user.mem.data(), 0, 0x80);
  r.put32(kScanReqSsidLengthAt, 33);
  r.put32(kScanReqTypeAt, 1);
  r.rq = {};
  r.rq.type = kScanReq;
  r.rq.length = 0x80;
  r.rq.data = User::kBase;
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 0 && ask.scanType == 1);
  r.rq.data = 0x1000;   // a fault: nothing read
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(ask.nameCount == 0 && ask.scanType == 0xffffffffu);

  // the channels: a count and 12 bytes each, at 0x44 and at 0x210; 6 GHz numbers start again at 1 and are not ours
  auto channels = [&r](bool multiple, std::initializer_list<std::pair<uint32_t, uint32_t>> list, uint32_t length) {
    std::memset(r.user.mem.data(), 0, 0x400);
    const uint32_t at = multiple ? 0x210 : 0x44;
    r.put32(at, uint32_t(list.size()));
    uint32_t k = 0;
    for (const auto &[channel, flags] : list) {
      r.put32(at + 4 + k * 12, 1);
      r.put32(at + 8 + k * 12, channel);
      r.put32(at + 12 + k++ * 12, flags);
    }
    r.rq = {};
    r.rq.type = multiple ? kScanReqMultiple : kScanReq;
    r.rq.length = length;
    r.rq.data = User::kBase;
  };
  for (bool multiple : {false, true}) {
    const uint32_t whole = multiple ? 5352 : 5528, at = multiple ? 0x210 : 0x44;
    channels(multiple, {{1, 0xa}, {13, 0xa}, {14, 0xa}, {36, 0x12}, {64, 0x12}, {100, 0x12}, {144, 0x12}, {149, 0x12}, {165, 0x12}, {5, 0x2002}}, whole);
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.channels == (scanChannelOfFreq(2412) | scanChannelOfFreq(2472) | scanChannelOfFreq(2484) | scanChannelOfFreq(5180) |
                           scanChannelOfFreq(5320) | scanChannelOfFreq(5500) | scanChannelOfFreq(5720) | scanChannelOfFreq(5745) |
                           scanChannelOfFreq(5825)));
    channels(multiple, {{37, 0x2002}, {0, 0}, {0xffffffffu, 0x12}, {38, 0x12}}, whole);   // none of ours
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(!ask.channels);
    channels(multiple, {}, whole);                    // no list: every channel
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.channels == kScanEveryChannel);
    channels(multiple, {{1, 0xa}, {6, 0xa}}, at + 4 + 23);   // the second does not fit: not believed
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.channels == kScanEveryChannel);
    channels(multiple, {{1, 0xa}}, whole);
    for (uint32_t count : {401u, 0x15555556u, 0xffffffffu}) {   // more than the list can have, and products that wrap
      r.put32(at, count);
      scanReqInfo(r.rq, r.io, ask, r.scratch.data());
      CHECK(ask.channels == kScanEveryChannel);
    }
  }
  {   // every channel of the radio's list has a bit of its own
    ScanChannels seen = 0;
    for (uint32_t f : kAssocChannels24) { CHECK(scanChannelOfFreq(f) && !(seen & scanChannelOfFreq(f))); seen |= scanChannelOfFreq(f); }
    for (uint32_t f : kAssocChannels5) { CHECK(scanChannelOfFreq(f) && !(seen & scanChannelOfFreq(f))); seen |= scanChannelOfFreq(f); }
    CHECK(!(seen & ~kScanEveryChannel) && !scanChannelOfFreq(5955) && !scanChannelOfFreq(5190) && !scanChannelOfFreq(0));
  }

  // which names the radio probes for: those no access point of the list says (a hidden one says none)
  r.st.power = true;
  r.st.scan.bss[0] = network(1, "home", 5180, -48, true);
  r.st.scan.bss[1] = network(2, "office-hidden", 2437, -71, true);
  r.st.scan.bss[1].hidden = true;   // the list knows an access point that hides its name, not the name
  r.st.scan.count = 2;
  ScanAsk probe;
  multi({"home", "office-hidden", "gone", ""}, 1, 5352);
  scanReqInfo(r.rq, r.io, ask, r.scratch.data());
  CHECK(scanAskProbes(r.st, ask, probe) == 2 && probe.nameLength[0] == 13 &&
        std::memcmp(probe.names[0], "office-hidden", 13) == 0 && probe.nameLength[1] == 4 &&
        std::memcmp(probe.names[1], "gone", 4) == 0 && probe.scanType == 1);
  CHECK(scanListNames(r.st, ask.names[0], 4) && !scanListNames(r.st, ask.names[1], 13));
  CHECK(!scanListNames(r.st, reinterpret_cast<const uint8_t *>("hom"), 3));   // a prefix is another name
  // the held results (type 3) and a radio that is off probe for nothing; a scan for every network has no name to probe for
  ask.scanType = kScanTypeCached;
  CHECK(scanAskProbes(r.st, ask, probe) == 0 && !scanAskLive(r.st, ask));
  ask.scanType = 1;
  r.st.power = false;
  CHECK(scanAskProbes(r.st, ask, probe) == 0 && !scanAskLive(r.st, ask));
  r.st.power = true;
  ScanAsk every;
  every.scanType = 0;
  CHECK(scanAskLive(r.st, every) && scanAskProbes(r.st, every, probe) == 0);
  // once a probe answer named the hidden access point, the same ask probes only for the network still missing
  std::memcpy(r.st.scan.bss[1].ssid, "office-hidden", 13);
  r.st.scan.bss[1].ssidLength = 13;
  r.st.scan.bss[1].hidden = false;
  CHECK(scanAskProbes(r.st, ask, probe) == 1 && probe.nameLength[0] == 4);
  // wiped: no byte of a name stays
  scanAskWipe(ask);
  scanAskWipe(probe);
  const ScanAsk zero{};
  CHECK(std::memcmp(&ask.names, &zero.names, sizeof zero.names) == 0 && ask.nameCount == 0 && ask.scanType == 0 &&
        std::memcmp(&probe.names, &zero.names, sizeof zero.names) == 0);

  // the end owed: none for the held results, at once when the radio took nothing, else the radio's (longer for names)
  CHECK(scanEndKind(kScanTypeCached, 7, false) == kScanEndHeld && scanEndKind(kScanTypeCached, 0, true) == kScanEndHeld);
  CHECK(scanEndKind(1, 0, false) == kScanEndNow && scanEndKind(0xffffffffu, 0, true) == kScanEndNow);
  CHECK(scanEndKind(1, 5, false) == kScanEndRadio && scanEndKind(0, 5, true) == kScanEndNamed);
  CHECK(scanEndWaitMs(kScanEndNow) == 0 && scanEndWaitMs(kScanEndRadio) == WifiScanRefresh::kWaitMs &&
        scanEndWaitMs(kScanEndNamed) == WifiScanRefresh::kNameWaitMs && WifiScanRefresh::kNameWaitMs < 20000);
  // "at once": a completion due now is taken at the first tick; a named ticket ends with the radio's settle, not before
  ScanCompletions c;
  uint64_t retry = 0;
  CHECK(c.start(1, 1000 + scanEndWaitMs(kScanEndNow), 0));
  auto ready = c.take(1, 1000, retry);
  CHECK(ready.current == 1 && retry == 0 && !c.pending());
  CHECK(c.start(1, 1000 + scanEndWaitMs(kScanEndNamed), 9));
  ready = c.take(1, 5000, retry, 8);   // past the plain scan's 4.5 s, the scan for names not settled yet: still owed
  CHECK(ready.current == 0 && retry > 5000 && c.pending());
  ready = c.take(1, 5100, retry, 9);
  CHECK(ready.current == 1 && !c.pending());
  CHECK(c.start(1, 1000 + scanEndWaitMs(kScanEndNamed), 10));
  ready = c.take(1, 1000 + WifiScanRefresh::kNameWaitMs, retry, 9);   // its deadline: owed no longer
  CHECK(ready.current == 1 && !c.pending());
}

// en0 is awdl0's parent while PianoAwdl's handler is registered: CARD_CAPABILITIES bit 32 and VIRTUAL_IF_CREATE handed on with
// its address and role; without it both stay as they were. NAN (bit 72) is never set.
static void testAwdlParentHooks()
{
  Rig r;
  Answer a = r.ask(false, kCardCapabilities, kCapBytes);
  CHECK(a.error == 0 && !(r.at(0)[kCapAwdl / 8] & (1u << (kCapAwdl % 8))));
  CHECK(r.ask(true, kVirtualIfCreate, kVirtualIfCreateBytes).error == kErrUnsupported);
  r.st.awdlEnabled = true;
  a = r.ask(false, kCardCapabilities, kCapBytes);
  const uint8_t caps[kCapBytes] = {0x4e, 0x66, 0x4a, 0x20, 0x01, 0x40};   // the plain set, dual band, AWDL; no NAN
  CHECK(a.error == 0 && a.wrote == kCapBytes && std::memcmp(r.at(0), caps, sizeof caps) == 0);
  auto request = [&](uint32_t version, uint32_t role, const uint8_t (&mac)[6]) {
    std::memset(r.user.mem.data(), 0, kVirtualIfCreateBytes);
    r.put32(0, version);
    std::memcpy(r.user.mem.data() + 4, mac, sizeof mac);
    r.put32(12, role);
    return r.ask(true, kVirtualIfCreate, kVirtualIfCreateBytes);
  };
  const uint8_t mac[6] = {0x02, 0xaa, 0, 0, 0, 0x55}, none[6] = {};
  for (uint32_t version : {0u, 1u}) {
    a = request(version, kVirtualIfRoleAwdl, mac);
    CHECK(a.error == 0 && (a.effects & kDoVirtualIfCreate) && a.virtualIfRole == kVirtualIfRoleAwdl &&
          std::memcmp(a.virtualIfMac, mac, sizeof mac) == 0);
  }
  CHECK(request(2, kVirtualIfRoleAwdl, mac).error == kErrInval && request(0, 2, mac).error == kErrInval);
  a = request(0, kVirtualIfRoleAwdl, none);
  CHECK(a.error == kErrInval && !(a.effects & kDoVirtualIfCreate));
  CHECK(r.ask(true, kVirtualIfCreate, 16).error == kErrInval);
}

int main()
{
  testAwdlParentHooks();
  testCallers();
  testScanAsks();
  testSleepAwareScanResults();
  testJoinedRecordCarriesTheLink();
  testMediaDefault();
  testWifiGapWidthsAndPhy();
  testPhyTelemetryAndLqmShapes();
  testRegulatorySnapshot();
  testPowerAndAvailabilityEvents();
  // Replay validated SET19 -> production boot guard -> owner -> coherent GET
  // and accepted-SET event. Early OFF must not create even a pending cycle.
  for (bool explicitArm : {false, true}) {
    PowerRig r;
    r.bootGuard.enabled = true;
    CHECK(!r.bootGuard.isArmed() && r.getPower());
    const uint32_t initial = r.owner.read();
    for (unsigned daemon = 0; daemon < 3; ++daemon) {
      r.setPowerRecord(false);
      CHECK(r.control(kPower, sizeof(Power)).error == EBUSY);
      CHECK(r.getPower() && r.owner.read() == initial && !r.owner.radioStop());
      CHECK(r.powerEvents == daemon);
      r.setPowerRecord(true);
      CHECK(!r.control(kPower, sizeof(Power)).error && !r.bootGuard.isArmed());
    }
    CHECK(r.powerEvents == 3 && r.downEvents == 0);
    r.setPowerRecord(false);
    r.put32(0, 2); // invalid payload cannot mutate/arm the guard
    CHECK(r.control(kPower, sizeof(Power)).error == kErrInval);
    CHECK(!r.bootGuard.isArmed() && r.owner.read() == initial && r.powerEvents == 3);
    // Automatic SET20 cannot prove user power intent. Joining must leave the
    // guard in place; only an explicit root write arms real OFF.
    if (!explicitArm) CHECK(!r.associate().error && r.owner.join());
    CHECK(!r.bootGuard.isArmed());
    r.setPowerRecord(false);
    CHECK(r.control(kPower, sizeof(Power)).error == EBUSY && r.getPower() && !r.owner.radioStop());
    r.bootGuard.arm();
    CHECK(r.bootGuard.isArmed());
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
      r.setPowerRecord(false);
      CHECK(!r.control(kPower, sizeof(Power)).error && !r.getPower());
      CHECK(r.owner.radioStop());
      r.owner.radioOff(r.owner.read());
      r.setPowerRecord(true);
      CHECK(!r.control(kPower, sizeof(Power)).error && r.getPower());
      CHECK(r.owner.allowed(r.owner.read()) && r.bootGuard.isArmed());
    }
  }

  // D.1 keeps one explicit boot-argument A/B: omitted/zero is the new asynchronous path;
  // one selects the legacy preassigned/synchronous path.
  CHECK(!useIfnet2Old(0));
  CHECK(!useIfnet2Old(2));
  CHECK(useIfnet2Old(kIfnet2Old));

  // ASSOC_DONE may precede WPA2 authorization. The public link/SSID/BSSID
  // transition waits for authorization. A disconnect emits one down transition.
  {
    Association old = {}, pending = {}, open = {};
    pending.associated = true;
    auto t = associationTransition(old, pending);
    CHECK(t.assocDone && !t.connected && !t.disconnected);
    auto events = associationEvents(old, pending, false);
    CHECK(events.count == 1 && events.codes[0] == 9);
    open = pending;
    open.authorized = true;
    open.result = 1;
    t = associationTransition(pending, open);
    CHECK(!t.assocDone && t.connected && !t.disconnected);
    events = associationEvents(pending, open, false);
    CHECK(events.count == 4 && events.codes[0] == 9 && events.codes[1] == 4 &&
          events.codes[2] == 2 && events.codes[3] == 3);
    t = associationTransition(open, Association{});
    CHECK(!t.assocDone && !t.connected && t.disconnected);
    Association failed;
    failed.result = 2;
    events = associationEvents(open, failed, true);
    CHECK(events.count == 3 && events.codes[0] == 4 && events.codes[1] == 2 && events.codes[2] == 3);
    events = associationEvents(old, failed, false);
    CHECK(events.count == 4 && events.codes[0] == 9 && events.codes[1] == 4 &&
          events.codes[2] == 2 && events.codes[3] == 3);
    Association failedAgain = failed;
    failedAgain.generation = 2;
    events = associationEvents(failed, failedAgain, false);
    CHECK(events.count == 4 && events.codes[0] == 9); // another generation can fail between polls
    CHECK(associationEvents(open, open, false).count == 0);
    events = associationEvents(old, open, false);
    CHECK(events.count == 4 && events.codes[0] == 9 && events.codes[1] == 4 &&
          events.codes[2] == 2 && events.codes[3] == 3);
    events = associationEvents(open, failed, false);
    CHECK(events.count == 3 && events.codes[0] == 4 && events.codes[1] == 2 && events.codes[2] == 3);

    // An enterprise network is up for the system at association, and not a second time with its keys.
    piano_wifi_assoc_snapshot raw = {};
    CHECK(associationLinkEvent(pending, raw).down == 1);   // a personal one still waits for them
    for (const uint8_t security : {PianoWifiSecEnterprise, PianoWifiSecEnterprise256}) {
      Association asking = pending;
      asking.authType = security;
      events = associationEvents(old, asking, false);
      CHECK(events.count == 4 && events.codes[0] == 9 && events.codes[1] == 4 &&
            events.codes[2] == 2 && events.codes[3] == 3);
      CHECK(associationLinkEvent(asking, raw).down == 0);
      Association done = asking;
      done.authorized = true;
      CHECK(associationEvents(asking, done, false).count == 0 && associationLinkEvent(done, raw).down == 0);
      // Refused, or lost while the user reads: the link goes down, once.
      events = associationEvents(asking, Association{}, false);
      CHECK(events.count == 3 && events.codes[0] == 4 && associationLinkEvent(Association{}, raw).down == 1);
      CHECK(associationEvents(Association{}, Association{}, false).count == 0);
      CHECK(!associationUp(Association{}) && !associationEvents(old, old, false).count);
    }
  }

  // Post-size checks include both BSD vectors and the 24-byte kernel header.
  {
    CHECK(kBsdEventHeaderSize == 24 && kBsdEventNameSize == 16 && kBsdEventMaxSize == 288);
    CHECK(kEventClass == 6 && kEventSubclass == 1 && kEvPowerChanged == 1);
    LinkEvent link = {};
    link.down = 1;
    link.rssi = -65;
    link.snr = 0x1234;
    link.noise = 0x5678;
    link.involuntary = 1;
    link.reason = 0x11223344;
    link.subreason = 0x55667788;
    const uint8_t linkBytes[] = {
      1, 0, 0, 0, 0xbf, 0xff, 0xff, 0xff, 0x34, 0x12, 0x78, 0x56, 0, 0, 0, 0,
      1, 0, 0, 0, 0x44, 0x33, 0x22, 0x11, 0x88, 0x77, 0x66, 0x55, 0, 0, 0, 0,
    };
    const uint8_t scanBytes[] = {1, 0, 0, 0, 0, 0, 0, 0};
    for (bool scanStatus : {false, true}) {
      for (const uint32_t code : {kEvPowerChanged, kEvSsidChanged, kEvBssidChanged, kEvLinkChanged,
                                  kEvAssocDone, kEvScanDone, kEvScanCacheUpdated}) {
        Power power = {};
        power.version = 1; power.radios = 1; power.state[0] = 1;
        const auto payload = bsdEventPayload(code, link, scanStatus, code == kEvPowerChanged ? &power : nullptr);
        CHECK(kBsdEventHeaderSize + kBsdEventNameSize + payload.size <= kBsdEventMaxSize);
        if (code == kEvPowerChanged) {
          const uint8_t powerBytes[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
          CHECK(payload.size == sizeof powerBytes && std::memcmp(payload.data, powerBytes, sizeof powerBytes) == 0);
          CHECK(bsdEventPayload(code, link, scanStatus).size == 0);
        } else if (code == kEvLinkChanged) {
          CHECK(payload.size == sizeof linkBytes && std::memcmp(payload.data, linkBytes, sizeof linkBytes) == 0);
        } else if (code == kEvScanDone && scanStatus) {
          CHECK(payload.size == sizeof scanBytes && std::memcmp(payload.data, scanBytes, sizeof scanBytes) == 0);
        } else {
          CHECK(payload.size == 0 && payload.data == nullptr);
        }
      }
    }
  }

  // ---- the layouts: the request and the answers' fixed sizes and offsets
  CHECK(sizeof(Req) == 40);
  CHECK(sizeof(ScanResult) == 1164 && kScanResultBytes27 == 2280 && offsetof(ScanResult, elements) == 0x8c &&
        offsetof(ScanResult, elementsLength) == 0x8a);
  CHECK(offsetof(ScanResult, channel) == 4 && offsetof(ScanResult, ssid) == 0x61 && offsetof(ScanResult, capability) == 0x1a);
  CHECK(sizeof(Power) == 24 && sizeof(Rssi) == 52 && sizeof(LinkEvent) == 32 && sizeof(Channel) == 12);
  CHECK(kEvScanDone == 10 && kEvScanCacheUpdated == 15);
  CHECK(kChannelsInfoBytes == 0x2720 && kChannelsInfoCountAt == 0x0c && kChannelsInfoChannelAt == 0x32e &&
        kChannelsInfoBitmapAt == 0x12d0 && kChannelCount == 22 && kGapDefault == kGapAll);
  CHECK(kSiocSA80211 == 0x802869c8UL && kSiocGA80211 == 0xc02869c9UL);
  // _IOW('i', 200, 40 bytes) and _IOWR('i', 201, 40 bytes)
  CHECK(((kSiocSA80211 >> 16) & 0x1fff) == 40 && (kSiocSA80211 & 0xff) == 200 && ((kSiocSA80211 >> 8) & 0xff) == 'i');
  CHECK(((kSiocGA80211 >> 16) & 0x1fff) == 40 && (kSiocGA80211 & 0xff) == 201 && (kSiocGA80211 >> 30) == 3);
  CHECK(std::strcmp(requestName(kHeCapability), "HE_CAPABILITY") == 0 && kHeCapability == 570);
  CHECK(std::strcmp(requestName(9999), "?") == 0);

  // ---- the bind's three: DRIVER_VERSION with a 0x180-byte buffer, CARD_CAPABILITIES, STATUS_DEV_NAME
  {
    Rig r;
    // 27.3: a 384-byte buffer, a NUL-terminated string from offset 0, zeros after it
    Answer a = r.ask(false, kDriverVersion, 0x180);
    CHECK(a.error == 0 && a.wrote == 0x180 && std::strcmp(reinterpret_cast<const char *>(r.at(0)), kId.driverVersion) == 0);
    CHECK(r.at(0x17f)[0] == 0 && r.at(0x180)[0] == 0xa5);   // nothing beyond the buffer
    a = r.ask(false, kHardwareVersion, 0x180);
    CHECK(a.error == 0 && std::strcmp(reinterpret_cast<const char *>(r.at(0)), "WCN7860") == 0);
    // the bind's only sanity request on the ioctl path: CARD_CAPABILITIES with 23 bytes, a raw bitmap from offset 0
    std::memset(r.user.mem.data(), 0xa5, 64);
    a = r.ask(false, kCardCapabilities, 23);
    CHECK(a.error == 0 && a.wrote == 23 && r.rq.length == 23 && r.at(23)[0] == 0xa5);
    // sheng's ten bits and the scan's two (22: SCAN_REQ_MULTIPLE; 46: the framework waits for SCAN_DONE), nothing else, byte
    // for byte: the image is written out here (1 2 3 6 | 9 10 13 14 | 17 19 22 | 46)
    const uint8_t plain[23] = {0x4e, 0x66, 0x4a, 0x20, 0, 0x40};
    CHECK(std::memcmp(r.at(0), plain, sizeof plain) == 0);
    CHECK(r.at(0)[kCapTkip / 8] & (1u << (kCapTkip % 8)));
    CHECK(r.at(0)[kCapWpa / 8] & (1u << (kCapWpa % 8)));
    CHECK(r.at(0)[kCapWpa2 / 8] & (1u << (kCapWpa2 % 8)));
    CHECK((r.at(0)[0] & 0x1) == 0);                          // no WEP
    CHECK((r.at(0)[46 / 8] & (1u << (46 % 8))) != 0);        // the framework waits for the scan-done event (always)
    CHECK((r.at(0)[22 / 8] & (1u << (22 % 8))) != 0);        // SCAN_REQ_MULTIPLE is sent (a saved hidden network's auto-join)
    CHECK((r.at(0)[73 / 8] & (1u << (73 % 8))) == 0);        // directed scans as SCAN_REQ
    // The SAE lane's three bits follow the lane (REA ledger 18): 75 is airportd's WPA3-SAE gate (CoreWiFi
    // -[CWFApple80211 capabilities:] reads this answer as a set of numbers; -[__CWXPCInterfaceContext __allowJoinCandidate]
    // wants 75), 48 and 52 are Associate2's MFP pair (__getMFPCaps). A fresh interface has the lane off: none of the three.
    for (uint32_t b : {48u, 52u, 75u}) CHECK((r.at(0)[b / 8] & (1u << (b % 8))) == 0);
    // the lane on: + byte 6 bit 0 (48), + byte 6 bit 4 (52), + byte 9 bit 3 (75), and nothing else
    r.st.sae = true;
    a = r.ask(false, kCardCapabilities, 23);
    uint8_t withLane[23] = {};
    std::memcpy(withLane, plain, sizeof plain);
    withLane[6] = 0x11;   // (byte 5 bit 6 is 46, in `plain`)
    withLane[9] = 0x08;
    CHECK(a.error == 0 && a.wrote == 23 && std::memcmp(r.at(0), withLane, sizeof withLane) == 0);
    uint8_t built[24];
    std::memset(built, 0xa5, sizeof built);
    CHECK(fillCapabilities(built, true) == kCapBytes && std::memcmp(built, withLane, 23) == 0 && built[23] == 0xa5);
    CHECK(fillCapabilities(built, false) == kCapBytes && std::memcmp(built, plain, 23) == 0);
    // the numbers are the indices IO80211 reads: 14 is handle[0x59] bit 6 (the WPA2 gate, confirmed on the tablet), 48 / 52
    // are byte 6 bit 0 / bit 4 (__getMFPCaps, tst #0x11), 75 is byte 9 bit 3 (Associate2's own "SAE is not supported")
    CHECK(kCapWpa2 / 8 == 1 && kCapWpa2 % 8 == 6 && 48 / 8 == 6 && 52 / 8 == 6 && 52 % 8 == 4 && 75 / 8 == 9 && 75 % 8 == 3);
    unsigned tableBits = 0, laneBits = 0;
    for (const CapBit &c : kCapBits) {
      ++tableBits;
      laneBits += c.sae;
      CHECK(c.bit < kCapBytes * 8);
    }
    CHECK(tableBits == 16 && laneBits == 3);
    CHECK(kCapNamedScan == 22 && kCapScanDoneEvent == 46);
    // the lane's flip is seen by the next request, both ways
    r.st.sae = false;
    CHECK(r.ask(false, kCardCapabilities, 23).error == 0 && std::memcmp(r.at(0), plain, sizeof plain) == 0);
    // the attach log's line: the whole advertised set, the lane's bits named only while they are advertised
    char line[240] = {};
    capabilityLine(line, sizeof line, true);
    CHECK(std::strcmp(line, "1 TKIP, 2 AES, 3 AES-CCM, 6 power management, 9 short slot, 10 short preamble, 13 WPA, 14 WPA2, "
                            "17 short guard interval at 20 MHz, 19 TSN, 22 named scans, 29 dual band, 46 scan-done event, 48 MFP capable, "
                            "52 MFP required, 75 WPA3-SAE") == 0);
    capabilityLine(line, sizeof line, false);
    CHECK(std::strcmp(line, "1 TKIP, 2 AES, 3 AES-CCM, 6 power management, 9 short slot, 10 short preamble, 13 WPA, 14 WPA2, "
                            "17 short guard interval at 20 MHz, 19 TSN, 22 named scans, 29 dual band, 46 scan-done event") == 0);
    capabilityLine(line, sizeof line, false, true);
    CHECK(std::strcmp(line, "48 MFP capable, 52 MFP required, 75 WPA3-SAE") == 0);
    // a short buffer is cut and terminated inside it; nothing beyond it is written
    std::memset(line, 0xee, sizeof line);
    capabilityLine(line, 16, true);
    CHECK(std::strcmp(line, "1 TKIP, 2 AES, ") == 0 && static_cast<unsigned char>(line[16]) == 0xee &&
          static_cast<unsigned char>(line[17]) == 0xee);
    std::memset(line, 0xee, sizeof line);
    capabilityLine(line, 1, true);
    CHECK(line[0] == 0 && static_cast<unsigned char>(line[1]) == 0xee);
    r.st.sae = true;
    // Scan-done capability and its neighbours are independent of the selected medium.
    for (uint32_t mode : {0u, uint32_t(kShengMedium)}) {
      r.st.sheng = mode;
      std::memset(r.user.mem.data(), 0xa5, 64);
      a = r.ask(false, kCardCapabilities, 23);
      CHECK(a.error == 0 && std::memcmp(r.at(0), withLane, sizeof withLane) == 0);
    }
    a = r.ask(false, kStatusDevName, 1028);
    CHECK(a.error == 0 && std::strcmp(reinterpret_cast<const char *>(r.at(0)), "PianoWifi") == 0);
    // a get without a buffer is refused (the bind always gives one)
    a = r.ask(false, kDriverVersion, 0x180, false);
    CHECK(a.error == kErrInval);
    // a buffer outside user space: the copy's fault
    r.rq = {};
    r.rq.type = kDriverVersion;
    r.rq.length = 0x180;
    r.rq.data = 0x1000;
    a = handle(r.st, kId, false, r.rq, r.io, r.scratch.data());
    CHECK(a.error == kErrFault);
  }

  // ---- a mixed WPA2 network: the scan record carries the AP's RSN IE byte-for-byte
  // (group TKIP, pairwise CCMP, PSK).  Associate2 reads this group value as 2;
  // CARD_CAPABILITIES bit 1 above is what lets that path continue to SET 20.
  {
    Bss b = network(9, "mixed", 5180, -42, true);
    b.rsn[7] = 2;
    ScanResult result = {};
    fillScanResult(result, b);
    const uint8_t want[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 2, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0,
                            0x00, 0x0f, 0xac, 2, 0, 0};
    CHECK(result.elementsLength >= sizeof want);
    bool found = false;
    for (uint32_t at = 0; at + sizeof want <= result.elementsLength; ++at) {
      if (std::memcmp(result.elements + at, want, sizeof want) == 0) { found = true; break; }
    }
    CHECK(found);
  }

  // ---- a WPA3 access point's scan record carries its RSNXE (element 244) after the RSN element, as the frame sent it: airportd
  // reads an H2E-only or SAE-PK access point from it (IO80211's _Apple80211ParseRSNXE; REA ledger 18). A torn one is left out.
  {
    Bss b = network(9, "wpa3", 5180, -42, true);
    const uint8_t h2eOnly[] = {244, 2, 0x20, 0x00};
    std::memcpy(b.rsnxe, h2eOnly, sizeof h2eOnly);
    b.rsnxeLength = sizeof h2eOnly;
    CHECK(rsnxeElementBytes(b) == sizeof h2eOnly);
    ScanResult result = {};
    fillScanResult(result, b);
    const uint8_t rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0,
                           0x00, 0x0f, 0xac, 2, 0, 0};
    CHECK(std::memcmp(result.elements + result.elementsLength - sizeof h2eOnly, h2eOnly, sizeof h2eOnly) == 0);
    CHECK(std::memcmp(result.elements + result.elementsLength - sizeof h2eOnly - sizeof rsn, rsn, sizeof rsn) == 0);
    // a SAE-PK access point: its RSNXE's third byte carries bit B3 beside H2E's B2, and the record keeps the bytes as they are
    const uint8_t saePk[] = {244, 2, 0x30, 0x00};
    std::memcpy(b.rsnxe, saePk, sizeof saePk);
    ScanResult pk = {};
    fillScanResult(pk, b);
    CHECK(std::memcmp(pk.elements + pk.elementsLength - sizeof saePk, saePk, sizeof saePk) == 0 &&
          pk.elementsLength == result.elementsLength);
    // the whole of a long one (sixteen capability bytes is the most the list keeps)
    Bss longOne = b;
    for (uint32_t i = 0; i < sizeof longOne.rsnxe; ++i) longOne.rsnxe[i] = uint8_t(i);
    longOne.rsnxe[0] = 244;
    longOne.rsnxe[1] = sizeof longOne.rsnxe - 2;
    longOne.rsnxeLength = sizeof longOne.rsnxe;
    CHECK(rsnxeElementBytes(longOne) == sizeof longOne.rsnxe);
    // torn ones: no header, a length that does not match, another element's identifier, more than the list keeps: left out,
    // and the record is then exactly the one without it
    const uint32_t withoutRsnxe = result.elementsLength - sizeof h2eOnly;
    for (uint8_t length : {uint8_t(0), uint8_t(1), uint8_t(19), uint8_t(5), uint8_t(3)}) {
      Bss torn = b;
      torn.rsnxeLength = length;
      CHECK(rsnxeElementBytes(torn) == 0);
      ScanResult r = {};
      fillScanResult(r, torn);
      CHECK(r.elementsLength == withoutRsnxe);
    }
    for (auto damage : {std::pair<uint32_t, uint8_t>{0, 48}, {1, 3}, {1, 17}}) {
      Bss torn = b;
      torn.rsnxe[std::get<0>(damage)] = std::get<1>(damage);
      CHECK(rsnxeElementBytes(torn) == 0);
      ScanResult r = {};
      fillScanResult(r, torn);
      CHECK(r.elementsLength == withoutRsnxe);
    }
    // through the requests: SCAN_RESULT, and CURRENT_NETWORK (the joined access point's record, found in the list by its address)
    std::memcpy(b.rsnxe, h2eOnly, sizeof h2eOnly);
    Rig r;
    r.st.scan.bss[0] = b;
    r.st.scan.count = 1;
    CHECK(r.ask(false, kScanResult, kScanResultBytes27).error == 0);
    ScanResult got = {};
    std::memcpy(&got, r.at(0), sizeof got);
    CHECK(got.elementsLength == result.elementsLength &&
          std::memcmp(got.elements, result.elements, result.elementsLength) == 0);
    r.st.association.associated = true;
    r.st.association.authorized = true;
    std::memcpy(r.st.association.bssid, b.bssid, 6);
    r.st.association.ssidLength = 0;
    r.st.association.authType = 2;
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
    std::memcpy(&got, r.at(0), sizeof got);
    CHECK(std::memcmp(got.elements + got.elementsLength - sizeof h2eOnly, h2eOnly, sizeof h2eOnly) == 0);
  }

  // Raw IOC numbers and the exact Apple startup/on/off/on sequence. SET22
  // and SET29 are leave operations, never aliases for SET19 power.
  {
    PowerRig r;
    CHECK(kPower == 19 && kDisassociate == 22 && kDeauth == 29);
    CHECK(r.getPower() && r.powerEvents == 0);
    for (unsigned bootSet = 0; bootSet < 2; ++bootSet) {
      r.setPowerRecord(true);
      CHECK(!r.control(19, 24).error);
      CHECK(r.getPower() && r.powerEvents == bootSet + 1);
    }
    r.publish(); r.publish(); // timer/polls cannot duplicate the SET notification
    CHECK(r.powerEvents == 2);
    r.setPowerRecord(false);
    CHECK(!r.control(19, 24).error && !r.getPower() && r.owner.radioStop());
    CHECK(r.powerEvents == 3);
    r.setPowerRecord(true);
    CHECK(!r.control(19, 24).error && r.getPower() && r.owner.allowed(r.owner.read()));
    CHECK(r.powerEvents == 4);
    r.put32(0, 2); // a refused SET cannot generate an acknowledgement
    CHECK(r.control(19, 24).error == kErrInval && r.getPower() && r.powerEvents == 4);
    for (int32_t leave : {22, 29}) {
      CHECK(r.owner.join());
      Association live{}; live.associated = live.authorized = true; live.result = 1;
      observeAssociation(r.st, live, true, true);
      std::memset(r.user.mem.data(), 0, 16); r.put32(0, 1); r.put32(4, 3);
      const unsigned downBefore = r.downEvents;
      CHECK(!r.control(leave, leave == 29 ? 16 : 12).error);
      CHECK(!r.st.association.associated && !r.st.association.authorized);
      CHECK(r.downEvents == downBefore + 1 && r.st.linkEvent.down == 1 && !r.st.linkEvent.involuntary);
      CHECK(r.getPower() && r.powerEvents == 4);
      CHECK(!r.ask(false, kLinkChangedEventData, 32).error && r.user.mem[0] == 1 && r.u32(16) == 0);
      r.owner.stopped(r.owner.read());
    }
  }

  // Replay the decoded airportd attachment policy (event9, flags bit0,
  // optional global PowerEnabled). The policy model is ours; the request
  // parser, power event decisions and serial drain below are production code.
  // This catches a tempting "ignore first OFF" workaround as well as a lost
  // ON during an unfinished physical stop.
  {
    auto attachPower = [](bool adminUp, int preference) {
      return adminUp && (preference < 0 || preference != 0);
    };
    for (int preference : {-1, 0, 1}) {
      PowerRig oldBoot;
      CHECK(!attachPower(false, preference));
      // The old DOWN publication selects OFF regardless of initial GET=ON.
      CHECK(oldBoot.getPower());
      for (unsigned daemon = 0; daemon < 2; ++daemon) {
        oldBoot.setPowerRecord(attachPower(false, preference));
        CHECK(!oldBoot.control(kPower, sizeof(Power)).error);
      }
      oldBoot.publish();
      CHECK(!oldBoot.getPower() && !oldBoot.owner.allowed(oldBoot.owner.read()));
      CHECK(oldBoot.powerEvents == 2);

      PowerRig fixedBoot;
      for (unsigned daemon = 0; daemon < 2; ++daemon) {
        fixedBoot.setPowerRecord(attachPower(true, preference));
        CHECK(!fixedBoot.control(kPower, sizeof(Power)).error);
      }
      fixedBoot.publish();
      CHECK(fixedBoot.getPower() == (preference != 0));
      CHECK(fixedBoot.owner.allowed(fixedBoot.owner.read()) == (preference != 0));
      CHECK(fixedBoot.powerEvents == 2);
    }
    for (bool finishOffBeforeOn : {false, true}) {
      PowerRig r;
      r.setPowerRecord(false);
      const Answer request = r.ask(true, kPower, sizeof(Power));
      CHECK(!request.error && (request.effects & kDoPowerChanged) && !request.powerOn);
      const uint32_t off = r.owner.setPower(request.powerOn);
      r.publish(); // OFF is still waiting for physical confirmation
      CHECK(r.getPower() && r.powerEvents == 0);
      if (finishOffBeforeOn) {
        r.owner.radioOff(off);
        r.publish(true);
        CHECK(!r.getPower());
      }
      r.setPowerRecord(true);
      CHECK(!r.control(kPower, sizeof(Power)).error && r.getPower());
      if (!finishOffBeforeOn) {
        CHECK(r.owner.radioStop() && !r.owner.allowed(r.owner.read()));
        r.owner.radioOff(off);
        r.publish(true); // the delayed OFF returns while the current power is ON
      }
      r.publish();
      CHECK(r.getPower() && r.owner.allowed(r.owner.read()) && !r.owner.radioStop());
      CHECK(r.powerEvents == 2);
    }
    // A single persisted OFF must survive polls and worker completion forever;
    // administrative UP is an initialization default, not a periodic override.
    PowerRig persistedOff;
    persistedOff.setPowerRecord(false);
    CHECK(!persistedOff.control(kPower, sizeof(Power)).error);
    for (unsigned poll = 0; poll < 100; ++poll) {
      persistedOff.publish();
      CHECK(!persistedOff.getPower());
      CHECK(!persistedOff.owner.join());
      CHECK(persistedOff.ask(true, kScanReq, 0).error == kErrPowerOff);
    }
    CHECK(persistedOff.powerEvents == 1);
    std::puts("boot power replay: DOWN/OFF twice, UP/ON twice, persisted OFF and drained OFF->ON passed");
  }

  // ---- power: on by default; off answers EPWROFF to scans, on again restores them; each set asks for the event
  {
    Rig r;
    Answer a = r.ask(false, kPower, 24);
    CHECK(a.error == 0 && r.u32(0) == 1 && r.u32(4) == 1 && r.u32(8) == 1);
    std::memset(r.user.mem.data(), 0, 24);
    r.put32(0, 1);
    r.put32(4, 1);
    r.put32(8, 0);
    a = r.ask(true, kPower, 24);
    CHECK(a.error == 0 && (a.effects & kDoPowerChanged) && !a.powerOn && r.st.power && r.st.powerSets == 1);
    observeAssociation(r.st, Association{}, a.powerOn, true);
    a = r.ask(false, kPower, 24);
    CHECK(r.u32(8) == 0);
    a = r.ask(true, kScanReq, 0x80);
    CHECK(a.error == kErrPowerOff && !(a.effects & kDoScanStarted));
    a = r.ask(false, kScanResult, sizeof(ScanResult));
    CHECK(a.error == kErrPowerOff);
    CHECK(r.ask(false, kState, 0, false).error == 0 && r.rq.value == int32_t(kStateInit));
    r.put32(8, 1);
    a = r.ask(true, kPower, 24);
    CHECK(a.error == 0 && a.powerOn && !r.st.power && (a.effects & kDoPowerChanged));
    observeAssociation(r.st, Association{}, a.powerOn, true);
    a = r.ask(true, kScanReq, 0x80);
    CHECK(a.error == 0 && (a.effects & kDoScanStarted));
    // a short buffer: what fits of the answer
    a = r.ask(false, kPower, 12);
    CHECK(a.error == 0 && a.wrote == 12);
  }

  // Invalid power records and joins while off must not change the radio or
  // hand credentials to the worker. Both leave APIs carry a real worker effect.
  {
    Rig r;
    r.put32(0, 1); r.put32(4, 1); r.put32(8, 0);
    CHECK(r.ask(true, kPower, 24).error == 0);
    observeAssociation(r.st, Association{}, false, true);
    CHECK(r.associate().error == kErrPowerOff);
    CHECK(!r.st.power);
    r.put32(0, 2); r.put32(8, 1);
    CHECK(r.ask(true, kPower, 24).error == kErrInval && !r.st.power);
    CHECK(r.ask(true, kDisassociate, 0, false).effects & kDoDisassociate);
    r.put32(0, 1); r.put32(4, 3); r.put32(8, 1);
    CHECK(r.ask(true, kDisassociate, 12).effects & kDoDisassociate);
    CHECK(r.ask(true, kDeauth, 16).effects & kDoDisassociate);
    CHECK(r.ask(true, kDisassociate, 4).error == kErrInval);
    r.st.linkEvent.down = 1; r.st.linkEvent.reason = 3;
    CHECK(r.ask(false, kLinkChangedEventData, 32).wrote == 32);
    CHECK(r.user.mem[0] == 1 && r.user.mem[0x10] == 0 && r.u32(0x14) == 3);
  }

  // ---- the idle station: state, mode, PHY, noise, and the not-associated answers
  {
    Rig r;
    CHECK(r.ask(false, kState, 0, false).error == 0 && r.rq.value == int32_t(kStateInit));
    CHECK(r.ask(false, kState, 8).error == 0 && r.u32(0) == 1 && r.u32(4) == kStateInit);
    CHECK(r.ask(false, kOpMode, 0, false).error == 0 && r.rq.value == int32_t(kOpModeStation));
    CHECK(r.ask(false, kPhyMode, 12).error == 0 && r.u32(4) == kPhySupported && r.u32(8) == 0);
    CHECK(r.ask(false, kNoise, 52).error == 0 && int32_t(r.u32(12)) == -95 && int32_t(r.u32(28)) == -95);
    for (int32_t t : {1, 9, 4, 16, 103})
      CHECK(r.ask(false, t, 1164).error == 2);
    for (int32_t t : {96, 97, 115, 469, 490, 575}) {
      CHECK(r.ask(false, t, 16).error == 102);
      CHECK(r.ask(true, t, 16).error == 102);
    }
    CHECK(r.ask(false, kAssociateResult, 0, false).error == 0 && r.rq.value == 0);
    Answer a = r.ask(false, kCountryCode, 3);
    CHECK(a.error == 0 && std::memcmp(r.at(0), "XX", 3) == 0 && r.rq.length == 3);
    r.user.mem.resize(kChannelsInfoBytes + 64, 0xa5);
    a = r.ask(false, kChannelsInfo, kChannelsInfoBytes);
    CHECK(a.error == 0 && a.wrote == kChannelsInfoBytes && (r.u32(kChannelsInfoCountAt) & 0xffff) == 22);
    CHECK(r.at(kChannelsInfoChannelAt)[0] == 1 && r.at(kChannelsInfoChannelAt)[1] == 2 &&
          r.at(kChannelsInfoChannelAt)[13] == 36 && r.at(kChannelsInfoChannelAt)[21] == 165);
    CHECK(r.u32(kChannelsInfoBitmapAt) == (kChan20MHz | kChan2GHz | kChanActive));
    CHECK(r.u32(kChannelsInfoBitmapAt + 13 * sizeof(uint32_t)) == (kChan20MHz | kChan5GHz | kChanActive));
    r.st.gaps = kGapCountryCode;
    CHECK(r.ask(false, kChannelsInfo, kChannelsInfoBytes).error == kErrUnsupported);
    r.st.gaps = kGapChannelsInfo;
    CHECK(r.ask(false, kCountryCode, 3).error == kErrUnsupported);
    // unknown requests, both ways
    CHECK(r.ask(false, kInfraEnumerated, 16).error == kErrUnsupported);
    CHECK(r.ask(false, kVirtualIfRole, 0, false).error == kErrUnsupported);   // the infrastructure interface is not a virtual one
    Answer e = r.ask(true, kInfraEnumerated, 1);                               // accepted by default (kAcceptInfraEnumerated)
    CHECK(e.error == 0 && e.accepted && r.st.acceptedUnknown == 1);
    CHECK(r.associate().error == 0);
    CHECK(r.ask(true, kCipherKey, 148).error == 0);
    CHECK(r.ask(false, 9999, 16).error == kErrUnsupported);
    // Country SET has a version word; an unsupported change must not succeed.
    std::memset(r.user.mem.data(), 0, 8);
    r.put32(0, 1);
    r.user.mem[4] = 'X'; r.user.mem[5] = 'X';
    CHECK(r.ask(true, kCountryCode, 8).error == 0);
    CHECK(r.ask(true, kCountryCode, 3).error == kErrInval);
    r.user.mem[4] = 'U'; r.user.mem[5] = 'S';
    CHECK(r.ask(true, kCountryCode, 8).error == kErrUnsupported);
    CHECK(r.st.country[0] == 'X' && r.st.country[1] == 'X');
    r.user.mem[6] = 'A';
    CHECK(r.ask(true, kCountryCode, 8).error == kErrInval);
    r.user.mem[6] = 0; r.put32(0, 2);
    CHECK(r.ask(true, kCountryCode, 8).error == kErrInval);
    CHECK(r.ask(true, kCountryCode, 8, false).error == kErrInval);
    r.st.gaps = kGapAll;
    const char alpha2[] = {'D', 'E'};
    setRegulatoryCountry(r.st.country, alpha2, sizeof alpha2);
    CHECK(r.ask(false, kCountryCode, 3).error == 0 && std::memcmp(r.at(0), "DE", 3) == 0);
    r.put32(0, 1);
    std::memcpy(r.user.mem.data() + 4, "DE", 3);
    CHECK(r.ask(true, kCountryCode, 8).error == 0);
    r.user.mem[4] = 'd';
    CHECK(r.ask(true, kCountryCode, 8).error == kErrInval);
    r.user.mem[4] = 0;
    CHECK(r.ask(true, kCountryCode, 8).error == kErrInval);
    struct Country { const char *text; uint32_t length; };
    for (Country malformed : {Country{nullptr, 2}, {"", 0}, {"D", 1}, {"DEU", 3}, {"dE", 2}, {"0E", 2}, {"D\0", 2}}) {
      setRegulatoryCountry(r.st.country, alpha2, sizeof alpha2);
      setRegulatoryCountry(r.st.country, malformed.text, malformed.length);
      CHECK(r.ask(false, kCountryCode, 3).error == 0 && std::memcmp(r.at(0), "XX", 3) == 0);
    }
    CHECK(r.ask(true, kPowerSave, 8).error == 0);
  }

  // Native managed profiles carry no Personal credential. Never translate these to open.
  for (uint32_t upper : {0x04u, 0x800u}) {
    Rig r;
    r.wpaFlags = upper;
    const Answer a = r.associate(sizeof(AssociateRequest27), 0, 0);
    CHECK(!a.error && a.associationProfile && !a.associationProfileData.psk_len &&
          a.associationProfileData.security == (upper == 4 ? 3 : 4));
  }

  // Observe the link generation, distinct from SET20. SET3 reads metadata only.
  for (uint8_t mode : {PianoWifiSecEnterprise, PianoWifiSecEnterprise256}) {
    Rig r;
    struct piano_wifi_assoc_snapshot raw = {};
    raw.power = raw.associated = 1;
    raw.join_generation = 10;
    raw.link_generation = 75;
    raw.auth_type = mode;
    r.st.association = associationFromSnapshot(raw);
    CHECK(r.st.association.linkGeneration == 75 && !r.st.association.authorized);
    CHECK(associateWaitOutcome(raw, 10, 0) != nullptr);
    CHECK(r.ask(false, kAuthType, 16).error == 0 && r.u32(8) == (mode == PianoWifiSecEnterprise ? 4u : 0x800u));
    r.put32(0, 1); r.put32(4, 64); r.put32(8, 9); r.put32(12, 0);
    CHECK(r.ask(true, kCipherKey, 79).error == kErrInval);
    CHECK(r.ask(true, kCipherKey, 148).effects == kDoSystemKey);
    CHECK(r.ask(true, kCipherKey, 160).effects == kDoSystemKey);
    r.put32(8, 7);
    CHECK(r.ask(true, kCipherKey, 148).error == kErrUnsupported);
    r.put32(8, 9); r.put32(4, 0);
    CHECK(r.ask(true, kCipherKey, 148).effects == kDoSystemClear);
    CHECK(!r.st.association.authorized);
  }

  // ---- SET 20: both wire layouts become a level-7 profile; malformed requests are refused with a reason
  {
    Rig r;
    Answer a = r.associate(sizeof(AssociateRequest27), 10, 13);
    CHECK(a.error == 0 && a.associationProfile && a.associationLayout == 656);
    CHECK(a.associationProfileData.security == PianoWifiSecWpa2Psk && a.associationProfileData.ssid_len == 4 &&
          a.associationProfileData.psk_len == 13 && std::memcmp(a.associationProfileData.ssid, "test", 4) == 0);
    CHECK(a.associationHeaderValid && a.associationHeader0 == 1 && a.associationHeader8 == 1 &&
          a.associationHeaderC == 0x08 && a.associationCredentialLength == 13 && a.associationCredentialCipher == 10);
    // ---- the upper-auth word is IO80211 27.3's enumerated value (apple80211_authtype_uppertoStr), not the 12-07 bit field
    // the WPA2-PSK words: WPA_PSK, WPA2_PSK (the captured menu join), FT_PSK and SHA256_PSK (the PSK-SHA256 lane behind
    // piano-wifi-sae); 0x10 is FT_PSK, no longer read as "the PSK-SHA256 variant"
    const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    piano_wifi_profile wpa2 = {};   // the WPA2-PSK profile image, written out field by field: byte-identical to before the decode
    wpa2.magic = PIANO_WIFI_PROFILE_MAGIC;
    wpa2.version = PIANO_WIFI_PROFILE_VERSION;
    wpa2.flags = PianoWifiProfileBssid;
    wpa2.security = PianoWifiSecWpa2Psk;
    wpa2.ssid_len = 4;
    std::memcpy(wpa2.ssid, "test", 4);
    std::memcpy(wpa2.bssid, bssid, sizeof bssid);
    wpa2.psk_len = 13;
    std::memcpy(wpa2.psk, "abcdefghijklm", 13);
    static_assert(sizeof(piano_wifi_profile) == 124, "the profile has no padding: the image compares byte for byte");
    for (uint32_t f : {kAuthUpperWpaPsk, kAuthUpperWpa2Psk, kAuthUpperFtPsk, kAuthUpperSha256Psk}) {
      r.wpaFlags = f;
      a = r.associate();
      CHECK(a.error == 0 && a.associationProfile && a.associationLayout == 656 && a.associationProblem == kAssociateProblemNone);
      CHECK(a.associationHeaderC == f && std::memcmp(&a.associationProfileData, &wpa2, sizeof wpa2) == 0);
    }
    // the PMK form (cipher 6, 32 bytes): the 64 hex characters, as before
    r.wpaFlags = kAuthUpperSha256Psk;
    a = r.associate(sizeof(AssociateRequest27), 6, 32);
    CHECK(a.error == 0 && a.associationProfile && a.associationProfileData.security == PianoWifiSecWpa2Psk &&
          a.associationProfileData.psk_len == 64 && a.associationProfileData.psk[0] == '6' && a.associationProfileData.psk[1] == '1');
    // The menu's WPA3 request (ledger 18, REA 2026-12-09): the 656-byte record's header words read back as version 1, mode 2,
    // selector 1 and the upper-auth value WPA3_SAE 0x1000, its credential a cipher-10 passphrase. It becomes the wpa3-sae
    // profile: the passphrase's bytes as given, valid at the level-7 boundary, which gates it on piano-wifi-sae. (The 12-08
    // fixture read 0x40 here: that word is 8021X below.)
    for (uint32_t f : {kAuthUpperWpa3Sae, kAuthUpperFtSae}) {   // FT_SAE takes the same profile; the lane decides (below)
      r.wpaFlags = f;
      a = r.associate(sizeof(AssociateRequest27), 10, 13);
      CHECK(a.error == 0 && a.associationProfile && a.associationLayout == 656 && a.associationProblem == kAssociateProblemNone);
      CHECK(a.associationHeaderValid && a.associationHeader0 == 1 && a.associationHeader4 == 2 && a.associationHeader8 == 1 &&
            a.associationHeaderC == f && a.associationCredentialLength == 13 && a.associationCredentialCipher == 10);
      piano_wifi_profile sae = wpa2;
      sae.security = PianoWifiSecSae;
      CHECK(std::memcmp(&a.associationProfileData, &sae, sizeof sae) == 0);
      CHECK(piano_wifi_profile_problem(&a.associationProfileData, sizeof a.associationProfileData) == nullptr &&
            std::strcmp(piano_wifi_security_name(a.associationProfileData.security), "WPA3-SAE") == 0);
    }
    // 8021X is enterprise: a keyed 0x40 is refused (it was taken for SAE from 12-08 to 12-09), with its name in the log
    r.wpaFlags = kAuthUpper8021x;
    a = r.associate();
    CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemAuth &&
          a.associationHeaderC == 0x40 && std::strcmp(authUpperName(a.associationHeaderC), "8021X") == 0);
    // every other value of the table, and no value of it (two words together are not one of them): refused, not guessed at
    for (uint32_t f : {0x01u, 0x04u, 0x20u, 0x80u, 0x100u, 0x200u, 0x800u, 0x4000u, 0x8000u, 0x10000u, 0x20000u, 0x48u, 0x1008u,
                       0x3000u, 0x40000u}) {
      r.wpaFlags = f;
      a = r.associate();
      CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemAuth &&
            a.associationHeaderC == f);
    }
    CHECK(authPath27(kAuthUpperWpa3Sae) == kAuthPathSae && authPath27(kAuthUpperFtSae) == kAuthPathSae);
    CHECK(authPath27(kAuthUpperWpa2Psk) == kAuthPathWpa2Psk && authPath27(kAuthUpperSha256Psk) == kAuthPathWpa2Psk);
    CHECK(authPath27(kAuthUpper8021x) == kAuthPathRefused && authPath27(0) == kAuthPathRefused);
    // IO80211's names, one per value (the refusal line prints them)
    struct { uint32_t value; const char *name; } named[] = {
        {0, "NONE"}, {0x1, "WPA"}, {0x2, "WPA_PSK"}, {0x4, "WPA2"}, {0x8, "WPA2_PSK"}, {0x10, "FT_PSK"}, {0x20, "LEAP"},
        {0x40, "8021X"}, {0x80, "FT_8021X"}, {0x100, "WPS"}, {0x200, "WAPI"}, {0x400, "SHA256_PSK"}, {0x800, "SHA256_8021X"},
        {0x1000, "WPA3_SAE"}, {0x2000, "FT_SAE"}, {0x4000, "SHA384_8021X"}, {0x8000, "SHA384_FT_8021X"}, {0x10000, "AKM_24"},
        {0x20000, "AKM_25"}};
    for (const auto &n : named) CHECK(std::strcmp(authUpperName(n.value), n.name) == 0);
    CHECK(std::strcmp(authUpperName(0x48), "unknown") == 0 && std::strcmp(authUpperName(0x40000), "unknown") == 0);
    CHECK(kAuthUpperWpa3Sae == 0x1000 && kAuthUpperFtSae == 0x2000 && kAuthUpperSha256Psk == 0x400 && kAuthUpperFtPsk == 0x10 &&
          kAuthUpper8021x == 0x40);
    // a WPA3 word with a derived PMK (cipher 6): refused by the profile's rule, a raw PSK being the WPA2 credential (the
    // passphrase is the credential Associate2's own SAE path takes: a 64-character one ends "Missing password")
    for (uint32_t f : {kAuthUpperWpa3Sae, kAuthUpperFtSae}) {
      r.wpaFlags = f;
      a = r.associate(sizeof(AssociateRequest27), 6, 32);
      CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemProfile &&
            a.associationHeaderC == f && a.associationCredentialCipher == 6);
      a = r.associate(sizeof(AssociateRequest27), 10, 0);   // the word without a credential: an open request with a flag
      CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemAuth);
    }
    a = r.associate(sizeof(AssociateRequest27), 10, 7);     // shorter than a passphrase
    CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemCipher);
    r.wpaFlags = 0x00; CHECK(r.associate().error != 0);   // a keyed request without an upper-auth value is refused
    // the legacy (592-byte) record's word is another encoding: WPA_PSK, WPA2_PSK and 0x10 are its keyed requests, the same
    // WPA2-PSK image; its 0x40 (and the 27.3 table's other words) are refused there, as before 2026-12-08
    for (uint32_t f : {kAuthUpperWpaPsk, kAuthUpperWpa2Psk, kAuthUpperFtPsk}) {
      (void)r.associate(sizeof(AssociateRequestLegacy), 10, 13);
      r.put16(8, uint16_t(f));
      a = r.ask(true, kAssociate, sizeof(AssociateRequestLegacy));
      CHECK(a.error == 0 && a.associationProfile && a.associationLayout == 592 && std::memcmp(&a.associationProfileData, &wpa2, sizeof wpa2) == 0);
    }
    for (uint32_t f : {0x40u, 0x400u, 0x1000u, 0x2000u, 0x48u}) {
      (void)r.associate(sizeof(AssociateRequestLegacy), 10, 13);
      r.put16(8, uint16_t(f));
      a = r.ask(true, kAssociate, sizeof(AssociateRequestLegacy));
      CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemAuth);
    }
    CHECK(authPathLegacy(0x02) == kAuthPathWpa2Psk && authPathLegacy(0x08) == kAuthPathWpa2Psk &&
          authPathLegacy(0x10) == kAuthPathWpa2Psk && authPathLegacy(kAuthUpper8021x) == kAuthPathRefused);
    a = r.associate(sizeof(AssociateRequestLegacy), 10, 8);
    CHECK(a.error == 0 && a.associationProfile && a.associationLayout == 592 && a.associationProfileData.psk_len == 8);
    r.wpaFlags = kAuthUpperWpa2Psk;
    a = r.associate(sizeof(AssociateRequest27), 6, 32);
    CHECK(a.error == 0 && a.associationProfile && a.associationProfileData.psk_len == 64 &&
          a.associationProfileData.psk[0] == '6' && a.associationProfileData.psk[1] == '1');
    a = r.associate(sizeof(AssociateRequest27), 7, 8);
    CHECK(a.error == kErrInval && !a.associationProfile && a.associationProblem == kAssociateProblemCipher);
    a = r.associate(sizeof(AssociateRequest27), 10, 13);
    r.put32(8, 2);                       // a selector other than open-system
    a = r.ask(true, kAssociate, sizeof(AssociateRequest27));
    CHECK(a.error == kErrInval && a.associationProblem == kAssociateProblemAuth);
    a = r.associate(sizeof(AssociateRequest27), 10, 13);
    r.put32(0x0c, 0x80);                 // WPA flag without the WPA2 selector
    a = r.ask(true, kAssociate, sizeof(AssociateRequest27));
    CHECK(a.error == kErrInval && a.associationProblem == kAssociateProblemAuth);
    a = r.ask(true, kAssociate, 600);
    CHECK(a.error == kErrInval && a.associationProblem == kAssociateProblemLayout);
    std::memset(r.user.mem.data(), 0, 656);
    r.put32(0, 2);
    a = r.ask(true, kAssociate, 656);
    CHECK(a.error == kErrInval && a.associationProblem == kAssociateProblemVersion);
    a = r.associate(sizeof(AssociateRequest27), 10, 13);
    r.put32(0, 0);                       // wrapper variant: selector word at 0x08 remains one
    a = r.ask(true, kAssociate, sizeof(AssociateRequest27));
    CHECK(a.error == 0 && a.associationProfile && a.associationProfileData.psk_len == 13);

    // Fetch provenance: ioctl uses the caller's user pointer directly, while
    // selector 0 supplies the same request inline at input+0x08 in a kernel
    // buffer.  The latter must not interpret its first eight payload bytes as
    // a second pointer (the tablet's PAC-looking h00/h04 came from that bug).
    (void)r.associate(sizeof(AssociateRequest27), 10, 13);
    KernelBuffer kb;
    constexpr uint32_t ucDataAt = 8;
    std::memcpy(kb.mem.data() + ucDataAt, r.user.mem.data(), sizeof(AssociateRequest27));
    uint64_t inlineData = 0;
    CHECK(ucInlineSetPayload(kb.mem.data(), uint32_t(kb.mem.size()), ucDataAt, sizeof(AssociateRequest27), inlineData));
    Req uc = {};
    std::strcpy(uc.name, "en2");
    uc.type = kAssociate;
    uc.length = sizeof(AssociateRequest27);
    uc.data = inlineData;
    UserIo kernelIo{&kb, kernelIn, kernelOut};
    std::vector<uint8_t> kernelScratch(kScratchBytes);
    Answer fromKernel = handle(r.st, kId, true, uc, kernelIo, kernelScratch.data());
    CHECK(fromKernel.error == 0 && fromKernel.associationProfile && fromKernel.associationLayout == sizeof(AssociateRequest27) &&
          fromKernel.associationHeader0 == 1 && fromKernel.associationCredentialLength == 13 &&
          fromKernel.associationCredentialCipher == 10);
  }

  // ---- the accept modes: unknown sets accepted, unknown gets zeroed at their own length (in pieces), VIRTUAL_IF_ROLE answered
  // ---- an established supplicant link: the state requests expose the same BSS and telemetry airportd uses
  {
    Rig r;
    r.st.association.associated = true;
    r.st.association.authorized = true;
    r.st.association.ssidLength = 4;
    std::memcpy(r.st.association.ssid, "test", 4);
    const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::memcpy(r.st.association.bssid, bssid, 6);
    r.st.association.channel = 36;
    r.st.association.frequency = 5180;
    r.st.association.rssi = -47;
    r.st.association.noise = -95;
    r.st.association.rate = 433;
    r.st.association.authType = 2;
    r.st.association.cipher = 4;
    r.st.association.state = kStateRun;
    r.st.association.result = 1;
    CHECK(r.ask(false, kState, 0, false).error == 0 && r.rq.value == int32_t(kStateRun));
    CHECK(r.ask(false, kState, 8).error == 0 && r.u32(4) == kStateRun);
    CHECK(r.ask(false, kSsid, 32).error == 0 && r.rq.length == 4 && std::memcmp(r.at(0), "test", 4) == 0);
    CHECK(r.ask(false, kBssid, 6).error == 0 && std::memcmp(r.at(0), bssid, 6) == 0);
    CHECK(r.ask(false, kChannel, 0, false).error == 0 && r.rq.value == 36);
    CHECK(r.ask(false, kRate, 0, false).error == 0 && r.rq.value == 433);
    CHECK(r.ask(false, kRate, 4).wrote == 4 && r.u32(0) == 433);
    CHECK(r.ask(false, kRssi, 52).error == 0 && int32_t(r.u32(28)) == -47);
    CHECK(r.ask(false, kAuthType, 16).error == 0 && r.u32(4) == 1 && r.u32(8) == 0x10);
    CHECK(r.ask(false, kNoise, 52).error == 0 && int32_t(r.u32(28)) == -95);
    CHECK(r.ask(false, kAssociateResult, 0, false).error == 0 && r.rq.value == 1);
    CHECK(r.ask(false, kChannel, 16).error == 0 && r.u32(0) == 1 && r.u32(4) == 1 && r.u32(8) == 36 &&
          r.u32(12) == (kChan20MHz | kChan5GHz));
    CHECK(r.ask(false, 4, 12).wrote == 12 && r.u32(0) == 1 && r.u32(4) == 36 && r.u32(8) == (kChan20MHz | kChan5GHz));
    // An explicit width takes precedence over the PHY mode.
    r.st.association.phyMode = kWmiModeHe80;
    r.st.association.channelWidthMhz = 40;
    CHECK(r.ask(false, kChannel, 12).error == 0 && r.u32(8) == (kChan40MHz | kChan5GHz));
    r.st.association.channelWidthMhz = 80;
    CHECK(r.ask(false, kChannel, 12).error == 0 && r.u32(8) == (kChan80MHz | kChan5GHz));
    r.st.association.channelWidthMhz = 160;
    CHECK(r.ask(false, kChannel, 12).error == 0 && r.u32(8) == (kChan160MHz | kChan5GHz));
    r.st.association.channelWidthMhz = 0;
    CHECK(r.ask(false, kChannel, 12).error == 0 && r.u32(8) == (kChan80MHz | kChan5GHz));
    r.st.association.channelWidthMhz = 80;
    // CURRENT_NETWORK's record carries the link's width in its channel flags (the system report's width lane): 80 MHz here
    Answer a = r.ask(false, kCurrentNetwork, kScanResultBytes27);
    CHECK(a.error == 0 && a.wrote >= offsetof(ScanResult, elements) && r.u32(8) == 36);
    ScanResult joined;
    std::memcpy(&joined, r.at(0), sizeof joined);
    CHECK(joined.ssidLength == 4 && std::memcmp(joined.ssid, "test", 4) == 0 && joined.bssid[5] == 0x55 &&
          joined.rssi == -47 && (joined.capability & 0x11) == 0x11 && joined.channel.flags == (kChan80MHz | kChan5GHz));
    auto &candidate = r.st.scan.bss[0];
    std::memcpy(candidate.bssid, bssid, sizeof bssid);
    candidate.rsnLength = 4;
    candidate.rsn[0] = 48;
    candidate.rsn[1] = 2;
    candidate.rsn[2] = 1;
    candidate.beaconInterval = 125;
    r.st.scan.count = 1;
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
    std::memcpy(&joined, r.at(0), sizeof joined);
    CHECK(joined.beaconInterval == 125 && joined.rssi == -47 && joined.elements[joined.elementsLength - 4] == 48);
    const uint32_t withoutRsn = joined.elementsLength - 4;
    r.st.association.authType = 1;
    candidate.capability = 0x11;
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
    std::memcpy(&joined, r.at(0), sizeof joined);
    CHECK(joined.elementsLength == withoutRsn && (joined.capability & 0x11) == 1);
    r.st.association.authType = 2;
    for (uint8_t length : {0, 1, 2, 3, 5, 65}) {
      candidate.rsnLength = length;
      candidate.rsn[1] = length >= 2 ? length - 2 : 0;
      CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
      std::memcpy(&joined, r.at(0), sizeof joined);
      CHECK(joined.elementsLength == withoutRsn && (joined.capability & 0x11) == 0x11);
    }
    candidate.rsnLength = 3;
    candidate.rsn[1] = 2;
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
    std::memcpy(&joined, r.at(0), sizeof joined);
    CHECK(joined.elementsLength == withoutRsn && (joined.capability & 0x11) == 0x11);
    CHECK(r.ask(true, kScanCacheClear, 0).error == 0);
    CHECK(r.ask(false, kCurrentNetwork, kScanResultBytes27).error == 0);
    std::memcpy(&joined, r.at(0), sizeof joined);
    CHECK(joined.elementsLength == withoutRsn && joined.beaconInterval == 100 && (joined.capability & 0x11) == 0x11);
    CHECK(r.associate().error == 0 && r.ask(true, kDisassociate, 0).error == 0);
  }

  // ---- the FT_SAE word's profile meets the lane (WifiSta.h securityFits): an SAE profile has no fast transition, so it joins
  // by the plain SAE selector when the access point offers one beside the fast-transition selector, and the lane refuses it —
  // no frame goes out — when it does not
  {
    auto network = [](Sta &s, std::initializer_list<uint8_t> akm) {   // CCMP both ways, the key managements given, MFP required
      ScanEntry &net = s.choice.net;
      net = {};
      net.capability = kDot11CapEss | kDot11CapPrivacy;
      uint8_t e[40] = {48, 0, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, uint8_t(akm.size()), 0};
      uint32_t n = 16;
      for (uint8_t selector : akm) { e[n++] = 0; e[n++] = 15; e[n++] = 172; e[n++] = selector; }
      e[n++] = 0xc0;
      e[n++] = 0;
      e[1] = uint8_t(n - 2);
      net.rsnElementLength = uint8_t(n);
      std::memcpy(net.rsnElement, e, n);
      wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    };
    auto profile = [](Sta &s) {
      s.options.flags = kStaFlagsDefault | kStaFlagSae;
      s.security = PianoWifiSecSae;
    };
    for (uint8_t ft : {uint8_t(3), uint8_t(9)}) {   // FT over SAE, and its SHA-256 form
      Sta alone;
      network(alone, {ft});
      profile(alone);
      CHECK(!stadetail::securityFits(alone) && !alone.saeActive);
      for (auto both : {std::initializer_list<uint8_t>{ft, 8}, std::initializer_list<uint8_t>{8, ft}}) {
        Sta s;
        network(s, both);
        profile(s);
        CHECK(stadetail::securityFits(s) && s.saeActive && s.akm == kRsnAkmSae && s.pairwise == kRsnCipherCcmp);
      }
    }
    Sta plain;
    network(plain, {8});   // WPA3_SAE alone: the SAE profile's own case
    profile(plain);
    CHECK(stadetail::securityFits(plain) && plain.akm == kRsnAkmSae);
    Sta off;                // the lane off (piano-wifi-sae=0): the same profile never joins
    network(off, {8});
    off.options.flags = kStaFlagsDefault;
    off.security = PianoWifiSecSae;
    CHECK(!stadetail::securityFits(off));
  }

  // ---- the accept modes: unknown sets accepted, unknown gets zeroed at their own length (in pieces), VIRTUAL_IF_ROLE answered
  {
    Rig r;
    CHECK(r.st.accept == kAcceptDefault);
    CHECK(r.ask(true, 85, 2068).error == kErrUnsupported && r.ask(false, 115, 2600).error == kErrUnsupported);
    r.st.accept = kAcceptDefault | kAcceptUnknownSets;
    Answer a = r.ask(true, 85, 2068);
    CHECK(a.error == 0 && a.accepted);
    CHECK(r.ask(false, 115, 2600).error == kErrUnsupported);   // gets still refused
    r.st.accept |= kAcceptUnknownGets;
    std::memset(r.user.mem.data(), 0xa5, 4096);
    a = r.ask(false, 115, 2600);
    CHECK(a.error == 0 && a.accepted && a.wrote == 2600 && r.at(0)[0] == 0 && r.at(2599)[0] == 0 && r.at(2600)[0] == 0xa5);
    CHECK(r.ask(false, kVirtualIfRole, 0, false).error == kErrUnsupported);   // not by kAcceptUnknownGets
    r.st.accept |= kAcceptVirtualRole;
    a = r.ask(false, kVirtualIfRole, 0, false);
    CHECK(a.error == 0 && a.accepted && r.rq.value == 0);
    // the handlers of ours and the join's sets (M2) are not changed by any mode
    CHECK(r.ask(false, kRssi, 52).error == kErrNotAssociated && r.associate().error == 0);
    r.st.accept = 0;
    CHECK(r.ask(true, kInfraEnumerated, 1).error == kErrUnsupported && r.associate().error == 0);
    Seen seen;
    CHECK(seen.first(85, true, 2068, 0) && !seen.first(85, true, 2068, 0));
    seen.clear();
    CHECK(seen.count == 0 && seen.first(85, true, 2068, 0));
  }

  // ---- channels: the 22 this station scans, each with its band
  {
    Rig r;
    Answer a = r.ask(false, kSupportedChannels, 4824);
    CHECK(a.error == 0 && r.u32(0) == 1 && r.u32(4) == 22 && a.wrote == 8 + 12 * 22);
    CHECK(r.u32(8) == 1 && r.u32(12) == 1 && r.u32(16) == (kChan20MHz | kChan2GHz | kChanActive));
    CHECK(r.u32(8 + 12 * 13 + 4) == 36 && r.u32(8 + 12 * 13 + 8) == (kChan20MHz | kChan5GHz | kChanActive));
    CHECK(r.u32(8 + 12 * 21 + 4) == 165);
    a = r.ask(false, kHwSupportedChannels, 776);
    CHECK(a.error == 0 && r.u32(4) == 22);
  }

  // ---- the scan: SCAN_REQ, then SCAN_RESULT once per network, then the end (EIO) and the cursor back at the start
  {
    Rig r;
    r.st.scan.bss[0] = network(1, "home-5g", 5180, -48, true);
    r.st.scan.bss[1] = network(2, "cafe", 2437, -71, false);
    r.st.scan.count = 2;
    std::memset(r.user.mem.data(), 0, 0x80);
    r.put32(kScanReqSsidLengthAt, 4);
    std::memcpy(r.user.mem.data() + kScanReqSsidAt, "cafe", 4);
    r.put32(kScanReqTypeAt, kScanTypeCached);   // type 3 at 0x34: the held results (sheng's kScanTypeCached)
    r.rq = {};
    r.rq.type = kScanReq;
    r.rq.length = 0x80;
    r.rq.data = User::kBase;
    ScanAsk ask;
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.nameCount == 1 && ask.nameLength[0] == 4 && std::memcmp(ask.names[0], "cafe", 4) == 0 &&
          ask.scanType == kScanTypeCached);
    r.put32(kScanReqTypeAt, 1);
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.scanType == 1);
    r.rq.length = 0x20;   // a buffer too short for the type: not read
    scanReqInfo(r.rq, r.io, ask, r.scratch.data());
    CHECK(ask.scanType == 0xffffffffu && ask.nameCount == 1 && ask.nameLength[0] == 4);
    Answer a = r.ask(true, kScanReq, 5528);
    CHECK(a.error == 0 && (a.effects & kDoScanStarted) && r.st.scanRequests == 1);
    // The user-client/raw-get loop returns 0 for each complete record, then exactly 5 at the list end.  The tail after the
    // information elements is zeroed even though the caller prefilled it with a marker.
    std::memset(r.user.mem.data(), 0, kScanResultBytes27);
    r.st.nowNs = 0x1122334455667788ull;
    std::memcpy(r.user.mem.data() + 0x88c, "request-7", 10);
    a = r.ask(false, kScanResult, kScanResultBytes27);
    CHECK(a.error == 0 && a.wrote == kScanResultBytes27);
    for (uint32_t i = 0x8c + 47; i < kScanResultBytes27; ++i)
      CHECK(r.at(i)[0] == ((i >= kScanResultTimestampAt && i < kScanResultTimestampAt + 8)
                               ? uint8_t(0x1122334455667788ull >> (8 * (i - kScanResultTimestampAt))) : 0));
    ScanResult got;
    std::memcpy(&got, r.at(0), sizeof got);
    CHECK(got.version == 1 && got.channel.channel == 36 && (got.channel.flags & kChan5GHz) && got.rssi == -48 && got.noise == -95);
    CHECK(got.snr == 47 && got.ssidLength == 7 && std::memcmp(got.ssid, "home-5g", 7) == 0 && got.bssid[5] == 1);
    CHECK(got.capability == 0x11 && got.beaconInterval == 100 && got.rateCount == 12 && got.rates[0] == 1 && got.rates[11] == 54);
    // the elements: SSID, 8 rates, 4 extended rates, the RSN element (no DS parameter set at 5 GHz)
    const uint8_t *e = got.elements;
    CHECK(e[0] == 0 && e[1] == 7 && std::memcmp(e + 2, "home-5g", 7) == 0);
    CHECK(e[9] == 1 && e[10] == 8 && e[11] == 0x82);
    CHECK(e[19] == 50 && e[20] == 4 && e[21] == 0x30);
    CHECK(e[25] == 48 && e[26] == 20 && e[27] == 1);
    CHECK(got.elementsLength == 25 + 22);
    a = r.ask(false, kScanResult, kScanResultBytes27);
    std::memcpy(&got, r.at(0), sizeof got);
    CHECK(a.error == 0 && got.channel.channel == 6 && (got.channel.flags & kChan2GHz) && got.capability == 0x1);
    // 2.4 GHz: the DS parameter set (channel 6) after the rates
    CHECK(got.elements[0] == 0 && got.elements[6] == 1 && got.elements[16] == 3 && got.elements[17] == 1 && got.elements[18] == 6);
    CHECK(got.elementsLength == 6 + 10 + 3 + 6);
    a = r.ask(false, kScanResult, kScanResultBytes27);
    CHECK(a.error == kErrEndOfResults && r.st.cursor == 0 && r.st.listEnds == 1);
    // and again from the first
    a = r.ask(false, kScanResult, kScanResultBytes27);
    std::memcpy(&got, r.at(0), sizeof got);
    CHECK(a.error == 0 && got.bssid[5] == 1);
    // a short buffer: the head of the record
    a = r.ask(false, kScanResult, 0x8c);
    CHECK(a.error == 0 && a.wrote == 0x8c);
    CHECK(resultBytes(got) == kScanResultBytes27);
    // SCANCACHE_CLEAR: nothing until the next scan; then the list again
    CHECK(r.ask(true, kScanCacheClear, 0, false).error == 0);
    CHECK(r.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);
    r.st.scan.count = 2;   // (the kext refreshes the snapshot before a SCAN_REQ)
    CHECK(r.ask(true, kScanReqMultiple, 0x400).error == 0);
    CHECK(r.ask(false, kScanResult, kScanResultBytes27).error == 0);
    // an empty list: the end at once
    Rig e2;
    CHECK(e2.ask(true, kScanReq, 0x80).error == 0 && e2.ask(false, kScanResult, kScanResultBytes27).error == kErrEndOfResults);
  }

  // ---- the registry's address form; what is not a whole address is refused
  {
    uint8_t m[6];
    CHECK(parseBssid("3c:52:a1:10:20:fe", m) && m[0] == 0x3c && m[5] == 0xfe);
    CHECK(parseBssid("3C:52:A1:10:20:FE", m) && m[0] == 0x3c);
    CHECK(!parseBssid("3c:52:a1:**:**:**", m) && !parseBssid("3c:52:a1:10:20", m) && !parseBssid("3c:52:a1:10:20:fe:00", m));
    CHECK(!parseBssid(nullptr, m) && !parseBssid("", m));
  }

  // ---- the elements fit the space they are given (a long name and a long RSN element never overrun)
  {
    Bss b = network(3, "0123456789abcdef0123456789abcdef", 2412, -60, true);
    uint8_t out[40];
    std::memset(out, 0xee, sizeof out);
    const uint32_t n = buildElements(b, out, 38);
    CHECK(n <= 38 && out[0] == 0 && out[1] == 32 && out[38] == 0xee && out[39] == 0xee);
    b.rsn[1] = 200;   // a length the element does not have: left out
    uint8_t big[400];
    CHECK(buildElements(b, big, sizeof big) == 34 + 10 + 3 + 6);
  }

  // ---- the log's table: a kind once, its repeats not, a full table counted
  {
    Seen s;
    CHECK(s.first(kDriverVersion, false, 0x180, 0) && !s.first(kDriverVersion, false, 0x180, 0));
    CHECK(s.first(kDriverVersion, false, 0x180, kErrFault) && s.first(kDriverVersion, true, 0x180, kErrUnsupported));
    CHECK(s.first(kScanResult, false, 1164, 0) && s.first(kScanResult, false, 1164, kErrEndOfResults));
    for (int i = 0; i < 400; ++i) s.first(1000 + i, false, 4, 0);
    CHECK(s.count == Seen::kMax && s.overflow > 0);
  }

  // ---- the front end's memory: three fixed allocations at its start (the state, the scratch buffer, the kind table), none per
  // request (the handler has no allocator: every answer is built in the scratch buffer). wm3's boot failed for kernel memory
  // (decmpfs ENOMEM); this bounds what PianoWifi80211 can have taken: under 17 KiB for the whole boot, whatever airportd asks.
  // (build-c176-pad1-wave2 chore: the 754e635a HE lane's heCapWords[8] grew the association state 48 B — 16368 B at the
  // 0ed5068b line, 16416 B here — past the 16 KiB bound; the bound follows the lane, still a fixed block, no per-request growth.)
  {
    const size_t total = sizeof(State) + kScratchBytes + sizeof(Seen);
    CHECK(total < 17 * 1024);
    Rig r;
    r.st.scan.bss[0] = network(1, "a", 2412, -50, false);
    r.st.scan.count = 1;
    r.st.accept = kAcceptInfraEnumerated | kAcceptUnknownSets | kAcceptUnknownGets | kAcceptVirtualRole;
    // every request kind, both ways, many times over: nothing grows (the state is a fixed block; its counters only count)
    for (int round = 0; round < 50; ++round)
      for (int32_t t = 0; t < 700; ++t) {
        r.ask(false, t, 64);
        r.ask(true, t, 64);
      }
    CHECK(r.st.cursor <= r.st.scan.count && r.st.scan.count <= 1);   // (SCANCACHE_CLEAR among the requests empties it)
    // the largest zero answer is clipped at 64 KiB however long a request says it is
    Rig big;
    big.user.mem.resize(80 * 1024, 0xa5);
    big.st.accept = kAcceptUnknownGets;
    Answer a = big.ask(false, 9999, 0x7fffffff);
    CHECK(a.error == 0 && a.wrote == 64 * 1024 && big.rq.length == 64 * 1024);
  }

  // ---- the user client's kernel-buffer test (sheng bit 0x8): a range knows what lies inside it, exactly and without wrapping
  {
    uint8_t buf[64];
    const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
    uint32_t offset = 999;
    CHECK(shengKernelBuffer(base + 8, 16, buf, sizeof buf, offset) && offset == 8);
    CHECK(shengKernelBuffer(base, 64, buf, sizeof buf, offset) && offset == 0);
    CHECK(shengKernelBuffer(base + 63, 1, buf, sizeof buf, offset) && offset == 63);
    CHECK(!shengKernelBuffer(base + 63, 2, buf, sizeof buf, offset));                    // past the end
    CHECK(!shengKernelBuffer(base - 1, 1, buf, sizeof buf, offset));                     // before the start
    CHECK(!shengKernelBuffer(base - 0x100000000ull, uint32_t(0x100000000ull + 64), buf, sizeof buf, offset));   // no wraparound
    CHECK(shengKernelBuffer(base + 64, 0, buf, sizeof buf, offset) && offset == 64);     // an empty copy at the end is inside
    CHECK(!shengKernelBuffer(base + 64, 0, buf, 0, offset));                             // an empty range matches nothing
    CHECK(!shengKernelBuffer(0, 0, nullptr, 0, offset));                                  // null is never a kernel buffer
  }

  if (failures) {
    std::printf("apple80211_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("apple80211_host: all checks passed\n");
  return 0;
}
