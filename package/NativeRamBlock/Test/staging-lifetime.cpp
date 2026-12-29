// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: the Data disk's staging memory through the whole driver (NativeRamBlock.cpp itself, HostKernel.h): what is wired after
// the store is attached and before its first request, at the peak of concurrent use, after a command that failed and one the controller
// may still own, and after the final close. Needs only names the driver had before the pool (StagePool.h) too, so that the same test
// shows the old configuration's bytes. Built and run by staging-lifetime.sh.
#include "HostKernel.h"
#include "../NativeRamBlock.cpp"

namespace {
constexpr uint64_t kBlock = 4096, kDiskPages = 16384;   // 64 MiB
constexpr uint64_t kStagingLimit = 5ULL << 20;          // the donor's five 1 MiB stages (UPSTREAM)

struct Transport {
  std::mutex lock;
  std::vector<uint8_t> medium;
  unsigned inflight = 0, peak = 0;
  std::atomic<bool> lend{true};
  std::atomic<int> failLive{0};       // the next staged reads that time out with the controller still owning their memory
  std::vector<std::pair<uint8_t *, size_t>> late;   // that memory: the controller writes it at any later time
  std::atomic<uint64_t> direct{0}, staged{0};
} ufs;
struct Op { uint8_t *memory; uint64_t block; uint32_t count, write; };

bool finish(const Op &op, bool *live) {
  std::this_thread::sleep_for(std::chrono::microseconds(100));
  std::lock_guard<std::mutex> hold(ufs.lock);
  --ufs.inflight;
  uint8_t *const at = ufs.medium.data() + op.block * kBlock;
  if (op.write) memcpy(at, op.memory, op.count * kBlock);   // read at the command's end: memory lent twice shows as wrong data
  else memcpy(op.memory, at, op.count * kBlock);
  if (!op.write && live && ufs.failLive > 0) {
    --ufs.failLive;
    ufs.late.push_back({op.memory, op.count * kBlock});
    *live = true;
    return false;
  }
  return true;
}
Op begin(uint64_t block, uint32_t n, void *p, bool write) {
  std::lock_guard<std::mutex> hold(ufs.lock);
  assert((block + n) * kBlock <= ufs.medium.size());
  ufs.peak = std::max(ufs.peak, ++ufs.inflight);
  ++ufs.staged;
  return {static_cast<uint8_t *>(p), block, n, write};
}
}  // namespace

extern "C" {
volatile uint64_t native_ufs_store_rd_ops, native_ufs_store_rd_ticks, native_ufs_store_wr_ops, native_ufs_store_wr_ticks,
                  native_ufs_store_sync_ops, native_ufs_store_sync_ticks, native_ufs_store_max_ticks;
unsigned native_ufs_store_mode(void) { return 2; }
int native_ufs_store_ready(void) { return 1; }
int native_ufs_store_open(uint64_t blocks, uint64_t *first, const char **) {
  ufs.medium.assign(blocks * kBlock, 0);
  *first = 4096;
  return 1;
}
unsigned native_ufs_store_gpt_check(void) { return 0; }
bool native_ufs_system_partition(void) { return false; }
int native_ufs_store_unmap_open(uint64_t, uint32_t *max, const char **) { *max = 0; return 0; }
int native_ufs_store_unmap(uint64_t, uint64_t) { return 1; }
void native_ufs_nvram_attach(void) {}
int native_ufs_store_read(uint64_t b, uint32_t n, void *p) { return finish(begin(b, n, p, false), nullptr); }
int native_ufs_store_write(uint64_t b, uint32_t n, const void *p) { return finish(begin(b, n, const_cast<void *>(p), true), nullptr); }
int native_ufs_store_sync(void) { return 1; }
int native_ufs_store_read_tracked(uint64_t b, uint32_t n, void *p, bool *live) { return finish(begin(b, n, p, false), live); }
int native_ufs_store_read_queued(uint64_t b, uint32_t n, void *p, bool *live) { return finish(begin(b, n, p, false), live); }
int native_ufs_store_write_tracked(uint64_t b, uint32_t n, const void *p, bool *live) { return finish(begin(b, n, const_cast<void *>(p), true), live); }
int native_ufs_store_write_cached_tracked(uint64_t b, uint32_t n, const void *p, bool *live) { return native_ufs_store_write_tracked(b, n, p, live); }
unsigned native_ufs_store_data_slots(void) { return 31; }
int native_ufs_store_begin(uint64_t b, uint32_t n, const void *p, unsigned flags, struct native_ufs_store_op *op) {
  {
    std::lock_guard<std::mutex> hold(ufs.lock);
    if (ufs.inflight >= 31 || ((flags & 4) && ufs.inflight >= 27)) return 0;
  }
  const Op o = begin(b, n, const_cast<void *>(p), flags & 1);
  memcpy(op, &o, sizeof o);
  return 1;
}
int native_ufs_store_begin_pages(uint64_t b, uint32_t n, IOMemoryDescriptor *client, uint64_t at, unsigned flags, struct native_ufs_store_op *op) {
  if (!ufs.lend) return 2;
  const int started = native_ufs_store_begin(b, n, client->data + at, flags & 4, op);
  if (started == 1) { ++ufs.direct; --ufs.staged; }
  return started;
}
int native_ufs_store_end(struct native_ufs_store_op *op, bool *live) {
  Op o;
  memcpy(&o, op, sizeof o);
  return finish(o, live);
}
void native_ufs_slot_stats(uint32_t *a, uint32_t *b, uint64_t *c) { *a = 31; *b = ufs.peak; *c = 0; }
int native_ufs_irq_active(void) { return 1; }
IOService *native_ufs_power_parent(void) { return nullptr; }
void native_ufs_power_veto(const char *) {}
}

