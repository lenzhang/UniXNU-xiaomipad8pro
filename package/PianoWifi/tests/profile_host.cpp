// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of level 7's join profile rules (WifiProfile.h), which the kext's sysctl and the tablet's piano-wifi-join both
// apply: what a usable profile is, and that a wipe leaves nothing behind. The profiles here are made up for the test: no
// network of anyone's.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include profile_host.cpp -o /tmp/profile_host && /tmp/profile_host
#include "PianoDriverDefaults.h"
#include "WifiProfile.h"
#include "WifiDmaLayout.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static piano_wifi_profile base(uint8_t security)
{
  piano_wifi_profile p;
  std::memset(&p, 0, sizeof p);
  p.magic = PIANO_WIFI_PROFILE_MAGIC;
  p.version = PIANO_WIFI_PROFILE_VERSION;
  p.security = security;
  std::memcpy(p.ssid, "test-network", 12);
  p.ssid_len = 12;
  if (security == PianoWifiSecWpa2Psk) {
    std::memcpy(p.psk, "correct horse", 13);
    p.psk_len = 13;
  }
  return p;
}

// Drive the same table build, translation walk and stream attach as level 4.
// test-m2-sleep-args.py supplies these values from the installed profile.
static void installedAttach(uint32_t level, uint32_t translated, uint32_t l8)
{
  using namespace pianowifi;
  CHECK(level == 8 && translated == 1 && (l8 & kL8Rings));
  DmaConfig dma;
  dma.level = level;
  // OS4.0.5 pinned AMSS, PHY and AUX inputs with the installed DMA defaults.
  dma.imageSegments = (6930496 - kMhiSblBytes + kMhiSegBytes - 1) / kMhiSegBytes;
  dma.phyBytes = 290816;
  dma.auxBytes = 61440;
  dma.crashDump = true;
  dma.msiSink = true;
  dma.mode = level >= 6;
  dma.rx = kPreDefault & kPreRxRings;
  dma.dp = l8 & kL8Rings;
  dma.reoPool = true;
  const uint32_t bytes = dmaWindowBytes(dma);
  const uint32_t extra = packetIovaBytes(level, kPreDefault);
  CHECK(bytes && extra == 6142 * iova::kPageBytes);
  if (!bytes || !extra) return;
  constexpr uint64_t tablePa = 0x880000000ull;
  constexpr uint64_t dramTop = 0xe00000000ull;
  std::map<uint32_t, uint32_t> registers{
      {iova::kIdr0, iova::kIdr0S1ts | 128u},
      {iova::kIdr1, (6u << 28) | 83u},
      {iova::kIdr2, iova::kIdr2Ptfs4k | (2u << 4)},
  };
  auto read = [&](uint32_t off) { return registers[off]; };
  auto write = [&](uint32_t off, uint32_t value) { registers[off] = value; };
  const iova::Plan plan = iova::plan(kStreamEndpoint, kSmmuBytes, dramTop, read);
  CHECK(!plan.error);
  if (plan.error) return;
  std::vector<uint64_t> table(iova::tableBytes(bytes + extra) / sizeof(uint64_t), ~0ull);
  auto page = [bytes](uint32_t off) -> uint64_t {
    return off < bytes ? 0x890000000ull + 2ull * off : 0;
  };
  iova::Window window;
  const bool built = iova::buildWindow(window, table.data(), tablePa, bytes, kIovaWindowBase,
                                      1ull << iova::kPaBits[plan.pasize], page, extra);
  CHECK(built);
  if (!built) return;
  CHECK(window.bytes == bytes + extra);
  for (uint32_t off = 0; off < window.bytes; off += iova::kPageBytes)
    CHECK(iova::translate(window, uint64_t(window.base) + off) == page(off));
  CHECK(!iova::apply(plan, kStreamEndpoint, tablePa, read, write, [] { return true; }));
  CHECK(read(iova::s2crOffset(plan.slot)) == plan.bank);
  CHECK(!read(plan.cb + iova::kCbFsr));
  // Leaves at both ends of the reserved suffix must be reachable when used.
  uint64_t *packetLeaves = table.data() + 2 * iova::kTableEntries + bytes / iova::kPageBytes;
  constexpr uint64_t txPa = 0x8a0000000ull, rxPa = txPa + iova::kPageBytes;
  packetLeaves[0] = iova::readOnlyPageDesc(txPa);
  packetLeaves[extra / iova::kPageBytes - 1] = iova::pageDesc(rxPa);
  CHECK(iova::translate(window, uint64_t(window.base) + bytes) == txPa);
  CHECK(iova::translate(window, uint64_t(window.base) + window.bytes - iova::kPageBytes) == rxPa);
}

