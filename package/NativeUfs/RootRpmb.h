// SPDX-License-Identifier: BSD-2-Clause
//
// Copyright (c) 2026 blu-sharky
// Copyright (c) 2026 UniXNU contributors
//
// The RPMB well-known logical unit (0xC4), READ ONLY (W-434). A trusted application that opens a session keeps its state in RPMB and
// asks the normal world to carry its 512-byte frames; PianoKeyboard's keyboard authentication is the only caller.
// After ShengUfs d9cdb02c RootCommands.h hostRpmbInfo / hostRpmbTransfer (../NativeUfs/UPSTREAM). UniXNU-piano: no write path at all. One
// call sends one request frame and collects its answer, and the request must be one of the two that change nothing:
// READ WRITE COUNTER (0x0002) or AUTHENTICATED DATA READ (0x0004), checked here on the copy that is sent, whoever asks. A key or a data
// write (0x0001, 0x0003), a configuration write and a secure write protect request are refused before a slot is taken.
//
// A refusal by the logical unit fails the caller only: its status, sense and residual are read without hostProtocolError, which would
// quarantine the root disk. A command that never completes is another matter: the controller may still own its buffer, so it takes the
// same path as any other command (RootRecover.h's link recovery when armed, else the quarantine).
#pragma once

static constexpr uint8_t kRpmbLun = 0xc4;
static constexpr uint32_t kRpmbTimeoutUs = 5000000;
static constexpr uint32_t kRpmbFrame = 512;
static constexpr uint32_t kRpmbMaxFrames = 64;
static_assert (kRpmbMaxFrames * kRpmbFrame <= unsigned (kDataMax), "an RPMB answer fits the slot's data area");
static bool gRpmbBusy = false;             // one request and its answer at a time: the unit has one result register
static uint32_t gRpmbRefused = 0;          // requests that were not a read
static uint32_t gRpmbReads = 0;

static uint16_t rpmbRequestType (const uint8_t *frame) { return static_cast<uint16_t> ((uint16_t (frame[510]) << 8) | frame[511]); }
static bool rpmbIsRead (const uint8_t *frame)
{
  const uint16_t type = rpmbRequestType (frame);
  return type == 0x0002 || type == 0x0004;
}

// The answer to a completed command. *sense is the sense key, 0 without one.
static IOReturn rpmbAnswer (const UfsSlot &slot, uint32_t *scsi, uint8_t *key)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  *scsi = 0xffff;
  *key = 0;
  const unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[0] != 0x21 || rsp[3] != static_cast<uint8_t> (slot.entry) || rsp[2] != kRpmbLun || rsp[8] || length > 512 - 32) return kIOReturnIOError;
  *scsi = (uint32_t (rsp[6]) << 8) | rsp[7];
  if (length) {
    const unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return kIOReturnIOError;
    const uint8_t *sense = rsp + 34, format = senseLength ? sense[0] & 0x7f : 0;
    if (senseLength >= 14 && (format == 0x70 || format == 0x71)) *key = sense[2] & 15;
    else if (senseLength >= 4 && (format == 0x72 || format == 0x73)) *key = sense[1] & 15;
  }
  if (*scsi) return kIOReturnNotReady;
  return (rsp[1] & 0x60) || loadBe32 (rsp + 12) ? kIOReturnIOError : kIOReturnSuccess;
}

static IOReturn rpmbScsi (const UfsSlot &slot, const uint8_t *cdb, unsigned cdbLength, unsigned direction, uint32_t bytes, uint8_t *key)
{
  IOReturn status;
  uint32_t scsi = 0xffff;
  for (unsigned attempt = 0;; ++attempt) {
    uint64_t deadline = 0;
    uint32_t ocs = 0xf;
    *key = 0;
    status = hostScsiIssue (slot, kRpmbLun, cdb, cdbLength, direction, bytes, kRpmbTimeoutUs, &deadline, &scsi);
    if (status == kIOReturnSuccess) status = hostAwait (slot, bytes, deadline, &ocs);
    if (status == kIOReturnSuccess) status = rpmbAnswer (slot, &scsi, key);
    if (!hostRetryable (status, scsi, attempt)) return status;
  }
}

// The first command to a logical unit after a reset is answered with UNIT ATTENTION; it is cleared here, not on a caller's request.
static IOReturn rpmbReady (const UfsSlot &slot)
{
  const uint8_t testUnitReady[6] = {};
  IOReturn status = kIOReturnNotReady;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    uint8_t key = 0;
    status = rpmbScsi (slot, testUnitReady, 6, 0, 0, &key);
    if (status == kIOReturnSuccess || key != 6) break;
  }
  return status;
}

