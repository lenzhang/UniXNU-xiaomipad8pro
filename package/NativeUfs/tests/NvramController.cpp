// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the production controller, queue, lease and UFS command path.
// IOKit property storage and the delayed call are synchronous test doubles.
#include "UfsModel.h"
#include "../../../firmware/bootmenu/guard/boot_guard.h"   // BOOT_GUARD_SLOTS, as NativeUfs.cpp's PianoStore.h brings it in
#include "../../include/PianoNvramDisk.h"

constexpr unsigned kLogReserveBlocks = 32 * 256, kExportBlocks = 256 * 256, kSecondScale = 1000000;
constexpr IOReturn kIOReturnNoSpace = 1, kIOReturnUnsupported = 2;
static bool gStoreGeometryValid = true, gPoolOnly = true;
static uint64_t gStoreRegionFirst, gStoreRegionBlocks;
static struct { uint64_t first, alternateLba; } gStoreGeometry;
static const char *gStorePartition = "macos_data";
static unsigned gStoreMode = 2;
static unsigned storeMode () { return gStoreMode; }
static uint64_t reserveBlocks () { return 1024 * 256; }
static bool shutdownContextSafe () { return !gHostPanic; }
static int native_ufs_part_read (unsigned, pn64, unsigned, void *) { abort (); }
static void clock_interval_to_absolutetime_interval (unsigned n, unsigned scale, uint64_t *t)
{
  *t = uint64_t (n) * scale;
}
struct IOLock {};
static IOLock *IOLockAlloc () { return new IOLock; }
static void IOLockFree (IOLock *lock) { delete lock; }
static void *IOMallocData (size_t n) { return malloc (n); }
static void IOFreeData (void *p, size_t) { free (p); }
using thread_call_param_t = void *;
constexpr int THREAD_CALL_PRIORITY_LOW = 0, THREAD_CALL_OPTIONS_ONCE = 1;
struct Call {
  void (*fn) (void *, void *);
  void *context;
  uint64_t deadline;
};
using thread_call_t = Call *;
static Call timer;
static Call *thread_call_allocate_with_options (decltype (timer.fn) fn, void *ctx, int, int)
{
  timer = {fn, ctx, 0};
  return &timer;
}
static void thread_call_enter_delayed (Call *call, uint64_t deadline) { call->deadline = deadline; }
static void thread_call_cancel_wait (Call *call) { call->deadline = 0; }
static void thread_call_free (Call *call) { assert (!call->deadline); }
static void fire ()
{
  assert (timer.deadline);
  m.now = std::max (m.now, timer.deadline);
  timer.deadline = 0;
  timer.fn (timer.context, nullptr);
  assert (!gSlotsBusy);
}

using IOByteCount = size_t;
using UInt8 = uint8_t;
#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T, B)
#define OSDynamicCast(T, obj) dynamic_cast<T *> (obj)
#define IOLog(...) ((void)0)
static int gIODTPlane;
struct OSObject {
  virtual ~OSObject () = default;
  void release () { abort (); }
};
struct OSData : OSObject {
  unsigned getLength () { abort (); }
  const void *getBytesNoCopy () { abort (); }
};
struct IORegistryEntry : OSObject {
  static IORegistryEntry *fromPath (const char *, int) { abort (); }
  OSObject *copyProperty (const char *) { abort (); }
  bool metaCast (const char *) { abort (); }
};
struct IOService : IORegistryEntry {
  static IOService *getResourceService () { abort (); }
  bool init () { abort (); }
  bool attach (IOService *) { abort (); }
  bool start (IOService *) { abort (); }
  void detach (IOService *) { abort (); }
  void registerService () { abort (); }
};
struct IONVRAMController : IOService {
  std::map<std::string, uint64_t> numbers;
  std::map<std::string, std::vector<uint8_t>> receipts;
  void setProperty (const char *key, uint64_t value, unsigned) { numbers[key] = value; }
  void setProperty (const char *key, const uint8_t *value, unsigned len) { receipts[key] = {value, value + len}; }
  virtual void free () {}
  virtual IOReturn select (uint32_t) = 0;
  virtual IOReturn eraseBank () = 0;
  virtual IOReturn read (IOByteCount, UInt8 *, IOByteCount) = 0;
  virtual IOReturn write (IOByteCount, UInt8 *, IOByteCount) = 0;
  virtual void sync () = 0;
};
#include "../NvramController.h"
struct SHA256_CTX {};                                      // RootLayout.h's checksum and byte order only; its walk is StoreDerived's test
static void SHA256_Init (SHA256_CTX *) { abort (); }
static void SHA256_Update (SHA256_CTX *, const void *, size_t) { abort (); }
static void SHA256_Final (uint8_t *, SHA256_CTX *) { abort (); }
static void rootStage (const char *) {}
#include "../RootLayout.h"
constexpr uint32_t kIOMessageSystemWillPowerOff = 0xe0000250, kIOMessageSystemWillRestart = 0xe0000310;
static int findTypedPartition (const char *, const uint8_t *, uint32_t *, uint64_t *, uint64_t *);
#include "../OffCharge.h"

