// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoUnitIdentity.h: the unit's MLB and ROM go into NVRAM from the device tree once per boot, or nothing does.
// The failure shapes it guards (docs/identity.md section 11): a value of another unit echoed into a log line; a malformed value
// published as an identity; half a pair published; a value rewritten although NVRAM holds it; a write that was not read back.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. unit_identity_host.cpp -o /tmp/unit_identity_host && /tmp/unit_identity_host
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "PianoUnitIdentity.h"

using namespace pianounitidentity;

static int failures;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

// Made-up values, never a unit's: the ones tooling/adt/test-adt-unit-identity.py uses, and the malformed ones beside them.
const char kMlb[] = "TESTMLB000000000A";          // 17 letters and digits
const char kRom[] = "0c0d0e0f1000";               // 12 hex digits, unicast, not locally administered; its bytes include a NUL
const uint8_t kRomValue[kRomBytes] = {0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x00};
const char kRomLocal[] = "0e0d0e0f1000";          // locally administered unicast (first octet bit 1 set), as a Wi-Fi MAC is
const uint8_t kRomLocalValue[kRomBytes] = {0x0e, 0x0d, 0x0e, 0x0f, 0x10, 0x00};
const char kRomWifi[] = "020000000001";           // a unit's locally administered Wi-Fi address, aligned as ROM
const uint8_t kRomWifiValue[kRomBytes] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

// NVRAM as IODTNVRAM keeps it: a variable's bytes under its key, or nothing.
struct Model {
  std::map<std::string, std::vector<uint8_t>> vars;
  unsigned copies = 0, writes = 0;
  bool take = true;       // false: NVRAM refuses every write
  bool lie = false;       // with take false: the value lands all the same, so only the answer tells
  bool scramble = false;  // a write is taken, but something else is read back

  static unsigned copy(void *context, const char *key, void *out, size_t capacity) {
    Model &m = *static_cast<Model *>(context);
    ++m.copies;
    auto it = m.vars.find(key);
    if (it == m.vars.end()) return 0;
    if (it->second.empty()) return kMaxBytes + 1;   // a value of another type: never "the same"
    const size_t n = std::min(it->second.size(), capacity);
    if (n) std::memcpy(out, it->second.data(), n);
    return unsigned(it->second.size());
  }
  static bool set(void *context, const char *key, const void *bytes, size_t length) {
    Model &m = *static_cast<Model *>(context);
    ++m.writes;
    const uint8_t *b = static_cast<const uint8_t *>(bytes);
    if (!m.take) {
      if (m.lie) m.vars[key] = std::vector<uint8_t>(b, b + length);
      return false;
    }
    m.vars[key] = std::vector<uint8_t>(b, b + length);
    if (m.scramble) m.vars[key][0] ^= 1;
    return true;
  }
  Store store() { return Store{this, copy, set}; }
};

// The device tree as the registry hands a string out: the characters and the NUL.
Property text(const char *s) { return Property{s, std::strlen(s) + 1}; }
Property bare(const char *s) { return Property{s, std::strlen(s)}; }
const Property kNone{nullptr, 0};

// NVRAM's variable under `key` is exactly these bytes.
bool holds(const Model &m, const char *key, const void *bytes, size_t n) {
  auto it = m.vars.find(key);
  return it != m.vars.end() && it->second.size() == n && std::memcmp(it->second.data(), bytes, n) == 0;
}

// No text this test builds may carry a value: the well-formed ones and the malformed ones.
std::vector<std::pair<const void *, size_t>> secrets;
void keepSecret(const char *s) { secrets.emplace_back(s, std::strlen(s)); }
bool echoes(const char *line) {
  const uint8_t *l = reinterpret_cast<const uint8_t *>(line);
  for (const auto &s : secrets)
    if (std::search(l, l + std::strlen(line), static_cast<const uint8_t *>(s.first),
                    static_cast<const uint8_t *>(s.first) + s.second) != l + std::strlen(line))
      return true;
  return false;
}
std::string line(const Report &r) {
  char text[kTextBytes];
  const size_t n = describe(r, text, sizeof text);
  CHECK(n < sizeof text && text[n] == 0 && std::strlen(text) == n);
  CHECK(!echoes(text));
  return text;
}

