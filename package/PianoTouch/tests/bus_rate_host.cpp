// SPDX-License-Identifier: BSD-2-Clause-Patent
// The SPI rate at the first start: halfRate(), identify() and firmware() as PianoTouch.cpp has them (run-bus-rate-host.sh takes them
// out of it) against a controller whose wires carry the bytes only up to a rate. Its engine's loopback always passes.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../Nt36532.h"

using namespace pianotouch;
static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)

static void note(const char *, ...) {}
static void stage(int, const char *) {}
static const char *hex(const uint8_t *, unsigned, char *out, size_t) { return out[0] = 0, out; }
static uint64_t nowMs() { return 0; }
static void IODelay(unsigned) {}
static int level(int) { return 0; }
static void setCtl(int, uint32_t) {}
enum { kLcdId };
constexpr uint32_t kOe = 1, kEgpioEnable = 2, kEgpioPresent = 4;
constexpr int kPanelBoe = 1, kPanelCsot = 0, kPanelUnknown = -1;
static struct Pin { struct { uint64_t va; } page; uint32_t ctl; } gPin[1];
static const uint8_t piano_touch_firmware_boe[1] = {}, piano_touch_firmware_csot[1] = {};
static const uint64_t piano_touch_firmware_boe_size = 0, piano_touch_firmware_csot_size = 0;
static struct { uint32_t khz, bus; } gArgs;

struct PianoTouch {
  enum class BusKind : uint8_t { none, geni, gpio };
  BusKind fBus = BusKind::geni;
  bool fRateProven = false, quiet = false, engine = true;
  Chip fChip;
  Image fImage;
  uint8_t fw[64] = {}, tx[256], rx[256];
  const uint8_t *fFw = fw;
  uint32_t fFwBytes = sizeof fw, fDownloads = 0;
  const char *fFwName = "";
  int fPanel = 0;
  struct { void clear() {} } fPin;
  struct { void started(uint64_t) {} } fQuiet;
  // The controller: what its lines carry, and how often the engine came up.
  uint32_t reads, writes, page = 0, ups = 0;
  bool damaged = false;

  PianoTouch(uint32_t khz, uint32_t readsUpTo, uint32_t writesUpTo) : reads(readsUpTo), writes(writesUpTo)
  {
    gArgs = {khz, 0};
    fImage.count = 2;
    fImage.part[0].size = fImage.part[1].size = 16;
    fChip.bus = {this, xfer, [](void *, unsigned) {}, 128, 128};
    fChip.tx = tx;
    fChip.rx = rx;
    fChip.txBytes = fChip.rxBytes = sizeof tx;
  }
  static int xfer(void *self, const uint8_t *tx, uint8_t *rx, uint32_t len) { return static_cast<PianoTouch *>(self)->transfer(tx, rx, len); }
  int transfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
  {
    const uint32_t khz = fBus == BusKind::gpio ? 1000 : gArgs.khz;
    if (tx[0] == 0xff) return page = uint32_t(tx[1]) << 15 | uint32_t(tx[2]) << 7, 0;
    const uint32_t at = page + (tx[0] & 0x7f);
    if (!rx) {
      if (at == kSwrst) damaged = false;   // a new attempt
      damaged = damaged || khz > writes;
      return 0;
    }
    memset(rx, khz > reads ? 0xff : 0, len);
    if (khz > reads) return 0;
    if (at == kHwRegs[0].trim) memcpy(rx + 2, "\x0e\x00\x00\x32\x65\x03", 6);
    if (at == kEventCascadeE + kEvResetComplete) rx[2] = damaged ? 0 : kResetStateInit;
    return 0;
  }
  bool inputQuiescing() const { return quiet; }
  bool geniUp() { return ++ups, engine; }
  bool gpioUp() { return fBus = BusKind::gpio, true; }
  bool halfRate();
  bool identify();
  bool firmware();
};
#include PIANO_BUS_RATE

int main()
{
  constexpr uint32_t kAny = 1000000;
  { PianoTouch t(19200, kAny, kAny);      // what both panels do
    CHECK(t.identify() && t.firmware() && gArgs.khz == 19200 && !t.ups && t.fDownloads == 1 && t.fRateProven); }
  { PianoTouch t(19200, 9600, 9600);      // no trim ID at the full rate: half of it, before SPI by hand
    CHECK(t.identify() && t.ups == 1 && gArgs.khz == 9600 && t.fBus == PianoTouch::BusKind::geni);
    CHECK(t.firmware() && t.ups == 1 && t.fDownloads == 1); }
  { PianoTouch t(19200, kAny, 9600);      // the ID comes back, the CRC refuses the image
    CHECK(t.identify() && !t.ups);
    CHECK(t.firmware() && t.ups == 1 && gArgs.khz == 9600 && t.fDownloads == 2); }
  { PianoTouch t(19200, 1000, 1000);      // not at half the rate either: by hand, as before
    CHECK(t.identify() && t.ups == 1 && t.fBus == PianoTouch::BusKind::gpio && t.firmware()); }
  { PianoTouch t(19200, kAny, 0);         // an image that is never taken ends
    CHECK(t.identify() && !t.firmware() && t.ups == 1 && t.fDownloads == 2 && !t.fRateProven); }
  { PianoTouch t(19200, 0, 0);            // no controller
    CHECK(!t.identify() && t.ups == 1); }
  { PianoTouch t(19200, 1000, 1000);      // the engine does not come up again
    t.engine = false;
    CHECK(t.identify() && t.ups == 1 && t.fBus == PianoTouch::BusKind::gpio); }
  { PianoTouch t(9600, 1000, 9600);       // a slower rate asked for: nothing below it is tried
    CHECK(t.identify() && !t.ups && t.fBus == PianoTouch::BusKind::gpio); }
  { PianoTouch t(19200, kAny, kAny);      // a later reload that fails (the panel lost power): the rate is not the reason
    CHECK(t.identify() && t.firmware());
    t.writes = 0;
    CHECK(!t.firmware() && !t.ups && gArgs.khz == 19200); }
  { PianoTouch t(19200, 0, 0);            // the display went off meanwhile
    t.quiet = true;
    CHECK(!t.identify() && !t.firmware() && !t.ups && gArgs.khz == 19200); }
  printf("bus_rate_host: %u checks passed\n", checks);
}