static pn8 media[PN_REGION], mapBytes[PN_HANDOFF], bank[PN_BANK], readback[PN_BANK];
static constexpr StoreWindow aperture {1048576, PN_BLOCKS};
static void snapshot (const char *marker, bool policy = false)
{
  pn_empty_bank (bank);
  unsigned n = 0;
  auto add = [&] (const char *name, const char *value) {
    assert (pn_append (bank + 48, PN_BANK - 48, &n, name, strlen (name),
                       reinterpret_cast<const pn8 *> (value), strlen (value)));
  };
  if (marker) add (PN_QUAL_KEY, marker);
  if (policy) add ("boot-args", "excluded");
  pn_put32 (bank + 16, pn_adler (bank));
}

// ---- OffCharge.h: "super" at block 5000, "charger" at 54016 (its header, then the word) ----
static uint8_t super[8 * PN_BLOCK], charger[4 * PN_BLOCK];
static const char *gMissing = "";
static int findTypedPartition (const char *name, const uint8_t *, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!strcmp (name, gMissing)) return 0;
  *lun = 0;
  *first = !strcmp (name, "super") ? 5000 : 54016;
  *blocks = !strcmp (name, "super") ? 1 << 20 : 256;
  assert (!strcmp (name, "super") || !strcmp (name, "charger"));
  return 1;
}
static void put32 (uint8_t *at, uint32_t v) { memcpy (at, &v, 4); }
static unsigned gWord () { return charger[PN_BLOCK]; }