namespace {
size_t staging() { std::lock_guard<std::mutex> hold(hostMemory.lock); return hostMemory.aligned; }

struct Wait {
  std::mutex lock;
  std::condition_variable wake;
  bool done = false;
  IOReturn status = 0;
  uint64_t actual = 0;
  static void action(void *target, void *, IOReturn status, UInt64 actual) {
    auto &w = *static_cast<Wait *>(target);
    std::lock_guard<std::mutex> hold(w.lock);
    w.status = status;
    w.actual = actual;
    w.done = true;
    w.wake.notify_all();
  }
};
IOReturn io(NativeRamBlock &disk, bool write, uint64_t page, std::vector<uint8_t> &data) {
  auto *buffer = new IOMemoryDescriptor(data.data(), data.size(), write ? kIODirectionOut : kIODirectionIn);
  Wait wait;
  IOStorageCompletion completion{&wait, Wait::action, nullptr};
  IOReturn result = disk.doAsyncReadWrite(buffer, page * 8, data.size() / 512, nullptr, &completion);
  if (result == kIOReturnSuccess) {
    std::unique_lock<std::mutex> hold(wait.lock);
    if (!wait.wake.wait_for(hold, std::chrono::seconds(240), [&] { return wait.done; })) {
      puts("FAIL staging: a request did not complete");
      _exit(1);
    }
    result = wait.status;
    assert(result || wait.actual == data.size());
  }
  buffer->release();
  return result;
}
uint8_t value(uint64_t page, unsigned round, uint64_t i) { return static_cast<uint8_t>(page * 31 + round * 7 + i / 512); }
void fill(std::vector<uint8_t> &data, uint64_t page, unsigned round) {
  for (uint64_t i = 0; i < data.size(); ++i) data[i] = value(page + i / kBlock, round, i % kBlock);
}
bool same(const std::vector<uint8_t> &data, uint64_t page, unsigned round) {
  for (uint64_t i = 0; i < data.size(); ++i)
    if (data[i] != value(page + i / kBlock, round, i % kBlock)) return false;
  return true;
}
std::string stats(NativeRamBlock &disk) {
  sysctl_req req;
  assert(!NativeRamBlock::directStatsSysctl(nullptr, &disk, 0, &req));
  return req.out;
}
// As the boot job does once the Data volume is mounted (the driver starts with the single gate).
void setConcurrent(NativeRamBlock &disk) {
  int on = 1;
  sysctl_req req;
  req.newptr = &on;
  assert(!NativeRamBlock::directModeSysctl(nullptr, &disk, 0, &req) && disk.admission.parallel);
}
NativeRamBlock *attach(uint64_t ram) {
  max_mem = ram;
  auto *disk = new NativeRamBlock;
  disk->gate = IOLockAlloc();
  disk->isBig = true;
  disk->big.bytes = disk->sparse.bytes = kDiskPages * kBlock;
  disk->capacity = kDiskPages * 8;
  disk->online = true;
  assert(disk->attachStore() && disk->direct && disk->admission.depth == 31 && disk->splitSets == 8);
  return disk;
}

// Twelve clients, each in its own part of the disk: small and large, reads that cannot lend their pages and reads that can.
void concurrent(NativeRamBlock &disk) {
  constexpr unsigned kClients = 12;
  constexpr uint64_t kSpan = kDiskPages / kClients;
  static const uint64_t kSizes[] = {1, 1024, 4, 32, 256, 128, 1, 700};   // pages
  std::vector<std::thread> clients;
  std::atomic<size_t> peak{0};
  for (unsigned c = 0; c < kClients; ++c)
    clients.emplace_back([&, c] {
      const uint64_t base = c * kSpan;
      for (unsigned round = 0; round < 8; ++round) {
        const uint64_t pages = kSizes[(round + c) % 8], first = base + (round * 37) % (kSpan - pages + 1);
        std::vector<uint8_t> out(pages * kBlock), in(pages * kBlock);
        fill(out, first, round + c);
        const bool wrote = io(disk, true, first, out) == 0;
        const bool read = io(disk, false, first, in) == 0;
        assert(wrote && read && same(in, first, round + c));
        size_t now = staging(), seen = peak;
        while (now > seen && !peak.compare_exchange_weak(seen, now)) {}
      }
    });
  for (auto &t : clients) t.join();
  assert(disk.doSynchronizeCache() == 0);
  assert(peak <= staging());
}
}  // namespace