int main() {
  keepSecret(kMlb);
  keepSecret(kRom);
  keepSecret("0C0D0E0F1000");
  keepSecret(kRomLocal);
  keepSecret(kRomWifi);
  secrets.emplace_back(kRomValue, sizeof kRomValue);
  secrets.emplace_back(kRomLocalValue, sizeof kRomLocalValue);
  secrets.emplace_back(kRomWifiValue, sizeof kRomWifiValue);

  // The two variables Apple's services read, under the EFI global GUID, exactly as XNU spells a canonical key.
  CHECK(std::string(kMlbKey) == "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB");
  CHECK(std::string(kRomKey) == "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM");

  // ADT absent (every image without the identity file): nothing is read from NVRAM and nothing written.
  {
    Model m;
    Store s = m.store();
    const Identity id = shape(kNone, kNone);
    CHECK(id.mlb == Shape::kAbsent && id.rom == Shape::kAbsent);
    const Report r = publish(id, &s);
    CHECK(r.mlb == Verdict::kAbsent && r.rom == Verdict::kAbsent && r.writes == 0);
    CHECK(m.copies == 0 && m.writes == 0 && m.vars.empty());
    CHECK(line(r) == "nothing set: the device tree carries neither mlb-serial-number nor piano-unit-rom");
  }

  // ADT present, NVRAM empty: both are set, as the identity file's bytes, under the two keys.
  {
    Model m;
    Store s = m.store();
    const Identity id = shape(text(kMlb), text(kRom));   // as the device tree carries a string: with its NUL
    CHECK(id.mlb == Shape::kWellFormed && id.rom == Shape::kWellFormed);
    CHECK(std::memcmp(id.mlbBytes, kMlb, kMlbBytes) == 0 && std::memcmp(id.romBytes, kRomValue, kRomBytes) == 0);
    const Report r = publish(id, &s);
    CHECK(r.mlb == Verdict::kSet && r.rom == Verdict::kSet && r.writes == 2);
    CHECK(m.writes == 2 && m.vars.size() == 2);
    CHECK(holds(m, kMlbKey, kMlb, kMlbBytes) && holds(m, kRomKey, kRomValue, kRomBytes));
    CHECK(line(r) == "MLB set (17 bytes), ROM set (6 bytes)");
    // Same again in the same boot: NVRAM holds both byte for byte, so neither is written.
    const Report again = publish(id, &s);
    CHECK(again.mlb == Verdict::kPresent && again.rom == Verdict::kPresent && again.writes == 0);
    CHECK(m.writes == 2);
    CHECK(line(again) == "MLB already present (17 bytes), ROM already present (6 bytes)");
  }

  // NVRAM holds another value: it is replaced; the one that already matches is not written.
  {
    Model m;
    Store s = m.store();
    const Identity id = shape(text(kMlb), text(kRom));
    m.vars[kMlbKey] = std::vector<uint8_t>(kMlbBytes, 'X');
    m.vars[kRomKey].assign(kRomValue, kRomValue + kRomBytes);
    const Report r = publish(id, &s);
    CHECK(r.mlb == Verdict::kSet && r.rom == Verdict::kPresent && r.writes == 1 && m.writes == 1);
    CHECK(holds(m, kMlbKey, kMlb, kMlbBytes));
    CHECK(line(r) == "MLB set (17 bytes), ROM already present (6 bytes)");
    // A value of another length, and a value of another type (one copy() cannot compare): both differ, so both are replaced.
    m.vars[kRomKey].assign(5, 0x11);
    m.vars[kMlbKey].clear();
    const Report other = publish(id, &s);
    CHECK(other.mlb == Verdict::kSet && other.rom == Verdict::kSet && m.writes == 3);
    CHECK(holds(m, kMlbKey, kMlb, kMlbBytes) && holds(m, kRomKey, kRomValue, kRomBytes));
    // The right value and one byte more, and the right value cut short: not the same value, so both are replaced.
    m.vars[kMlbKey].assign(kMlb, kMlb + kMlbBytes);
    m.vars[kMlbKey].push_back(0);
    m.vars[kRomKey].assign(kRomValue, kRomValue + kRomBytes - 1);
    const Report longer = publish(id, &s);
    CHECK(longer.mlb == Verdict::kSet && longer.rom == Verdict::kSet && longer.writes == 2 && m.writes == 5);
    CHECK(holds(m, kMlbKey, kMlb, kMlbBytes) && holds(m, kRomKey, kRomValue, kRomBytes));
  }

  // Malformed: refused without a write, without a read, and without the value in the line; its well-formed partner is held back.
  const char *badMlb[] = {"TESTMLB000000", "TESTMLB000000000", "TESTMLB000000000AB", "TESTMLB-000000000A", "TEST MLB000000000A",
                          "TESTMLB000000000\n"};
  for (const char *bad : badMlb) {
    keepSecret(bad);
    Model m;
    Store s = m.store();
    const Report r = publish(shape(text(bad), text(kRom)), &s);
    CHECK(r.mlb == Verdict::kMalformed && r.rom == Verdict::kHeldBack && r.writes == 0);
    CHECK(m.copies == 0 && m.writes == 0 && m.vars.empty());
    const std::string t = line(r);
    CHECK(t.rfind("nothing set: mlb-serial-number malformed (", 0) == 0);
    CHECK(t.find(", piano-unit-rom held back (the identity is the pair)") != std::string::npos);
  }
  // short, long, not hex, multicast, all zero, a leading space (a locally administered address is well formed)
  const char *badRom[] = {"0c0d0e0f10", "0c0d0e0f100000", "0c0d0e0f100g", "0d0d0e0f1000", "000000000000", " 0c0d0e0f1000"};
  for (const char *bad : badRom) {
    keepSecret(bad);
    Model m;
    Store s = m.store();
    const Report r = publish(shape(text(kMlb), text(bad)), &s);
    CHECK(r.rom == Verdict::kMalformed && r.mlb == Verdict::kHeldBack && r.writes == 0);
    CHECK(m.copies == 0 && m.writes == 0 && m.vars.empty());
    const std::string t = line(r);
    CHECK(t.find("mlb-serial-number held back (the identity is the pair), piano-unit-rom malformed (") != std::string::npos);
  }
  {
    Model m;
    Store s = m.store();
    const Report r = publish(shape(text("TESTMLB-000000000A"), text("000000000000")), &s);
    CHECK(r.mlb == Verdict::kMalformed && r.rom == Verdict::kMalformed && m.writes == 0);
    CHECK(line(r) == "nothing set: mlb-serial-number malformed (18 bytes; refused, not echoed), "
                    "piano-unit-rom malformed (12 bytes; refused, not echoed)");
  }
  // Lower-case letters are an MLB (the identity file's rule) and upper-case hex is the same ROM.
  {
    Model m;
    Store s = m.store();
    const Report r = publish(shape(bare("testmlb000000000a"), bare("0C0D0E0F1000")), &s);
    CHECK(r.mlb == Verdict::kSet && r.rom == Verdict::kSet);
    CHECK(holds(m, kRomKey, kRomValue, kRomBytes));
  }
  // A locally administered unicast ROM is well formed (bit 1 set), and so is one aligned to a unit's Wi-Fi address; a
  // non-zero unicast address with a zero first octet is well formed too.
  {
    for (const auto &row : {std::pair<const char *, const uint8_t *>{kRomLocal, kRomLocalValue},
                            std::pair<const char *, const uint8_t *>{kRomWifi, kRomWifiValue}}) {
      Model m;
      Store s = m.store();
      const Identity id = shape(text(kMlb), text(row.first));
      CHECK(id.rom == Shape::kWellFormed && std::memcmp(id.romBytes, row.second, kRomBytes) == 0);
      const Report r = publish(id, &s);
      CHECK(r.mlb == Verdict::kSet && r.rom == Verdict::kSet && r.writes == 2);
      CHECK(holds(m, kRomKey, row.second, kRomBytes));
      CHECK(line(r) == "MLB set (17 bytes), ROM set (6 bytes)");
    }
    CHECK(shape(text(kMlb), text("000000000001")).rom == Shape::kWellFormed);
    CHECK(shape(text(kMlb), text("000000000000")).rom == Shape::kMalformed);
    CHECK(shape(text(kMlb), text("010000000001")).rom == Shape::kMalformed);
  }

  // Half a pair is no identity: the well-formed one is held back, whatever NVRAM holds.
  {
    Model m;
    Store s = m.store();
    const Identity mlbOnly = shape(text(kMlb), kNone), romOnly = shape(kNone, text(kRom));
    CHECK(mlbOnly.mlb == Shape::kWellFormed && mlbOnly.rom == Shape::kAbsent);
    const Report a = publish(mlbOnly, &s), b = publish(romOnly, &s);
    CHECK(a.mlb == Verdict::kHeldBack && a.rom == Verdict::kAbsent && b.mlb == Verdict::kAbsent && b.rom == Verdict::kHeldBack);
    CHECK(a.writes == 0 && b.writes == 0 && m.writes == 0 && m.vars.empty());
    CHECK(line(a) == "nothing set: mlb-serial-number held back (the identity is the pair), piano-unit-rom absent");
    CHECK(line(b) == "nothing set: mlb-serial-number absent, piano-unit-rom held back (the identity is the pair)");
    // An empty property is present and malformed, not absent.
    CHECK(shape(text(""), text(kRom)).mlb == Shape::kMalformed && shape(text(kMlb), text("")).rom == Shape::kMalformed);
    CHECK(shape(Property{nullptr, 5}, kNone).mlb == Shape::kAbsent);   // no bytes: no property, whatever the length says
  }

  // No NVRAM this boot (no IODTNVRAM at /options): nothing set, and the line says why.
  {
    const Report r = publish(shape(text(kMlb), text(kRom)), nullptr);
    CHECK(r.mlb == Verdict::kNoNvram && r.rom == Verdict::kNoNvram && r.writes == 0);
    CHECK(line(r) == "nothing set: MLB not set (no NVRAM to hold it), ROM not set (no NVRAM to hold it)");
    // A pair that is not well formed is judged before NVRAM is missed: malformed and held back read the same with or without it.
    CHECK(publish(shape(text("TESTMLB-000000000A"), text(kRom)), nullptr).mlb == Verdict::kMalformed);
    CHECK(publish(shape(text(kMlb), kNone), nullptr).mlb == Verdict::kHeldBack);
  }

  // A write NVRAM refuses, and a write that does not read back equal: refused, never counted as set.
  {
    Model m;
    m.take = false;
    Store s = m.store();
    const Report r = publish(shape(text(kMlb), text(kRom)), &s);
    CHECK(r.mlb == Verdict::kRefused && r.rom == Verdict::kRefused && r.writes == 0 && m.writes == 2 && m.vars.empty());
    CHECK(std::strstr(line(r).c_str(), "MLB refused (NVRAM did not take it, or did not read back equal)") != nullptr);
  }
  {
    Model m;
    m.scramble = true;
    Store s = m.store();
    const Report r = publish(shape(text(kMlb), text(kRom)), &s);
    CHECK(r.mlb == Verdict::kRefused && r.rom == Verdict::kRefused && r.writes == 0);
  }

  // The words a tablet check reads from the registry property.
  CHECK(std::string(verdictWord(Verdict::kAbsent)) == "absent" && std::string(verdictWord(Verdict::kMalformed)) == "malformed");
  CHECK(std::string(verdictWord(Verdict::kHeldBack)) == "held-back" && std::string(verdictWord(Verdict::kNoNvram)) == "no-nvram");
  CHECK(std::string(verdictWord(Verdict::kSet)) == "set" && std::string(verdictWord(Verdict::kPresent)) == "present");
  CHECK(std::string(verdictWord(Verdict::kRefused)) == "refused");

  // A write NVRAM says it did not take is refused, whatever would be read back afterwards.
  {
    Model m;
    m.take = false;
    m.lie = true;
    Store s = m.store();
    const Report r = publish(shape(text(kMlb), text(kRom)), &s);
    CHECK(r.mlb == Verdict::kRefused && r.rom == Verdict::kRefused && r.writes == 0 && m.writes == 2);
  }

  // Only the exact formats pass. A shorter text is malformed even where more characters follow it in the property's bytes, and
  // so are a longer one and one with a NUL inside.
  for (size_t n = 0; n <= 18; ++n) {
    const Property p{"TESTMLB000000000AB", n};
    CHECK(shape(p, text(kRom)).mlb == (n == kMlbBytes ? Shape::kWellFormed : Shape::kMalformed));
  }
  for (size_t n = 0; n <= 14; ++n) {
    const Property p{"0c0d0e0f1011zz", n};
    CHECK(shape(text(kMlb), p).rom == (n == 2 * kRomBytes ? Shape::kWellFormed : Shape::kMalformed));
  }
  CHECK(shape(Property{"TEST\0MLB000000000A", 17}, text(kRom)).mlb == Shape::kMalformed);

  // A long line is cut off and still terminated.
  {
    char small[40];
    const Report r{Verdict::kRefused, Verdict::kRefused, kMlbBytes, kRomBytes, 0};
    const size_t n = describe(r, small, sizeof small);
    CHECK(n == sizeof small - 1 && small[n] == 0 && !echoes(small));
  }

  // A fleet: every made-up pair well formed, set once, present the second time, and two units never share NVRAM content.
  {
    std::vector<uint8_t> previous;
    unsigned distinct = 0;
    for (unsigned i = 0; i < 256; ++i) {
      char mlb[18], rom[13];
      std::snprintf(mlb, sizeof mlb, "TESTMLB%010u", i * 7919u);
      std::snprintf(rom, sizeof rom, "%02x%02x%02x%02x%02x%02x", 0x0c, 0x0d, 0x0e, 0x0f, i, i ^ 0x5a);
      Model m;
      Store s = m.store();
      const Identity id = shape(text(mlb), text(rom));
      CHECK(id.mlb == Shape::kWellFormed && id.rom == Shape::kWellFormed);
      const Report r = publish(id, &s), again = publish(id, &s);
      CHECK(r.mlb == Verdict::kSet && r.rom == Verdict::kSet && r.writes == 2);
      CHECK(again.mlb == Verdict::kPresent && again.rom == Verdict::kPresent && again.writes == 0 && m.writes == 2);
      CHECK(m.vars[kMlbKey] == std::vector<uint8_t>(mlb, mlb + kMlbBytes));
      CHECK(m.vars[kRomKey].size() == kRomBytes && m.vars[kRomKey][4] == uint8_t(i) && m.vars[kRomKey][5] == uint8_t(i ^ 0x5a));
      if (!previous.empty() && previous != m.vars[kRomKey]) ++distinct;
      previous = m.vars[kRomKey];
      CHECK(!echoes(line(r).c_str()));
    }
    CHECK(distinct == 255);
  }

  if (failures) {
    std::printf("unit_identity_host: %d check(s) FAILED\n", failures);
    return 1;
  }
  std::printf("unit_identity_host: all checks passed (MLB and ROM set once from the device tree, never echoed; a malformed or "
              "half pair sets nothing)\n");
  return 0;
}
