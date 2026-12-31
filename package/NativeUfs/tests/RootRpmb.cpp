// SPDX-License-Identifier: BSD-2-Clause-Patent
// RootRpmb.h: only the two read requests ever reach the unit, a refusal never harms the root disk, a slot is always given back.
#include "UfsModel.h"
#include "../RootRpmb.h"

struct Unit {
  std::vector<std::array<uint8_t, 512>> requests;
  std::vector<std::string> commands;
  uint8_t outStatus = 0, inStatus = 0;
};
static Unit u;

static uint32_t cdbBytes (const uint8_t *cdb) { return loadBe32 (cdb + 6); }

static void start ()
{
  reset ();
  u = {};
  gRuntimeQueryEnabled = true;
  gRpmbBusy = false;
  gRpmbRefused = gRpmbReads = 0;
  m.descriptors[0] = std::vector<uint8_t> (89);
  m.descriptors[0][0] = 89; m.descriptors[0][1] = 0; m.descriptors[0][16] = 0x04;         // UFS 4.0
  m.descriptors[7] = std::vector<uint8_t> (87);
  m.descriptors[7][0] = 87; m.descriptors[7][1] = 7; m.descriptors[7][23] = 0x40;
  m.descriptors[2] = std::vector<uint8_t> (45);
  m.descriptors[2][0] = 45; m.descriptors[2][1] = 2; m.descriptors[2][18] = 0x02; m.descriptors[2][19] = 0x80;
  m.onRpmb = [] (const uint8_t *cdb, uint8_t *data) -> uint8_t {
    if (cdb[0] == 0) { u.commands.push_back ("ready"); return 0; }
    assert (cdb[1] == 0xec && cdb[2] == 0 && cdb[3] == 1);
    if (cdb[0] == 0xb5) {
      assert (cdbBytes (cdb) == 512);
      std::array<uint8_t, 512> frame;
      memcpy (frame.data (), data, 512);
      u.requests.push_back (frame);
      u.commands.push_back ("out");
      return u.outStatus;
    }
    assert (cdb[0] == 0xa2 && !u.requests.empty ());
    u.commands.push_back ("in");
    for (uint32_t i = 0; i < cdbBytes (cdb); ++i) data[i] = uint8_t (i * 7 + i / 512);
    return u.inStatus;
  };
}

static std::array<uint8_t, 512> frame (uint16_t type)
{
  std::array<uint8_t, 512> f;
  for (unsigned i = 0; i < 512; ++i) f[i] = uint8_t (i ^ 0x5a);
  f[510] = uint8_t (type >> 8);
  f[511] = uint8_t (type);
  return f;
}

static void everyOtherRequestIsRefused ()
{
  start ();
  uint8_t answer[512];
  memset (answer, 0x33, sizeof answer);
  for (unsigned type = 0; type < 0x10000; ++type) {
    if (type == 2 || type == 4) continue;
    const auto f = frame (uint16_t (type));
    assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnBadArgument);
  }
  assert (gRpmbRefused == 65534 && !m.doorbells && !m.writes && !gSlotTaken && !gRpmbBusy && answer[0] == 0x33);
  puts ("PASS: all 65534 request types that are not a read are refused before the controller is touched");
}

static void readsPass ()
{
  start ();
  std::vector<uint8_t> answer (64 * 512 + 1, 0x33);
  const auto counter = frame (2), data = frame (4);
  assert (hostRpmbRead (counter.data (), answer.data (), 1) == kIOReturnSuccess);
  assert (u.requests.size () == 1 && u.requests[0] == counter && answer[1] == 7 && answer[512] == 0x33);
  assert (hostRpmbRead (data.data (), answer.data (), 64) == kIOReturnSuccess);
  assert (u.requests.size () == 2 && u.requests[1] == data && answer[63 * 512] == uint8_t (63 * 512 * 7 + 63) && answer[64 * 512] == 0x33);
  assert ((u.commands == std::vector<std::string> { "ready", "out", "in", "ready", "out", "in" }));
  assert (gRpmbReads == 2 && !gRpmbRefused && !gSlotTaken && !gRpmbBusy && !gHost.poisoned);
  puts ("PASS: a counter read and a 64-frame data read send the caller's frame unchanged and return only the frames asked for");
}