int main()
{
  for (const uint64_t ram : {8ULL << 30, 12ULL << 30}) {
    NativeRamBlock *disk = attach(ram);
    const size_t before = staging();
    printf("staging: %llu GiB: %zu KiB wired before the first request\n", static_cast<unsigned long long>(ram >> 30), before / 1024);
    // the batch's 4 KiB snapshot page is the only other aligned memory
    if (before > kStagingLimit + kBlock) {
      printf("FAIL staging: more than %llu KiB\n", static_cast<unsigned long long>((kStagingLimit + kBlock) / 1024));
      return 1;
    }
    for (const unsigned mode : {0, 1, 2}) {   // the single gate; concurrent, no page to lend; concurrent
      if (mode == 1) setConcurrent(*disk);
      ufs.lend = mode == 2;
      concurrent(*disk);
      assert(staging() == before);
      assert(stats(*disk).find(" staging_kib=5120 staging_lent_kib=0 ") != std::string::npos);
    }
    // A read whose command is left with the controller: it fails, its memory is never lent again, the other requests go on.
    ufs.lend = false;
    ufs.failLive = 1;
    std::vector<uint8_t> block(kBlock), large(4ULL << 20);
    assert(io(*disk, false, 100, block) == kIOReturnIOError && ufs.late.size() == 1);
    for (unsigned k = 0; k < 40; ++k) {
      assert(io(*disk, false, 0, large) == 0);
      const std::vector<uint8_t> keep = large;
      memset(ufs.late[0].first, 0xee, ufs.late[0].second);   // the late DMA
      assert(io(*disk, false, 0, large) == 0 && large == keep);
    }
    const std::string line = stats(*disk);
    assert(line.find(" staging_kib=5120 staging_lent_kib=128 ") != std::string::npos);
    printf("staging: %s\n", line.substr(line.find("staging_peak_kib")).c_str());
    disk->stop(nullptr);
    disk->release();
    for (unsigned waited = 0; hostLocks && waited < 6000; ++waited) IOSleep(10);   // the workers' references
    // Only the chunk the controller may still write stays.
    assert(!hostLocks && staging() == 1ULL << 20);
    memset(ufs.late[0].first, 0xee, ufs.late[0].second);
    ufs.late.clear();
    {
      std::lock_guard<std::mutex> hold(hostMemory.lock);
      hostMemory.live.clear();   // that chunk is the controller's for the rest of the boot
      hostMemory.bytes = hostMemory.aligned = 0;
    }
    // Without a lost command nothing stays.
    disk = attach(ram);
    setConcurrent(*disk);
    concurrent(*disk);
    disk->stop(nullptr);
    disk->release();
    for (unsigned waited = 0; hostLocks && waited < 6000; ++waited) IOSleep(10);
    if (hostLocks || staging()) {
      printf("FAIL staging: %zu bytes stay after the last close\n", staging());
      return 1;
    }
  }
  printf("staging: %llu staged and %llu direct commands, every byte right; only the chunk of a lost command outlives its disk\n",
         static_cast<unsigned long long>(ufs.staged), static_cast<unsigned long long>(ufs.direct));
  return 0;
}
