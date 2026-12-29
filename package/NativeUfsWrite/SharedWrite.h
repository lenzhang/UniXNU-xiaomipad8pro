// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: UniXNU-piano NativeUfsSharedBlock::doAsyncReadWrite (s97).
#pragma once

// Included after RootCommands.h. The caller checked the descriptor and shared
// window. Preserve its per-command snapshot boundary, shared LUN check and FUA.
static IOReturn ufsWriteShared (IOMemoryDescriptor *source, uint64_t lba, uint64_t blocks, IOStorageCompletion *completion,
                                bool esp = false)
{
  const size_t capacity = blocks <= kDataMax / 4096 ? blocks * 4096 : kDataMax;
  // As for NativeRamBlock stages, only this request owns the wired allocation.
  // Keep the original allocation path available if alignment costs too much.
  void *stage = IOMallocAligned (capacity, 4096);
  const bool aligned = stage != nullptr;
  if (!stage) stage = IOMallocData (capacity);
  if (!stage) return kIOReturnNoMemory;

  uint64_t done = 0;
  IOReturn status = kIOReturnSuccess;
  bool live = false;
  while (blocks) {
    const uint32_t n = blocks <= capacity / 4096 ? static_cast<uint32_t> (blocks) : capacity / 4096;
    const size_t bytes = n * 4096;
    // A wired client can still change or have a write-combined alias. Only
    // expose the private, normal-cache snapshot, never the client's pages.
    if (source->readBytes (done, stage, bytes) != bytes) { status = kIOReturnIOError; break; }

    // hostTransfer4k maps the entire chunk or copies it to the slot. It owns
    // cache ordering, retries and the wait. No refill until that wait succeeds.
    status = esp ? hostWrite4k (0, lba, n, stage, true, &live, false, true)
                 : hostWrite4k (0, lba, n, stage, true, &live, true);
    if (status != kIOReturnSuccess) break;
    done += bytes;
    lba += n;
    blocks -= n;
  }

  // A failed wait can leave the controller reading this stage even with the
  // doorbell clear. Quarantine it until reboot. No client memory is on loan.
  if (!live) {
    if (aligned) IOFreeAligned (stage, capacity);
    else IOFreeData (stage, capacity);
  }
  completion->action (completion->target, completion->parameter, status, done);
  return kIOReturnSuccess;
}
