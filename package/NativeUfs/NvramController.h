// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by NativeUfs after the root transport and store layout. The only
// path to WRITE(10) here is a leased slot scoped to the verified eight LBAs.

static_assert (unsigned (kDataMax) >= PN_SLOT, "NVRAM uses the transport's bounded bounce slot");
static_assert (PN_TAIL_GUARD == kLogReserveBlocks + kExportBlocks, "NVRAM must stay below the log and export");
// Charge the maximum number of rings even when link recovery has to replay a
// write. There are no additional SCSI busy retries on this aperture.
static_assert (PN_ATTEMPT_CHARGE >= kUfsRequeueMax + 1, "NVRAM wear must include link requeues");

namespace {

class NvramLease {
public:
  enum class Purpose { Nvram, Guard, OffCharge };   // OffCharge: a header to read and the one block to write (OffCharge.h)
  explicit NvramLease (StoreWindow window, Purpose purpose = Purpose::Nvram) : window (window), purpose (purpose)
  {
    held = window.blocks == (purpose == Purpose::Guard ? BOOT_GUARD_SLOTS : purpose == Purpose::OffCharge ? 2U : PN_BLOCKS) &&
           gStoreGeometryValid && gHost.ready && !gHost.poisoned && !hostShuttingDown () && hostSlotTryTake (&slot);
  }

  ~NvramLease () { if (held) hostSlotGive (slot, true); }
  explicit operator bool () const { return held; }

  PnIo io () { return {this, read, write, sync}; }

private:
  UfsSlot slot {};
  StoreWindow window;
  Purpose purpose;
  bool held = false;

  bool transfer (unsigned rel, unsigned count, void *dst, const void *src)
  {
    if (!held || !window.contains (rel, count) || !gHost.ready || hostShuttingDown () ||
        gHost.poisoned || (!src && !dst) || (src && purpose == Purpose::OffCharge && rel != 1)) return false;
    const uint64_t lba = window.first + rel;
    if (!ufsRangeFitsRead10 (lba, count) || count > unsigned (kDataMax) / PN_BLOCK) return false;
    if (src) {
      if (!hostClearUcd (slot)) return false;
      memcpy (slot.data, src, count * PN_BLOCK);
    }
    uint8_t cdb[10] = { uint8_t (src ? 0x2a : 0x28), uint8_t (src ? 0x08 : 0), 0, 0, 0, 0,
                        0, 0, uint8_t (count), 0 };
    putBe32 (cdb + 2, static_cast<uint32_t> (lba));
    uint32_t scsi;
    if (hostScsiDir (slot, 0, cdb, sizeof (cdb), src ? 1 : 2, count * PN_BLOCK, 1000000, &scsi) !=
        kIOReturnSuccess) return false;
    if (dst) memcpy (dst, slot.data, count * PN_BLOCK);
    return true;
  }

  static int read (void *ctx, unsigned rel, unsigned count, void *dst)
  {
    return static_cast<NvramLease *> (ctx)->transfer (rel, count, dst, nullptr);
  }
  static int write (void *ctx, unsigned rel, unsigned count, const void *src)
  {
    return static_cast<NvramLease *> (ctx)->transfer (rel, count, nullptr, src);
  }
  static int sync (void *ctx)
  {
    auto &lease = *static_cast<NvramLease *> (ctx);
    return lease.held && !hostShuttingDown () && hostSyncOn (lease.slot, 1000000, false) == kIOReturnSuccess;
  }
};

struct NvramBuffers {
  uint8_t region[PN_REGION], staged[PN_SLOT], check[PN_SLOT];
  uint8_t committed[PN_BANK], incoming[PN_BANK], pending[PN_BANK], work[PN_BANK];
};

} // namespace

