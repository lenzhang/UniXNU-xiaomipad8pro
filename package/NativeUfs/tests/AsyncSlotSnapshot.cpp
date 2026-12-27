// SPDX-License-Identifier: BSD-2-Clause-Patent
// STORAGE-002 regression: the NativeUfs command slot and its per-slot workspace are never read after hostSlotGive returns the
// slot to the pool. Every store path gives the slot as its last slot-owning act (hostStoreEnd awaits/retries before the give;
// native_ufs_store_end only reads the caller's UfsStoreOp handle afterwards), and the store callback fields live in the
// caller's handle rather than in a shared gStoreAsync[slot]. Static source guards matching the production path.
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

namespace {
std::string source (const std::string &relative)
{
  std::string dir (__FILE__);
  const size_t slash = dir.find_last_of ('/');
  assert (slash != std::string::npos);
  const std::string path = dir.substr (0, slash) + "/../" + relative;
  std::ifstream input (path);
  assert (input);
  return std::string (std::istreambuf_iterator<char> (input), {});
}
std::string functionBody (const std::string &text, const std::string &signature)
{
  const size_t start = text.find (signature);
  assert (start != std::string::npos);
  const size_t end = text.find ("\n}\n", start);
  assert (end != std::string::npos);
  return text.substr (start, end - start);
}
std::string afterLast (const std::string &body, const std::string &needle)
{
  const size_t at = body.rfind (needle);
  assert (at != std::string::npos);
  return body.substr (at + needle.size ());
}
void noSlotRead (const std::string &tail)
{
  assert (tail.find ("slot.") == std::string::npos);
  assert (tail.find ("op.slot") == std::string::npos);
  assert (tail.find ("gSlotPrds") == std::string::npos);
  assert (tail.find ("gSlotEpoch") == std::string::npos);
  assert (tail.find ("gSlotTimeoutUs") == std::string::npos);
}
}  // namespace

int main ()
{
  const std::string commands = source ("RootCommands.h");
  const std::string driver = source ("NativeUfs.cpp");

  // Every slot give in the synchronous store path returns the slot last (nothing indexed by slot or op.slot is read after it).
  const std::string begin = functionBody (commands, "static IOReturn hostStoreBegin (");
  noSlotRead (afterLast (begin, "hostSlotGive (op.slot, true);"));
  assert (afterLast (begin, "hostSlotGive (op.slot, true);").find ("return") != std::string::npos);

  const std::string end = functionBody (commands, "static IOReturn hostStoreEnd (");
  assert (end.find ("hostScsiAwait (op.slot") != std::string::npos);
  assert (end.find ("gSlotPrds[op.slot.index]") != std::string::npos);
  assert (end.find ("hostSlotGive (op.slot, true);") > end.find ("gSlotPrds[op.slot.index]"));
  noSlotRead (afterLast (end, "hostSlotGive (op.slot, true);"));
  assert (afterLast (end, "hostSlotGive (op.slot, true);").find ("return status;") != std::string::npos);

  const std::string beginPages = functionBody (commands, "static IOReturn hostStoreBeginPages (");
  noSlotRead (afterLast (beginPages, "hostSlotGive (op.slot, true);"));

  const std::string readPrd = functionBody (commands, "static IOReturn hostReadPrd (");
  noSlotRead (afterLast (readPrd, "hostSlotGive (slot, pooled);"));
  assert (afterLast (readPrd, "hostSlotGive (slot, pooled);").find ("return status;") != std::string::npos);

  const std::string transfer = functionBody (commands, "static IOReturn hostTransfer4k (");
  noSlotRead (afterLast (transfer, "hostSlotGive (slot, pooled);"));
  assert (afterLast (transfer, "hostSlotGive (slot, pooled);").find ("return kIOReturnSuccess;") != std::string::npos);

  const std::string query = functionBody (commands, "static IOReturn hostQueryReadDesc (");
  noSlotRead (afterLast (query, "hostSlotGive (slot, true);"));

  const std::string sync = functionBody (commands, "static IOReturn hostSyncCache (");
  noSlotRead (afterLast (sync, "hostSlotGive (slot, pooled);"));
  assert (afterLast (sync, "hostSlotGive (slot, pooled);").find ("return status;") != std::string::npos);

  // The two-phase exported store handle is the caller's UfsStoreOp; only non-slot fields are read once hostStoreEnd gave the slot.
  for (const char *signature : {"extern \"C\" int native_ufs_store_begin (", "extern \"C\" int native_ufs_store_begin_pages (",
                                "extern \"C\" int native_ufs_store_end ("}) {
    const std::string body = functionBody (driver, signature);
    const size_t host = body.find ("hostStoreBegin");
    const size_t storeEnd = body.find ("hostStoreEnd");
    const size_t cut = host != std::string::npos ? host : storeEnd;
    assert (cut != std::string::npos);
    // From the host call onward the exported wrapper touches only its own handle fields; no slot or slot-indexed table.
    const std::string tail = body.substr (cut);
    assert (tail.find ("op.slot") == std::string::npos);
    assert (tail.find ("slot.") == std::string::npos);
    assert (tail.find ("gSlotPrds") == std::string::npos);
  }
  const std::string storeEnd = functionBody (driver, "extern \"C\" int native_ufs_store_end (");
  const std::string endTail = storeEnd.substr (storeEnd.find ("hostStoreEnd (op, &held)"));
  assert (endTail.find ("op.pages") != std::string::npos && endTail.find ("op.source") != std::string::npos);
  assert (endTail.find ("op.write") != std::string::npos && endTail.find ("op.started") != std::string::npos);
  assert (endTail.find ("slot") == std::string::npos);

  // The slot pool's completion count lives beside the slot geometry (addresses, not slot state): the interrupt may kick it
  // after the slot was given, and that only wakes the next waiter (which rechecks its own doorbell and OCS).
  assert (driver.find ("pianoirq::kick (&gSlotGen[slot])") != std::string::npos);
  assert (commands.find ("static volatile uint32_t gSlotGen[kSlots]") != std::string::npos);

  std::puts ("PASS async slot snapshot: hostSlotGive is the last slot act of every store path; native_ufs_store_end reads only "
             "its caller-owned UfsStoreOp handle after the give; no slot-indexed read follows a give");
  return 0;
}
