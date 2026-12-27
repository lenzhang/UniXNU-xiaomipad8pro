/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The NativeAdreno ABI v6 handshake as Turnip's darwin KMD makes it (tu_knl_darwin.cc dw_open_connection and device creation), over
 * IOKit: on the host against Adreno830's host simulator (tests/hostsim: host_gpu_service + host_iokit_shim, HOSTSIM_GPU=a830), built
 * and run by tooling/k27/check-a830-abi-host.py. Open the accelerator with the versioned plugin type, find an admitted selector with the tunnel
 * probe, then through the tunnel: Query, GetDeviceInfo (the A830's facts), CreateQueue, BoAlloc/BoMap at va_start,
 * BoCpuMap + IOConnectMapMemory64, sustained Submit and WaitFence, GetTimestamp, GetStatus, unmap/free/close. Check that the retired selectors and open type are refused. Prints one PASS line or the first failure. */
#include <IOKit/IOKitLib.h>
#include <initializer_list>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "NativeAdrenoABI.h"

static io_connect_t conn;
static uint32_t admitted = ~0u;
enum { TunnelMagic = 0x4e544e4c };

static kern_return_t call(uint32_t method, const void *in, size_t in_size, void *out, size_t out_size)
{
  const uint32_t header[] = {TunnelMagic, method};
  /* Up to 4096 bytes IOKit sends it in band, a larger record (SubmitJob only) out of line; one thread, one buffer. */
  alignas(uint64_t) static uint8_t buffer[8 + NativeAdrenoAbiMaxSubmitJobBytes];
  if (in_size > sizeof buffer - sizeof header) return kIOReturnBadArgument;
  memcpy(buffer, header, sizeof header);
  if (in_size) memcpy(buffer + sizeof header, in, in_size);
  size_t got = out_size;
  const kern_return_t status = IOConnectCallStructMethod(conn, admitted, buffer, in_size + sizeof header, out, out ? &got : NULL);
  return status == KERN_SUCCESS && got != out_size ? kIOReturnIOError : status;
}

#define REQUIRE(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, "\n"); return 1; } } while (0)

int main(void)
{
  const char *name = getenv("TU_DARWIN_SERVICE") ? getenv("TU_DARWIN_SERVICE") : "IOAcceleratorES";
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
  REQUIRE(service, "no %s service", name);
  io_connect_t obsolete = 0;
  REQUIRE(IOServiceOpen(service, mach_task_self(), 0x4147, &obsolete) != KERN_SUCCESS,
          "unversioned GPU open accepted");
  kern_return_t kr = IOServiceOpen(service, mach_task_self(), NativeAdrenoPluginOpenType, &conn);
  IOObjectRelease(service);
  REQUIRE(kr == KERN_SUCCESS, "ABI v6 IOServiceOpen(%s) = %#x", name, kr);
  for (uint32_t selector = 0; selector < 32 && admitted == ~0u; ++selector) {
    uint32_t probe[2] = {TunnelMagic, 0xffffffffu};
    if (IOConnectCallStructMethod(conn, selector, probe, sizeof probe, NULL, NULL) == KERN_SUCCESS) admitted = selector;
  }
  REQUIRE(admitted != ~0u, "no external-method selector admitted for the tunnel");

  struct NativeAdrenoAbiParams params = {};
  REQUIRE(call(NativeAdrenoMethodQuery, NULL, 0, &params, sizeof params) == KERN_SUCCESS, "Query");
  REQUIRE(params.abi_version == NativeAdrenoAbiVersion, "abi_version %u, want %u", params.abi_version, unsigned(NativeAdrenoAbiVersion));
  REQUIRE(params.flags & NativeAdrenoParamsPinLimitMask, "Query did not advertise a pin ceiling");
  REQUIRE(params.flags & NativeAdrenoParamsPurgeable, "paged A830 client must advertise purgeability");
  REQUIRE(!(params.flags & NativeAdrenoParamsOwnedCoherent), "OwnedCoherent reported (PianoA830 never sets it)");
  struct NativeAdrenoAbiDeviceInfo info = {};
  REQUIRE(call(NativeAdrenoMethodGetDeviceInfo, NULL, 0, &info, sizeof info) == KERN_SUCCESS, "GetDeviceInfo");
  REQUIRE(info.chip_id == 0x44050001u, "chip_id %#x, want the A830's 0x44050001", info.chip_id);
  REQUIRE(info.flags & NativeAdrenoDeviceClientIova, "DeviceInfo without ClientIova");

  mach_vm_address_t view = 0;
  mach_vm_size_t viewBytes = 0;
  REQUIRE(IOConnectMapMemory64(conn, NativeAdrenoProgressType, mach_task_self(), &view, &viewBytes, kIOMapAnywhere | kIOMapReadOnly) == KERN_SUCCESS &&
          viewBytes >= sizeof(NativeAdrenoAbiProgress), "IOConnectMapMemory64(progress page)");
  const NativeAdrenoAbiProgress *progress = (const NativeAdrenoAbiProgress *)(uintptr_t)view;
  REQUIRE(progress->generation && !progress->reclaimed, "a new connection's progress page");

  struct NativeAdrenoAbiQueue create = {};
  struct NativeAdrenoAbiQueueReply queue = {};
  REQUIRE(call(NativeAdrenoMethodCreateQueue, &create, sizeof create, &queue, sizeof queue) == KERN_SUCCESS && queue.queue, "CreateQueue");
  struct NativeAdrenoAbiBoAlloc alloc = {0x10000, 12, 0};
  struct NativeAdrenoAbiBoAllocReply bo = {};
  REQUIRE(call(NativeAdrenoMethodBoAlloc, &alloc, sizeof alloc, &bo, sizeof bo) == KERN_SUCCESS && bo.handle, "BoAlloc 64 KiB");
  struct NativeAdrenoAbiBoMap map = {bo.handle, info.va_start, 3, 0, 3, 0};
  struct NativeAdrenoAbiBoMapReply mapped = {};
  REQUIRE(call(NativeAdrenoMethodBoMap, &map, sizeof map, &mapped, sizeof mapped) == KERN_SUCCESS && mapped.iova == info.va_start,
          "BoMap at va_start %#llx", (unsigned long long)info.va_start);
  struct NativeAdrenoAbiBoCpuMap cpu = {bo.handle};
  struct NativeAdrenoAbiBoCpuMapReply lease = {};
  REQUIRE(call(NativeAdrenoMethodBoCpuMap, &cpu, sizeof cpu, &lease, sizeof lease) == KERN_SUCCESS && lease.bytes >= alloc.bytes, "BoCpuMap");
  mach_vm_address_t address = 0;
  mach_vm_size_t bytes = 0;
  REQUIRE(IOConnectMapMemory64(conn, lease.token, mach_task_self(), &address, &bytes, kIOMapAnywhere) == KERN_SUCCESS && address,
          "IOConnectMapMemory64(token %u)", lease.token);
  uint32_t *ib = (uint32_t *)(uintptr_t)address;
  for (unsigned i = 0; i < 16; ++i) ib[i] = 0x70108000u;   /* CP_NOP type-7 headers; the host's software CP executes nothing */

  /* One packed SubmitJob record: header, the IB, one pin (the IB's own BO, a repeat the kernel folds). */
  struct {
    NativeAdrenoAbiSubmitJob head;
    NativeAdrenoAbiSubmitBuffer ib;
    uint64_t pin;
  } wire = {{1, 0, 1, 0, queue.queue, 0, 0, 0}, {bo.handle, mapped.iova, 64}, bo.handle};
  static_assert(sizeof wire == NativeAdrenoAbiSubmitJobBytes(1, 0, 1), "packed SubmitJob record");
  struct NativeAdrenoAbiSubmitReply fence = {};
  constexpr unsigned frames = 256;
  constexpr unsigned depth = 3;
  uint64_t pending[depth] = {};
  for (unsigned i = 0; i < frames + depth; ++i) {
    if (i >= depth) {
      struct NativeAdrenoAbiWaitFence wait = {pending[i % depth], 1000000000ull};
      REQUIRE(call(NativeAdrenoMethodWaitFence, &wait, sizeof wait, NULL, 0) == KERN_SUCCESS,
              "WaitFence %llu", (unsigned long long)wait.fence);
    }
    if (i < frames) {
      const uint64_t previous = fence.fence;
      REQUIRE(call(NativeAdrenoMethodSubmitJob, &wire, sizeof wire, &fence, sizeof fence) == KERN_SUCCESS &&
              fence.fence > previous && fence.fence <= UINT32_MAX, "frame %u SubmitJob (%zu bytes)", i, sizeof wire);
      pending[i % depth] = fence.fence;
    }
  }
  /* A record over the in-band 4096 bytes travels out of line, and PianoA830 reads it from its structure input descriptor (W-133): the
   * same IB with its BO named 1000 times (8072 bytes; the kernel folds the repeats). */
  constexpr uint32_t many = 1000;
  static uint8_t large[NativeAdrenoAbiSubmitJobBytes(1, 0, many)];
  const NativeAdrenoAbiSubmitJob largeHead = {1, 0, many, 0, queue.queue, 0, 0, 0};
  memcpy(large, &largeHead, sizeof largeHead);
  memcpy(large + sizeof largeHead, &wire.ib, sizeof wire.ib);
  for (uint32_t i = 0; i < many; ++i)
    memcpy(large + sizeof largeHead + sizeof wire.ib + 8 * i, &bo.handle, sizeof bo.handle);
  const uint64_t before = fence.fence;
  REQUIRE(call(NativeAdrenoMethodSubmitJob, large, sizeof large, &fence, sizeof fence) == KERN_SUCCESS && fence.fence > before,
          "out-of-line SubmitJob (%zu bytes)", sizeof large);
  {
    struct NativeAdrenoAbiWaitFence wait = {fence.fence, 1000000000ull};
    REQUIRE(call(NativeAdrenoMethodWaitFence, &wait, sizeof wait, NULL, 0) == KERN_SUCCESS, "WaitFence (out of line)");
  }
  REQUIRE(NativeAdrenoAbiFenceSucceeded(progress, queue.queue, fence.fence) && NativeAdrenoAbiFenceSucceeded(progress, queue.queue, before) &&
          !NativeAdrenoAbiFenceSucceeded(progress, queue.queue, fence.fence + 1) && !NativeAdrenoAbiFenceSucceeded(progress, 0, fence.fence),
          "the page: fence %llu of queue %llu, and no other", (unsigned long long)fence.fence, (unsigned long long)queue.queue);
  printf("PASS: out-of-line SubmitJob of %zu bytes (%u pins)\n", sizeof large, many);
  struct NativeAdrenoAbiTimestamp stamp = {};
  REQUIRE(call(NativeAdrenoMethodGetTimestamp, NULL, 0, &stamp, sizeof stamp) == KERN_SUCCESS, "GetTimestamp");
  struct NativeAdrenoAbiStatus status = {};
  kr = call(NativeAdrenoMethodGetStatus, NULL, 0, &status, sizeof status);
  /* As darwin_device_check_status: kIOReturnUnsupported means no counters are attached (the host simulator binds none). */
  REQUIRE((kr == KERN_SUCCESS && !status.faults) || kr == kIOReturnUnsupported, "GetStatus = %#x (faults %llu, suspends %llu)", kr, (unsigned long long)status.faults,
          (unsigned long long)status.suspends);

  for (const auto method : {5u, 19u})
    REQUIRE(call(method, &wire, sizeof wire, &fence, sizeof fence) == kIOReturnUnsupported,
            "retired selector %u accepted", method);
  REQUIRE(call(NativeAdrenoMethodSubmitJob, &wire, sizeof wire - 1, &fence, sizeof fence) == kIOReturnBadArgument,
          "short pin-table wire accepted");

  const NativeAdrenoAbiPriority priority{1, 3};
  const NativeAdrenoAbiNote note{NativeAdrenoNotePass, 1, {UINT32_C(0xa830)}};
  const NativeAdrenoAbiSurfaceGenQuery query{bo.handle};
  NativeAdrenoAbiSurfaceGenReply gen{UINT64_MAX};
  REQUIRE(call(NativeAdrenoMethodSetPriority, &priority, sizeof priority, NULL, 0) == KERN_SUCCESS, "SetPriority");
  REQUIRE(call(NativeAdrenoMethodNote, &note, sizeof note, NULL, 0) == KERN_SUCCESS, "Note");
  REQUIRE(call(NativeAdrenoMethodGetSurfaceGen, &query, sizeof query, &gen, sizeof gen) == KERN_SUCCESS &&
          gen.gen == 0, "GetSurfaceGen of an owned BO");
  NativeAdrenoAbiBoSetPurgeable purge{bo.handle, NativeAdrenoPurgeableVolatile, 0};
  NativeAdrenoAbiBoSetPurgeableReply previous{};
  REQUIRE(call(NativeAdrenoMethodBoSetPurgeable, &purge, sizeof purge, &previous, sizeof previous) == kIOReturnBusy,
          "BoSetPurgeable must refuse a CPU lease");
  REQUIRE(IOConnectUnmapMemory64(conn, lease.token, mach_task_self(), address) == KERN_SUCCESS, "unmap CPU view");
  struct NativeAdrenoAbiBoCpuUnmap unmap = {bo.handle, lease.token, 0};
  REQUIRE(call(NativeAdrenoMethodBoCpuUnmap, &unmap, sizeof unmap, NULL, 0) == KERN_SUCCESS, "BoCpuUnmap");
  REQUIRE(call(NativeAdrenoMethodBoSetPurgeable, &purge, sizeof purge - 1, &previous, sizeof previous) != KERN_SUCCESS,
          "BoSetPurgeable must refuse a short request");
  REQUIRE(call(NativeAdrenoMethodBoSetPurgeable, &purge, sizeof purge, &previous, sizeof previous) == KERN_SUCCESS &&
          previous.previous_state == NativeAdrenoPurgeableNonVolatile && !previous.reserved, "BoSetPurgeable Volatile");
  purge.state = NativeAdrenoPurgeableEmpty;
  REQUIRE(call(NativeAdrenoMethodBoSetPurgeable, &purge, sizeof purge, &previous, sizeof previous) == KERN_SUCCESS &&
          previous.previous_state == NativeAdrenoPurgeableVolatile, "BoSetPurgeable Empty");
  purge.state = NativeAdrenoPurgeableNonVolatile;
  REQUIRE(call(NativeAdrenoMethodBoSetPurgeable, &purge, sizeof purge, &previous, sizeof previous) == KERN_SUCCESS &&
          previous.previous_state == NativeAdrenoPurgeableEmpty, "BoSetPurgeable NonVolatile returns Empty");
  struct NativeAdrenoAbiBoFree freeing = {bo.handle};
  struct NativeAdrenoAbiBoFreeReply freed = {UINT64_MAX};
  REQUIRE(call(NativeAdrenoMethodBoFree, &freeing, sizeof freeing, &freed, sizeof freed) == KERN_SUCCESS && !freed.sequence, "BoFree with its reply");
  REQUIRE(call(NativeAdrenoMethodBoAlloc, &alloc, sizeof alloc, &bo, sizeof bo) == KERN_SUCCESS, "BoAlloc after the free");
  freeing.handle = bo.handle;
  REQUIRE(call(NativeAdrenoMethodBoFree, &freeing, sizeof freeing, NULL, 0) == KERN_SUCCESS, "BoFree");
  REQUIRE(call(NativeAdrenoMethodCloseQueue, &queue, sizeof queue, NULL, 0) == KERN_SUCCESS, "CloseQueue");
  REQUIRE(IOServiceClose(conn) == KERN_SUCCESS, "IOServiceClose");
  REQUIRE(!progress->generation && !NativeAdrenoAbiFenceSucceeded(progress, queue.queue, fence.fence), "a closed connection's page proves nothing");
  printf("PASS: NativeAdreno ABI v6 handshake over IOKit (%s, versioned open, tunnel selector %u): Query v%u (in %u / out %u bits, max BO %llu MiB), "
         "DeviceInfo chip %#x GMEM %u KiB VA %#llx+%#llx HBB %u UBWC %u flags %#x, queue, 64 KiB BO at %#llx, CPU lease, %u submits of %zu bytes -> "
         "fence %llu retired, timestamp, status; obsolete open and selectors refused\n",
         name, admitted, params.abi_version, params.input_bits, params.output_bits, (unsigned long long)(params.max_bo_bytes >> 20), info.chip_id,
         info.gmem_bytes >> 10, (unsigned long long)info.va_start, (unsigned long long)info.va_size, info.highest_bank_bit, info.ubwc_version,
         info.flags, (unsigned long long)mapped.iova, frames, sizeof wire, (unsigned long long)fence.fence);
  puts("PASS: progress page: this queue's fences only, nothing after the close; BoFree with and without its reply");
  puts("PASS: v5 priority, notes, surface generation and purgeable BOs");
  return 0;
}