int main(int argc, char **argv)
{
  if (argc == 1) installedAttach(pianoboot::kDefaultWifiLevel, 1, pianowifi::kL8Default);
  else if (argc == 4) installedAttach(std::strtoul(argv[1], nullptr, 0), std::strtoul(argv[2], nullptr, 0),
                                       std::strtoul(argv[3], nullptr, 0));
  else return 2;
  piano_wifi_profile p = base(PianoWifiSecWpa2Psk);
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  p = base(PianoWifiSecOpen);
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  // the structure itself
  CHECK(piano_wifi_profile_problem(nullptr, sizeof p));
  CHECK(piano_wifi_profile_problem(&p, sizeof p - 1));
  p.magic = 0;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p = base(PianoWifiSecOpen);
  p.version = 2;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  // the name
  p = base(PianoWifiSecOpen);
  p.ssid_len = 0;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p.ssid_len = 33;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p.ssid_len = 32;
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  // the passphrase: none for an open network; 8 to 63 printable, or 64 hex, for WPA2-PSK
  p = base(PianoWifiSecOpen);
  p.psk_len = 8;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p = base(PianoWifiSecWpa2Psk);
  p.psk_len = 7;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p.psk_len = 0;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'a', 63);
  p.psk_len = 63;
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  p.psk[10] = 0x07;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  std::memset(p.psk, 'F', 64);
  p.psk_len = 64;
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  p.psk[63] = 'g';
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  p = base(7);
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  // the addresses
  p = base(PianoWifiSecOpen);
  p.flags = PianoWifiProfileBssid;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));   // all zeros
  p.bssid[0] = 0x01;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));   // a group address
  p.bssid[0] = 0x02;
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  p.flags |= PianoWifiProfileMac;
  p.mac[0] = 0x00;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));   // a station address that is not locally administered
  p.mac[0] = 0x02;
  CHECK(!piano_wifi_profile_problem(&p, sizeof p));
  p.flags |= 1u << 5;
  CHECK(piano_wifi_profile_problem(&p, sizeof p));
  // the wipe
  p = base(PianoWifiSecWpa2Psk);
  piano_wifi_profile_wipe(&p);
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&p);
  bool clean = true;
  for (unsigned i = 0; i < sizeof p; ++i) clean = clean && !bytes[i];
  CHECK(clean);
  CHECK(std::strcmp(piano_wifi_security_name(PianoWifiSecWpa2Psk), "WPA2-PSK") == 0);
  // the file's text (piano_wifi_profile_parse, shared by the helper and the kext)
  {
    const char text[] = "# the owner's network\r\nssid=my home\r\nsecurity=wpa2-psk\r\npsk=correct horse\r\n\r\n"
                        "bssid=3c:52:a1:10:20:30\n";
    piano_wifi_profile q;
    CHECK(piano_wifi_profile_parse(reinterpret_cast<const uint8_t *>(text), sizeof text - 1, &q) == nullptr);
    CHECK(q.ssid_len == 7 && std::memcmp(q.ssid, "my home", 7) == 0 && q.security == PianoWifiSecWpa2Psk);
    CHECK(q.psk_len == 13 && (q.flags & PianoWifiProfileBssid) && q.bssid[0] == 0x3c && q.bssid[5] == 0x30);
    const char open[] = "ssid=cafe\nsecurity=open\n";
    CHECK(piano_wifi_profile_parse(reinterpret_cast<const uint8_t *>(open), sizeof open - 1, &q) == nullptr);
    CHECK(q.security == PianoWifiSecOpen && q.psk_len == 0 && q.ssid_len == 4);
    // a file still being written: no final newline (a passphrase cut short would pass every other rule)
    const char half[] = "ssid=cafe\nsecurity=wpa2-psk\npsk=correct hor";
    CHECK(piano_wifi_profile_parse(reinterpret_cast<const uint8_t *>(half), sizeof half - 1, &q) != nullptr);
    const char nonl[] = "ssid=cafe\nsecurity=open";
    CHECK(piano_wifi_profile_parse(reinterpret_cast<const uint8_t *>(nonl), sizeof nonl - 1, &q) != nullptr);
    piano_wifi_profile_stamp s1 = {7, 99, 1, 2, 3, 4}, s2 = s1;
    CHECK(piano_wifi_profile_stamp_same(&s1, &s2));
    s2.ctime_nsec = 5;   // a chmod
    CHECK(!piano_wifi_profile_stamp_same(&s1, &s2));
    const char *bad[] = {"ssid=x\nsecurity=wep\n", "ssid=x\n", "ssid=x\nsecurity=open\ncolour=blue\n",
                         "ssid=x\nsecurity=wpa2-psk\npsk=short\n", "ssid=x\nsecurity=open\nmac=02:00:00:00:00\n",
                         "ssid=012345678901234567890123456789012\nsecurity=open\n"};
    for (const char *b : bad)
      CHECK(piano_wifi_profile_parse(reinterpret_cast<const uint8_t *>(b), uint32_t(std::strlen(b)), &q) != nullptr);
  }
  std::printf(failures ? "profile_host: %d check(s) failed\n" : "profile_host: all passed\n", failures);
  return failures ? 1 : 0;
}