class PianoNvramController final : public IONVRAMController {
  OSDeclareDefaultStructors (PianoNvramController)
public:
  bool prepare (StoreWindow window, const uint8_t *map);
  void quiesce ();
  void free () override;
  IOReturn select (uint32_t bank) override { return bank ? kIOReturnBadArgument : kIOReturnSuccess; }
  IOReturn eraseBank () override { return kIOReturnSuccess; } // full-bank write replaces RAM staging only
  IOReturn read (IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
  IOReturn write (IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
  // CHRP calls this void hook even after write() returns Busy. The worker
  // alone can acknowledge a checked disk write; no I/O runs in this hook.
  void sync () override {}

private:
  IOLock *mutex = nullptr;
  NvramBuffers *buffers = nullptr;
  thread_call_t call = nullptr;
  StoreWindow window {};
  PnRecovery state {0, 0, 0, -1, 0};
  uint8_t binding[PN_BIND] {};
  uint64_t excluded = 0, interval = 0, last = 0;
  unsigned attempts = 0, mutableBytes = 0;
  PnQueue queue {};
  bool stopped = false;

  PnRecovery recover (PnIo io);
  void report (IOReturn status, bool verified);
  void flush ();
  static void run (thread_call_param_t context, thread_call_param_t)
  {
    static_cast<PianoNvramController *> (context)->flush ();
  }
};
OSDefineMetaClassAndStructors (PianoNvramController, IONVRAMController)

PnRecovery PianoNvramController::recover (PnIo io)
{
  for (unsigned i = 0; i < PN_SLOTS; ++i) {
    auto *slot = buffers->region + i * PN_SLOT;
    if (!io.read (io.context, i * 4, 4, slot)) memset (slot, 0, PN_SLOT);
  }
  return pn_recover (buffers->region, binding);
}

bool PianoNvramController::prepare (StoreWindow extent, const uint8_t *map)
{
  window = extent;
  memcpy (binding, map, sizeof (binding));
  excluded = pn_get64 (map + 104);
  mutableBytes = pn_get32 (map + 116);
  if (mutableBytes > PN_BANK - 48) return false;
  mutex = IOLockAlloc ();
  buffers = static_cast<NvramBuffers *> (IOMallocData (sizeof (NvramBuffers)));
  call = thread_call_allocate_with_options (run, this, THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
  if (!mutex || !buffers || !call) return false;

  for (unsigned trySlot = 0; trySlot < 20; ++trySlot) {
    NvramLease lease (window);
    if (lease) {
      state = recover (lease.io ());
      break;
    }
    if (hostShuttingDown () || !gHost.ready || gHost.poisoned) return false;
    IOSleep (10);
  }
  pn64 ignored;
  pn32 used;
  if (!pn_budget_allows (&state, 0) || state.sequence != pn_get64 (map + 96) ||
      state.digest != pn_get32 (map + 112) ||
      !pn_project (buffers->region + state.active * PN_SLOT + PN_BLOCK, buffers->committed, &ignored, &used) || used > mutableBytes)
    return false;
  // RELEASE XNU removes the early proxy from /chosen after importing it.
  // Keep the qualification marker of the exact loader-selected slot for
  // diagnostics even after subsequent runtime transactions change it.
  uint8_t receipt[8 + PN_QUAL_MAX];
  unsigned length = pn_qualification (buffers->committed, state.sequence, receipt);
  if (length) setProperty ("PianoNvramBootQualification", receipt, length);
  clock_interval_to_absolutetime_interval (PN_INTERVAL_SEC, kSecondScale, &interval);
  last = mach_absolute_time ();
  report (kIOReturnSuccess, true);
  return true;
}

void PianoNvramController::report (IOReturn status, bool verified)
{
  if (verified) {
    uint8_t receipt[8 + PN_QUAL_MAX];
    unsigned length = pn_qualification (buffers->committed, state.sequence, receipt);
    if (length) setProperty (PN_QUAL_PROPERTY, receipt, length);
  }
  setProperty ("PianoNvramCommittedSequence", state.sequence, 64);
  setProperty ("PianoNvramLifetimeCharges", state.budget, 32);
  setProperty ("PianoNvramBootAttempts", attempts, 32);
  setProperty ("PianoNvramStatus", uint64_t (uint32_t (status)), 32);
}

IOReturn PianoNvramController::read (IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
  if (!buffer || offset > PN_BANK || length > PN_BANK - offset) return kIOReturnBadArgument;
  if (!shutdownContextSafe ()) {
    // CHRP examines the header even when read fails.
    memset (buffer, 0, length);
    return kIOReturnNotReady;
  }
  IOLockLock (mutex);
  memcpy (buffer, buffers->committed + offset, length);
  IOLockUnlock (mutex);
  return kIOReturnSuccess;
}

IOReturn PianoNvramController::write (IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
  if (!buffer || offset || length != PN_BANK) return kIOReturnBadArgument;
  if (!shutdownContextSafe ()) return kIOReturnNotReady;
  // CHRP holds its controller lock. This lock only guards bounded RAM
  // scoring/copies and scheduling. The worker never takes it across I/O.
  IOLockLock (mutex);
  IOReturn result = kIOReturnNotReady;
  pn64 rejected;
  pn32 used;
  if (!stopped && !hostShuttingDown ()) {
    if (!pn_project (buffer, buffers->incoming, &rejected, &used)) {
      result = kIOReturnBadArgument;
    } else if (used > mutableBytes) {
      result = kIOReturnNoSpace;
    } else {
      const int action = pn_submit (&queue, buffers->committed, buffers->incoming, buffers->pending,
                                    pn_budget_allows (&state, attempts));
      if (action == PN_QUEUED) thread_call_enter_delayed (call, last + interval);
      result = action == PN_LIMITED ? kIOReturnNoSpace : rejected != excluded ? kIOReturnUnsupported :
               action == PN_UNCHANGED ? kIOReturnSuccess : kIOReturnBusy;
    }
  }
  IOLockUnlock (mutex);
  return result;
}

void PianoNvramController::flush ()
{
  IOLockLock (mutex);
  if (stopped || !queue.pending || !pn_budget_allows (&state, attempts) || hostShuttingDown ()) {
    IOLockUnlock (mutex);
    return;
  }
  const uint64_t now = mach_absolute_time ();
  if (!pn_start_due (now, last, interval)) {
    thread_call_enter_delayed (call, last + interval);
    IOLockUnlock (mutex);
    return;
  }
  queue.busy = 1;
  memcpy (buffers->work, buffers->pending, PN_BANK);
  PnRecovery next = state;
  const PnRecovery prior = state;
  IOLockUnlock (mutex);

  IOReturn status = kIOReturnBusy;
  bool started = false, verified = false;
  {
    // A sleep holds the slot queue and drains all leased slots before cache
    // sync/Hibern8. Shutdown closes admission and interrupts the transaction
    // between commands, leaving the previous committed slot untouched.
    NvramLease lease (window);
    if (lease) {
      PnIo io = lease.io ();
      next = recover (io);
      // An unreadable or regressed medium must not turn an older fallback
      // into our acknowledged sequence, or let us reuse a published number.
      if (next.sequence < prior.sequence ||
          (next.sequence == prior.sequence && next.digest != prior.digest)) {
        next = prior;
        next.safeBudget = 0;
      }
      if (next.budget < prior.budget) next.budget = prior.budget;
      status = kIOReturnIOError;
      if (pn_budget_allows (&next, 0)) {
        pn64 ignored;
        pn32 used;
        const uint8_t *bank = buffers->region + next.active * PN_SLOT + PN_BLOCK;
        if (pn_project (bank, buffers->staged, &ignored, &used) &&
            !memcmp (buffers->staged, buffers->work, PN_BANK)) {
          // A previous write can land even if its final barrier/read failed.
          verified = io.sync (io.context);
        } else {
          started = true;
          verified = pn_commit (io, &next, buffers->work, binding, buffers->staged, buffers->check);
          if (verified) {
            next.sequence++;
            next.budget += PN_ATTEMPT_CHARGE;
            next.active = 1 - next.active;
            next.digest = pn_crc32c (buffers->work, PN_BANK);
          }
        }
      }
      if (verified) status = kIOReturnSuccess;
    } else if (!gHost.ready || gHost.poisoned || !gStoreGeometryValid) {
      next.safeBudget = 0;
      status = kIOReturnNotReady;
    }
  }

  IOLockLock (mutex);
  if (started) ++attempts;
  if (status != kIOReturnBusy) last = mach_absolute_time ();
  // When I/O failed after writing the reservation, keep its in-memory charge
  // until recovery obtains the disk's counter. A bad or foreign trailer
  // subsequently closes write admission, leaving the prior commit readable.
  if (started && !verified) next.budget += PN_ATTEMPT_CHARGE;
  if (!verified && !next.safeBudget) queue.uncertain = 1;
  state = next;
  pn_complete (&queue, buffers->committed, buffers->pending, buffers->work, started, verified);
  if (!stopped && queue.pending && pn_budget_allows (&state, attempts) && !hostShuttingDown ()) {
    uint64_t deadline = last + interval;
    if (status == kIOReturnBusy) clock_interval_to_deadline (1000, kMillisecondScale, &deadline);
    thread_call_enter_delayed (call, deadline);
  }
  IOLockUnlock (mutex);
  report (status, verified);
}

void PianoNvramController::quiesce ()
{
  IOLockLock (mutex);
  stopped = true;
  IOLockUnlock (mutex);
  thread_call_cancel_wait (call);
}

void PianoNvramController::free ()
{
  if (call) thread_call_free (call);
  if (buffers) IOFreeData (buffers, sizeof (NvramBuffers));
  if (mutex) IOLockFree (mutex);
  IONVRAMController::free ();
}

static IOLock *gNvramLifecycle;
static PianoNvramController *gNvramController;

static int nvramReadDisk (void *, pn64 lba, unsigned blocks, void *out)
{
  return native_ufs_part_read (0, lba, blocks, out);
}

extern "C" void native_ufs_nvram_attach ()
{
  // The caller has resumed the actual read-write Data store and dropped its
  // gate. Never infer that simply opening the Data address window succeeded.
  if (!gNvramLifecycle || storeMode () != 2) return;
  IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
  if (!chosen) return;
  OSObject *prop = chosen->copyProperty (PN_MAP_PROPERTY);
  chosen->release ();
  auto *map = OSDynamicCast (OSData, prop);
  if (!map || map->getLength () != PN_HANDOFF) {
    if (prop) prop->release ();
    return;
  }
  uint8_t handoff[PN_HANDOFF];
  memcpy (handoff, map->getBytesNoCopy (), sizeof (handoff));
  prop->release ();
  if (!pn_bind_valid (handoff) || !pn_get64 (handoff + 96) || pn_get64 (handoff + 72) != gStoreRegionFirst ||
      pn_window_blocks (pn_get64 (handoff + 80)) != gStoreRegionBlocks) return;

  auto *options = IORegistryEntry::fromPath ("/options", gIODTPlane);
  const bool routed = options && options->metaCast ("IODTNVRAM");
  if (options) options->release ();
  if (!routed) return;

  IOLockLock (gNvramLifecycle);
  if (!gNvramController && gStoreGeometryValid && gHost.ready && !hostShuttingDown ()) {
    auto *scratch = static_cast<uint8_t *> (IOMallocData (PN_BLOCK));
    PnExtent extent;
    const bool valid = scratch &&
                       pn_find_extent (nvramReadDisk, nullptr, handoff, nullptr,
                                       gStoreGeometry.alternateLba, scratch, &extent) &&
                       pn_reserve (handoff, &extent) == reserveBlocks () &&
                       !strcmp (gStorePartition, extent.role == 1 ? "linux_data" : "macos_data") &&
                       (gPoolOnly || gStoreGeometry.first != extent.first);
    if (scratch) IOFreeData (scratch, PN_BLOCK);
    if (valid) {
      auto *controller = new PianoNvramController;
      auto *resources = IOService::getResourceService ();
      if (controller && resources && controller->init () && controller->prepare ({extent.nvram, PN_BLOCKS}, handoff) &&
          controller->attach (resources)) {
        if (controller->start (resources)) {
          gNvramController = controller;
          // CHRP holds a boot-lifetime raw pointer after registerService().
          controller->registerService ();
          IOLog ("NativeUfs: Path B NVRAM controller registered\n");
        } else {
          controller->detach (resources);
        }
      }
      if (controller && !gNvramController) controller->release ();
    }
  }
  IOLockUnlock (gNvramLifecycle);
}