static void offCharge ()
{
  unsigned writes = 0;
  bool spoil = false;
  auto fresh = [&] (Fault f = Fault::None) {
    reset (f);
    m.onBlockCommand = [&] (uint8_t lun, const uint8_t *cdb, uint8_t *data) {
      if (cdb[0] == 0x35 || cdb[0] == 0x1b) return;
      const uint64_t lba = loadBe32 (cdb + 2);
      const unsigned n = cdb[7] * 256 + cdb[8];
      const bool inSuper = lba >= 5000 && lba + n <= 5000 + sizeof super / PN_BLOCK;
      assert (!lun && (inSuper || (lba >= 54016 && lba + n <= 54018)));
      auto *p = inSuper ? super + (lba - 5000) * PN_BLOCK : charger + (lba - 54016) * PN_BLOCK;
      if (cdb[0] == 0x28) { memcpy (data, p, n * PN_BLOCK); return; }
      assert (cdb[0] == 0x2a && cdb[1] == 8 && lba == 54017 && n == 1);   // the one block, through the device's cache
      assert (!gShutdownStarted);                                        // before the last flush
      ++writes;
      memcpy (p, data, PN_BLOCK);
      if (spoil) p[100] ^= 1;
    };
    memset (super, 0, sizeof super);
    put32 (super + PN_BLOCK, kSuperMagic);
    put32 (super + PN_BLOCK + 40, 2 * PN_BLOCK);
    put32 (super + PN_BLOCK + 44, 3);
    memset (super + 5 * PN_BLOCK, 0x5b, PN_BLOCK);                        // slot B's table: 3 blocks, then slot A's 2
    memset (charger, 0x77, sizeof charger);
    const uint32_t header[] = { kOffChargeMagic, 2, 0, 1 }, word[] = { 2, 0, 0x12345678 };
    memcpy (charger, header, sizeof header);
    memcpy (charger + PN_BLOCK, word, sizeof word);
    writes = 0;
    spoil = false;
    gStoreMode = 2;
    gMissing = "";
  };
  fresh ();
  assert (rootCrc32 (reinterpret_cast<const uint8_t *> ("123456789"), 9) == 0xcbf43926);   // zlib.crc32, the installer's
  const uint32_t sum = (rootCrc32 (super + 5 * PN_BLOCK, PN_BLOCK) & 0x7fffffff) ?: 1;
  auto before = [&] { return std::vector<uint8_t> (charger, charger + sizeof charger); };

  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);                    // nobody allowed it: no command at all
  assert (!m.doorbells && !gOffChargeAllowed);
  assert (!offChargeAllow (sum) && gOffChargeAllowed == sum && !writes);
  const unsigned bells = m.doorbells;
  offChargeAtPowerOff (kIOMessageSystemWillRestart);                     // a restart: no command at all
  assert (m.doorbells == bells && gWord () == 2);
  auto expected = before ();
  expected[PN_BLOCK] = 1;
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  assert (writes == 1 && before () == expected && linesContain ("HyperOS's charging picture") && !gSlotsBusy);
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);                    // it says 1 already
  assert (writes == 1);
  assert (!offChargeAllow (0) && !gOffChargeAllowed);                    // turned off again
  charger[PN_BLOCK] = 2;
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  assert (writes == 1 && gWord () == 2);

  // Refused at the start: then a power-off writes nothing.
  auto refused = [&] (const char *part, std::function<void ()> change) {
    fresh ();
    change ();
    const char *why = offChargeAllow (sum);
    assert (why && strstr (why, part) && !gOffChargeAllowed);
    offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
    assert (!writes);
  };
  refused ("updated", [] { super[5 * PN_BLOCK + 9] ^= 1; });
  refused ("super has", [] { super[PN_BLOCK] ^= 1; });
  refused ("super has", [] { put32 (super + PN_BLOCK + 40, 5000); });
  refused ("super has", [] { put32 (super + PN_BLOCK + 44, 1); });
  refused ("no partition super", [] { gMissing = "super"; });
  refused ("no partition charger", [] { gMissing = "charger"; });
  refused ("writes nothing", [] { gStoreMode = 1; });
  for (unsigned at : { 0U, 4U, 8U, 12U }) refused ("another form", [at] { put32 (charger + at, 5); });
  for (unsigned value : { 0U, 3U, 0x102U }) refused ("another form", [value] { put32 (charger + PN_BLOCK, value); });

  // The form changed since, a read-back that differs, a storage that stays busy, a panic: the power-off goes on.
  fresh ();
  assert (!offChargeAllow (sum));
  put32 (charger + 4, 3);
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  assert (!writes && linesContain ("will start macOS: not the form"));
  fresh ();
  assert (!offChargeAllow (sum));
  spoil = true;
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  assert (writes == 1 && linesContain ("read-back differs"));
  fresh ();
  assert (!offChargeAllow (sum));
  std::vector<UfsSlot> taken;
  for (UfsSlot slot; hostSlotTryTake (&slot);) taken.push_back (slot);
  const auto start = m.now;
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  assert (!writes && linesContain ("storage busy") && m.now - start < 300000);
  for (UfsSlot slot : taken) hostSlotGive (slot, true);
  gHostPanic = true;
  const auto panic = m.now;
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);
  gHostPanic = false;
  assert (!writes && m.now - panic < 1000);                              // and no waiting either
  {
    NvramLease lease ({ 54016, 2 }, NvramLease::Purpose::OffCharge);     // the header can never be written
    auto io = lease.io ();
    assert (lease && !io.write (io.context, 0, 1, bank) && !io.write (io.context, 0, 2, bank) && !writes);
  }
  hostShutdown (true);
  offChargeAtPowerOff (kIOMessageSystemWillPowerOff);                    // the storage is closed
  assert (!writes);
  gOffCharge = {};
  puts ("Charging while off: one byte at a power-off, nothing at a restart, nothing on any other form, storage or HyperOS");
}

