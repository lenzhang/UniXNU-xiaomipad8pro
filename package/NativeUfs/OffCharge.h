// SPDX-License-Identifier: BSD-2-Clause-Patent
// Charging while the tablet is switched off (W-516; docs/drivers/off-charging.md).
//
// Xiaomi's bootloader starts HyperOS's own charging mode, the battery picture on a dark tablet, only when a charger started the tablet AND
// the partition "charger" says 1 at offset 0x1000. It writes 2 there at every start. HyperOS leaves the 1 when it is switched off; macOS
// did not, so a charger started macOS. This writes the same word, at a power-off and never at a restart.
//
// Only where root allowed it for this start, with the checksum the installer took of slot B's table in "super" while slot A held a whole
// HyperOS: an update of HyperOS rewrites that table first, and a slot A that no longer starts would end in fastboot.
// The place and the values: read in the bootloader (3.0.303) and in Project-SunUEFI's notes on the stock modules (slwyts); no code of theirs.
// Included by NativeUfs.cpp after NvramController.h.

namespace {

constexpr uint32_t kOffChargeMagic = 0x20240725, kOffChargeOn = 1, kOffChargeTaken = 2, kSuperMagic = 0x616C4467;
StoreWindow gOffCharge {};           // the header's block and the word's; no blocks: not allowed
uint32_t gOffChargeAllowed = 0;      // the checksum it was allowed with

// Exactly what the bootloader left at this start (or our own 1): another version's form is left alone.
bool offChargeKnown (const uint8_t *header, const uint8_t *word)
{
  return le32 (header) == kOffChargeMagic && le32 (header + 4) == 2 && le32 (header + 8) <= 1 && le32 (header + 12) == 1 &&
         (le32 (word) == kOffChargeTaken || le32 (word) == kOffChargeOn);
}

constexpr const char *kOffChargeBusy = "storage busy";

// nullptr: the partition says 1. Otherwise why not; the block is then as it was, or its write failed.
const char *offChargeWrite (StoreWindow window, uint8_t *pages)
{
  uint8_t *check = pages, *word = pages + PN_BLOCK;
  NvramLease lease (window, NvramLease::Purpose::OffCharge);
  if (!lease) return kOffChargeBusy;
  const PnIo io = lease.io ();
  if (!io.read (io.context, 0, 2, pages)) return "read failed";
  if (!offChargeKnown (pages, word)) return "not the form this knows";
  if (le32 (word) == kOffChargeOn) return nullptr;
  word[0] = kOffChargeOn;            // little-endian, 2 before
  if (!io.write (io.context, 1, 1, word)) return "write failed";
  if (!io.read (io.context, 1, 1, check) || memcmp (check, word, PN_BLOCK)) return "read-back differs";
  return nullptr;
}

} // namespace

// The system goes down; the storage is still open. Only a power-off counts, never a restart, and it goes on whatever happens here.
static void offChargeAtPowerOff (uint32_t message)
{
  if (message != kIOMessageSystemWillPowerOff || !gOffCharge.blocks || !shutdownContextSafe ()) return;
  auto *pages = static_cast<uint8_t *> (IOMallocData (2 * PN_BLOCK));
  if (!pages) return;
  const char *why = kOffChargeBusy;
  for (unsigned i = 0; i < 40 && why == kOffChargeBusy; ++i) {
    if (i) IOSleep (5);
    why = offChargeWrite (gOffCharge, pages);
  }
  IOFreeData (pages, 2 * PN_BLOCK);
  hostPowerLog ("power-off: a charger %s%s", why ? "will start macOS: " : "will show HyperOS's charging picture", why ?: "");
}

// Root's word for this start: the installer's checksum, or 0 for no. nullptr: as asked.
static const char *offChargeAllow (uint32_t slotB)
{
  static constexpr uint8_t kSuper[16] = { 0xe1, 0x2d, 0xa1, 0x89, 0x41, 0x5e, 0xb3, 0x4c, 0x8b, 0x4c, 0xb1, 0x44, 0x1e, 0xb5, 0xda, 0x38 };
  static constexpr uint8_t kCharger[16] = { 0x00, 0xb2, 0xfd, 0xde, 0xcb, 0xd1, 0xf2, 0xac, 0x2c, 0xe0, 0xa1, 0x12, 0x42, 0x3b, 0x87, 0xd3 };
  gOffCharge = {};
  gOffChargeAllowed = 0;
  if (!slotB) return nullptr;
  if (!StoreWindow::canWrite (storeMode ())) return "this start writes nothing";
  uint32_t lun;
  uint64_t super, charger, blocks;
  if (!findTypedPartition ("super", kSuper, &lun, &super, &blocks) || lun || blocks < 1024) return "no partition super";
  if (!findTypedPartition ("charger", kCharger, &lun, &charger, &blocks) || lun || blocks < 2) return "no partition charger";
  auto *page = static_cast<uint8_t *> (IOMallocData (2 * PN_BLOCK));
  if (!page) return "no memory";
  const char *why = nullptr;
  uint32_t bytes = 0;
  // liblp: the geometry at 4096, one table for each slot from 12288.
  if (hostRead4k (0, super + 1, 1, page) != kIOReturnSuccess || le32 (page) != kSuperMagic || le32 (page + 44) < 2 ||
      !(bytes = le32 (page + 40)) || bytes % PN_BLOCK || bytes > 1U << 20) why = "super has another form";
  else if (hostRead4k (0, super + 3 + bytes / PN_BLOCK, 1, page) != kIOReturnSuccess) why = "read failed";
  else if (((rootCrc32 (page, PN_BLOCK) & 0x7fffffff) ?: 1) != slotB) why = "HyperOS was updated since the installer looked";
  else if (hostRead4k (0, charger, 2, page) != kIOReturnSuccess) why = "read failed";
  else if (!offChargeKnown (page, page + PN_BLOCK)) why = "the partition charger has another form";
  IOFreeData (page, 2 * PN_BLOCK);
  if (why) return why;
  gOffChargeAllowed = slotB;
  gOffCharge = { charger, 2 };
  return nullptr;
}