static IOReturn rpmbBegin (UfsSlot *slot, bool *pooled)
{
  if (!gRuntimeQueryEnabled || !gHost.ready || gHost.poisoned || gHostPanic) return kIOReturnNotReady;
  if (__atomic_exchange_n (&gRpmbBusy, true, __ATOMIC_ACQUIRE)) return kIOReturnBusy;
  *slot = hostSlotTake (pooled);
  if (slot->bit) return kIOReturnSuccess;
  __atomic_store_n (&gRpmbBusy, false, __ATOMIC_RELEASE);
  return kIOReturnNotReady;
}

static void rpmbEnd (const UfsSlot &slot, bool pooled)
{
  hostSlotGive (slot, pooled);
  __atomic_store_n (&gRpmbBusy, false, __ATOMIC_RELEASE);
}

// The size of the RPMB in 512-byte sectors and the frames one command may carry, from the device's own descriptors.
static IOReturn hostRpmbInfo (uint32_t *sectors512, uint32_t *framesPerCommand)
{
  if (!sectors512 || !framesPerCommand) return kIOReturnBadArgument;
  *sectors512 = *framesPerCommand = 0;
  UfsSlot slot;
  bool pooled = false;
  IOReturn status = rpmbBegin (&slot, &pooled);
  if (status != kIOReturnSuccess) return status;
  uint8_t desc[64];
  unsigned length = 0;
  uint32_t spec = 0, frames = 0;
  uint64_t sectors = 0;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  status = hostQueryDescriptorOn (slot, tag, 0x00, 0, desc, sizeof desc, &length, true);                 // device: wSpecVersion
  if (status == kIOReturnSuccess && length < 18) status = kIOReturnError;
  if (status == kIOReturnSuccess) {
    spec = (uint32_t (desc[16]) << 8) | desc[17];
    status = hostQueryDescriptorOn (slot, tag, 0x07, 0, desc, sizeof desc, &length, true);               // geometry: bRPMB_ReadWriteSize
    if (status == kIOReturnSuccess && length < 24) status = kIOReturnError;
  }
  if (status == kIOReturnSuccess) {
    frames = desc[23];
    status = hostQueryDescriptorOn (slot, tag, 0x02, kRpmbLun, desc, sizeof desc, &length, true);        // the RPMB unit descriptor
    if (status == kIOReturnSuccess && length < 20) status = kIOReturnError;
  }
  if (status == kIOReturnSuccess) {
    // qLogicalBlockCount in 256-byte blocks before UFS 3.0; from 3.0 on bRPMBRegion0Size in 128 KiB units.
    sectors = spec < 0x300 ? ((uint64_t (loadBe32 (desc + 11)) << 32) | loadBe32 (desc + 15)) / 2 : uint64_t (desc[19]) * 256;
    if (!frames || !sectors || sectors > 0xffffffffULL) status = kIOReturnError;
  }
  if (status == kIOReturnSuccess) status = rpmbReady (slot);
  rpmbEnd (slot, pooled);
  if (status != kIOReturnSuccess) return status;
  *sectors512 = static_cast<uint32_t> (sectors);
  *framesPerCommand = frames;
  return kIOReturnSuccess;
}

// Sends one read request and collects its answer of `frames` frames. The answer is the unit's own and is not judged here: its result
// code and MAC are for the application that asked.
static IOReturn hostRpmbRead (const uint8_t *request, void *answer, uint32_t frames)
{
  if (!request || !answer || !frames || frames > kRpmbMaxFrames) return kIOReturnBadArgument;
  uint8_t sent[kRpmbFrame];
  memcpy (sent, request, sizeof sent);
  if (!rpmbIsRead (sent)) {
    __atomic_fetch_add (&gRpmbRefused, 1, __ATOMIC_RELAXED);
    return kIOReturnBadArgument;
  }
  UfsSlot slot;
  bool pooled = false;
  IOReturn status = rpmbBegin (&slot, &pooled);
  if (status != kIOReturnSuccess) return status;
  const auto command = [&slot] (uint8_t opcode, unsigned direction, uint32_t bytes) {
    // SECURITY PROTOCOL OUT / IN: protocol 0xEC (JEDEC UFS), RPMB region 0
    const uint8_t cdb[12] = { opcode, 0xec, 0x00, 0x01, 0, 0, uint8_t (bytes >> 24), uint8_t (bytes >> 16), uint8_t (bytes >> 8),
                              uint8_t (bytes), 0, 0 };
    uint8_t key = 0;
    return rpmbScsi (slot, cdb, sizeof cdb, direction, bytes, &key);
  };
  status = rpmbReady (slot);
  if (status == kIOReturnSuccess) {
    memcpy (slot.data, sent, sizeof sent);
    status = command (0xb5, 1, kRpmbFrame);
  }
  if (status == kIOReturnSuccess) status = command (0xa2, 2, frames * kRpmbFrame);
  if (status == kIOReturnSuccess) {
    memcpy (answer, slot.data, frames * kRpmbFrame);
    __atomic_fetch_add (&gRpmbReads, 1, __ATOMIC_RELAXED);
  }
  rpmbEnd (slot, pooled);
  return status;
}