static void badArgumentsAndUnavailable ()
{
  start ();
  uint8_t answer[512];
  const auto f = frame (4);
  uint32_t size = 9, frames = 9;
  assert (hostRpmbRead (nullptr, answer, 1) == kIOReturnBadArgument && hostRpmbRead (f.data (), nullptr, 1) == kIOReturnBadArgument);
  assert (hostRpmbRead (f.data (), answer, 0) == kIOReturnBadArgument && hostRpmbRead (f.data (), answer, 65) == kIOReturnBadArgument);
  gRuntimeQueryEnabled = false;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady && hostRpmbInfo (&size, &frames) == kIOReturnNotReady);
  assert (!size && !frames);
  gRuntimeQueryEnabled = true;
  gHost.poisoned = true;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady);
  gHost.poisoned = false;
  gHostPanic = true;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady && !gPanicSlotBusy);
  gHostPanic = false;
  gRpmbBusy = true;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnBusy);
  gRpmbBusy = false;
  assert (!m.doorbells && !gSlotTaken);
  puts ("PASS: ufs-rpmb=0, a stopped or panicking host, a second caller and bad arguments start no command");
}

static void sizeFromTheDescriptors ()
{
  start ();
  m.rpmbAttention = 1;
  uint32_t size = 0, frames = 0;
  assert (hostRpmbInfo (&size, &frames) == kIOReturnSuccess && size == 0x80 * 256 && frames == 0x40);
  assert (!m.rpmbAttention && (u.commands == std::vector<std::string> { "ready" }));     // the first TEST UNIT READY took the attention
  m.descriptors[0][16] = 0x02; m.descriptors[0][17] = 0x20;
  m.descriptors[2][17] = 0x02; m.descriptors[2][18] = 0x80;                              // before UFS 3.0: 256-byte blocks, big endian
  assert (hostRpmbInfo (&size, &frames) == kIOReturnSuccess && size == 0x0280 / 2);
  m.descriptors[2][17] = m.descriptors[2][18] = 0;
  assert (hostRpmbInfo (&size, &frames) == kIOReturnError && !size && !frames);
  m.descriptors[7][23] = 0;
  m.descriptors[2][19] = 1;
  assert (hostRpmbInfo (&size, &frames) == kIOReturnError);
  m.queryRefused = 1U << 7;
  assert (hostRpmbInfo (&size, &frames) == kIOReturnError);
  assert (!gHost.poisoned && !gSlotTaken && !gRpmbBusy);
  puts ("PASS: the size and the frames per command follow the device's specification version; a device without them is an error");
}

static void aRefusalLeavesTheDiskAlone ()
{
  start ();
  uint8_t answer[512];
  memset (answer, 0x33, sizeof answer);
  const auto f = frame (4);
  m.rpmbAttention = 5;                                                                   // more than is retried
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady && u.requests.empty () && m.rpmbAttention == 2);
  m.rpmbAttention = 0;
  u.outStatus = 2;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady && u.commands.back () == "out");
  u.outStatus = 0;
  u.inStatus = 2;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnNotReady && u.commands.back () == "in");
  u.inStatus = 0;
  for (Fault fault : { Fault::Tag, Fault::Lun, Fault::Type, Fault::Residual, Fault::Underflow, Fault::Oversize, Fault::SenseLength }) {
    m.fault = fault;
    assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnIOError);
    m.fault = Fault::None;
    assert (!gHost.poisoned && !gSlotTaken && !gRpmbBusy);
  }
  assert (answer[0] == 0x33 && !gRpmbReads);
  uint8_t block[4096];
  assert (hostRead4k (0, 7, 1, block) == kIOReturnSuccess);
  puts ("PASS: attention, a check condition and seven malformed answers fail the caller only; the next disk read works");
}

static void aLostCommandFollowsTheHostsRule ()
{
  start ();
  uint8_t answer[512];
  const auto f = frame (4);
  m.fault = Fault::StuckWithReply;
  assert (hostRpmbRead (f.data (), answer, 1) == kIOReturnTimeout);
  assert (gHost.poisoned && !gSlotTaken && !gRpmbBusy);
  puts ("PASS: a command that never completes takes the same path as a disk command's");
}

int main ()
{
  everyOtherRequestIsRefused ();
  readsPass ();
  badArgumentsAndUnavailable ();
  sizeFromTheDescriptors ();
  aRefusalLeavesTheDiskAlone ();
  aLostCommandFollowsTheHostsRule ();
}