int main ()
{
  offCharge ();
  reset ();
  snapshot (nullptr);
  for (unsigned i = 0; i < PN_SLOTS; ++i) {
    pn_prepare (media + i * PN_SLOT, bank, mapBytes, i + 1, 0);
    pn_seal (media + i * PN_SLOT);
  }
  pn_put64 (mapBytes + 96, 2);
  pn_put32 (mapBytes + 112, pn_crc32c (bank, PN_BANK));
  pn_put32 (mapBytes + 116, 32);
  unsigned writes = 0;
  bool corruptAtSeal = false;
  m.onBlockCommand = [&] (uint8_t lun, const uint8_t *cdb, uint8_t *data) {
    assert (!lun && gSlotsBusy == 1);
    if (cdb[0] == 0x35) return;
    const uint64_t rel = loadBe32 (cdb + 2) - aperture.first;
    const unsigned n = cdb[7] * 256 + cdb[8];
    assert (aperture.contains (rel, n) && m.lastPrds.size () == 1);
    auto *p = media + rel * PN_BLOCK;
    if (cdb[0] == 0x28) {
      memcpy (data, p, n * PN_BLOCK);
    } else {
      assert (cdb[0] == 0x2a && cdb[1] == 8);
      ++writes;
      memcpy (p, data, n * PN_BLOCK);
      if (corruptAtSeal && n == 1 && !memcmp (p + 120, "PNVRCMT1", 8))
        p[-2 * PN_BLOCK + 48] ^= 1;
    }
  };
  {
    NvramLease lease (aperture);
    assert (lease);
    auto io = lease.io ();
    assert (!io.write (io.context, 7, 2, bank) && !io.read (io.context, UINT32_MAX, 1, bank));
    assert (!io.write (io.context, 0, 0, bank) && !m.doorbells);
  }
  PianoNvramController c;
  assert (c.prepare (aperture, mapBytes));
  assert (c.select (1) == kIOReturnBadArgument && c.select (0) == 0 && c.eraseBank () == 0);
  assert (c.read (PN_BANK - 1, bank, 2) == kIOReturnBadArgument);
  assert (c.write (1, bank, PN_BANK) == kIOReturnBadArgument);
  assert (!c.write (0, bank, PN_BANK) && !timer.deadline);
  snapshot ("too-long-for-the-proxy");
  assert (c.write (0, bank, PN_BANK) == kIOReturnNoSpace && !timer.deadline);
  snapshot ("one", true);
  assert (c.write (0, bank, PN_BANK) == kIOReturnUnsupported);
  c.sync ();
  assert (timer.deadline >= uint64_t (PN_INTERVAL_SEC) * kSecondScale && !writes);
  gHostHeld = true;
  fire ();
  assert (!writes && timer.deadline);
  gHostHeld = false;
  fire ();
  snapshot ("one");
  assert (writes == 3 && m.syncs == 3 && pn_recover (media, mapBytes).sequence == 3);
  assert (!c.read (0, readback, PN_BANK) && !memcmp (bank, readback, PN_BANK));
  assert (c.receipts[PN_QUAL_PROPERTY].size () == 11 && c.receipts["PianoNvramBootQualification"].size () == 8);
  snapshot (nullptr);
  assert (c.write (0, bank, PN_BANK) == kIOReturnBusy);
  corruptAtSeal = true;
  fire ();
  assert (writes == 6 && pn_recover (media, mapBytes).sequence == 3);
  assert (c.numbers["PianoNvramStatus"] == kIOReturnIOError && c.receipts[PN_QUAL_PROPERTY].size () == 11);
  corruptAtSeal = false;
  fire ();
  assert (writes == 9 && pn_recover (media, mapBytes).sequence == 4);
  assert (c.receipts[PN_QUAL_PROPERTY].size () == 8 && !c.numbers["PianoNvramStatus"]);
  // A valid older slot can restore on a cold boot. A running worker must
  // never overwrite the published generation with a different snapshot.
  media[PN_SLOT + PN_BLOCK] ^= 1;
  snapshot ("two");
  assert (c.write (0, bank, PN_BANK) == kIOReturnBusy);
  fire ();
  assert (writes == 9 && !timer.deadline && c.numbers["PianoNvramCommittedSequence"] == 4);
  assert (c.numbers["PianoNvramStatus"] == kIOReturnIOError);
  snapshot (nullptr);
  assert (c.write (0, bank, PN_BANK) == kIOReturnNoSpace); // stale RAM equality cannot acknowledge media
  c.quiesce ();
  assert (c.write (0, bank, PN_BANK) == kIOReturnNotReady);
  c.free ();
  puts ("Path B: bounded UFS, FUA, suspend hold, final readback, retry, deletion and rollback passed");
}
