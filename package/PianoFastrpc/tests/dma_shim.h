/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// The host side of PianoFastrpcDma.cpp: the SMMU as a register model that translates the DSP's accesses, and the few IOKit
// calls that file makes, over fake physical pages. Three properties of the hardware matter and are modelled:
//   - the SMMU walks what cleanTable() published, not what the CPU wrote;
//   - its TLB keeps a translation until an invalidation AND its sync finished;
//   - a recorded fault blocks the bank unless HUPCF is set, and FSR bits clear when 1 is written to them.
#ifndef PIANO_FASTRPC_TEST_DMA_SHIM_H
#define PIANO_FASTRPC_TEST_DMA_SHIM_H
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <stdarg.h>
#include <stdint.h>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <strings.h>
#include <vector>
#include "../FastrpcSmmu.h"

// pad2's apps SMMU: 127 groups, 83 banks, 128 pages, 36-bit output.
struct SmmuModel {
    static constexpr uint64_t kTop = 0xdffe00000, kRoot = 0x8a0a62000;
    static constexpr uint32_t kSs = fastrpcsmmu::kFsrStalled;
    std::map<uint32_t, uint32_t> reg = {{0x20, 0x4c017e7f}, {0x24, 0x60000053}, {0x28, 0x5111}};
    struct Write {uint32_t off, value;};
    std::vector<Write> writes;
    std::function<void(uint32_t)> before;            // another driver acting before one of our reads
    std::function<void(uint32_t, uint32_t)> after;   // ... and after one of our writes
    bool syncs = true;
    uint32_t sctlrBits = ~(1u << 12);                // what a bank's SCTLR keeps; ASIDPNE is dropped, as on the tablet
    std::map<uint64_t, std::vector<uint64_t>> dram;  // the table pages as the SMMU sees them, by physical address
    std::map<uint64_t, uint64_t> tlb;                // bank << 32 | page number -> physical page, bit 0: writable
    std::set<uint32_t> invalidating;                 // invalidations whose sync has not finished

    static uint32_t cb(unsigned bank) {return (128 + bank) * 4096;}
    static bool isBank(uint32_t off, uint32_t word) {return off >= cb(0) && (off & 0xfff) == word;}
    uint32_t rd(uint32_t off) {
        if (before) before(off);
        return reg[off];
    }
    void wr(uint32_t off, uint32_t v) {
        using namespace fastrpcsmmu;
        writes.push_back({off, v});
        if (isBank(off, kFsr)) reg[off] &= ~(v & ~kSs);
        else if (isBank(off, kResume)) reg[off - kResume + kFsr] &= ~kSs;
        else reg[off] = isBank(off, kSctlr) ? v & sctlrBits : v;
        if (v && (off == kTlbiAllNsnh || isBank(off, kTlbiAll))) invalidating.insert(off);
        if (after) after(off, v);
    }
    bool idle(uint32_t off) {
        using namespace fastrpcsmmu;
        if (!syncs) return false;
        if (off == kTlbGstatus && invalidating.erase(kTlbiAllNsnh)) tlb.clear();
        if (isBank(off, kTlbStatus) && invalidating.erase(off - kTlbStatus + kTlbiAll))
            std::erase_if(tlb, [&](const auto &e) {return cb(unsigned(e.first >> 32)) == off - kTlbStatus;});
        return true;
    }
    size_t first(uint32_t off, uint32_t value) const {
        for (size_t i = 0; i < writes.size(); ++i) if (writes[i].off == off && writes[i].value == value) return i;
        return SIZE_MAX;
    }

    // One DSP access: the physical address it reaches, 0 when the SMMU terminates it.
    uint64_t access(uint16_t sid, uint64_t address, bool store = false) {
        using namespace fastrpcsmmu;
        const uint32_t iova = uint32_t(address);
        for (unsigned g = 0; g < 127; ++g) {
            if (!covers(reg[smrOffset(g)], sid)) continue;
            const uint32_t route = reg[s2crOffset(g)] & kS2crRoute;
            if (route >> 16) return 0;
            const uint32_t at = cb(route);
            const uint32_t sctlr = reg[at + kSctlr];
            if (!(sctlr & kSctlrM)) return iova;     // untranslated: a physical address
            uint32_t &fsr = reg[at + kFsr];
            if ((fsr & kFsrFaults) && !(sctlr & kSctlrHupcf)) return 0;
            const uint64_t key = uint64_t(route) << 32 | iova >> 12;
            const auto hit = tlb.find(key);
            const auto reach = [&](uint64_t entry) -> uint64_t {
                if (!store || (entry & 1)) return (entry & ~0xfffull) | (iova & 0xfff);
                fsr |= (fsr & kFsrFaults) ? 1u << 31 : 8;    // permission fault
                reg[at + kFsynr0] = 0x13;                    // WNR
                reg[at + kFarLo] = iova;
                return 0;
            };
            if (hit != tlb.end()) return reach(hit->second);
            const uint64_t root = reg[at + kTtbr0Lo] | uint64_t(reg[at + kTtbr0Hi] & 0xffff) << 32;
            bool writable = false;
            const uint64_t pa = walk(root, iova, [&](uint64_t page) -> const uint64_t * {
                const auto found = dram.find(page);
                return found == dram.end() ? nullptr : found->second.data();
            }, &writable);
            if (!pa) {
                if (fsr & kFsrFaults) {fsr |= 1u << 31; return 0;}
                fsr |= 2;                            // translation fault
                reg[at + kFsynr0] = 0x11;
                reg[at + kFarLo] = iova;
                reg[at + kFarHi] = uint32_t(address >> 32);
                return 0;
            }
            return reach(tlb[key] = (pa & ~0xfffull) | writable);
        }
        return 0;
    }
};

// ---- IOKit, as far as PianoFastrpcDma.cpp uses it ----
class IOBufferMemoryDescriptor;
namespace dmashim {
inline SmmuModel smmu;
inline std::string log;
inline std::set<uint64_t> wired;                     // the physical pages that belong to someone
inline std::map<uint64_t, uint64_t> wiredRuns;       // base -> bytes: a caller's contiguous range, too large to list its pages
inline std::set<IOBufferMemoryDescriptor *> objects; // the live descriptors
inline int allocations;                              // live IOMallocType objects
inline unsigned unconfirmed, errors;                 // pf_dma_unconfirmed() calls; broken rules
inline int failIn;                                   // the n-th call that can fail does
inline uint64_t nextCluster;
inline bool lockHeld, searchHeld, pinned;            // the innermost lock; the one around a search; preemption off
inline bool noAlias;
inline unsigned barriers;
inline std::function<void(PfCacheOp, uintptr_t)> atCacheLine;
inline unsigned sources;                             // live imported-range descriptors
inline unsigned prepares, completes, releases;       // imported-range descriptor calls
inline std::function<void()> atComplete;             // called inside complete(), after the fence the driver made
inline const void *task = reinterpret_cast<const void *>(0x7400);
inline bool fails() {return failIn && --failIn == 0;}
inline void rule(bool kept, const char *what) {if (!kept) {++errors; printf("dma shim: %s\n", what);}}
inline bool isWired(uint64_t pa) {
    auto run = wiredRuns.upper_bound(pa);
    return wired.count(pa) || (run != wiredRuns.begin() && (--run, pa - run->first < run->second));
}
// How a caller's pages lie in memory: in runs of four; each even 2 MiB in one aligned piece; in one piece that starts a page
// after a 2 MiB boundary; or all in one aligned piece.
enum class Layout {Scattered, Mixed, Misaligned, Contiguous};
inline Layout layout;
// Contiguous memory: the driver's searches, and how long each takes (us) beside the blocks it passes.
inline unsigned searched, missed;
inline uint64_t searchTakes;
inline unsigned slowSearches = ~0u;                  // ... for so many of them
inline bool strange;                                 // a piece's pages do not read as wired
inline bool misplaced;                               // pieces that are not aligned as asked
inline uint64_t pieceBytes, pieceBytesHigh;          // the pieces' kernel mappings, now and at most
inline uint64_t pieceSlots;                          // kernel addresses given to pieces so far
inline std::map<uint64_t, unsigned> dirty;           // pages zeroed through the CPU's cache -> lines still in it
inline uint64_t now = 1000000;                       // the uptime in microseconds
inline unsigned live;                                // live descriptors of every kind
inline bool readOnlyRange;                           // the caller's mapping cannot be written
inline uint64_t nextLarge = 0x1000000000;
// Runs of four pages, in no order. Or all in one run, by chance, this many bytes after a 2 MiB boundary.
inline uint64_t chance = ~0ull;
inline std::vector<uint64_t> takePages(uint64_t bytes) {
    std::vector<uint64_t> pages;
    if (chance != ~0ull && bytes > 64 << 10) {
        const uint64_t base = ((nextLarge + (2 << 20) - 1) & ~((2ull << 20) - 1)) + chance;
        nextLarge = base + bytes + (2 << 20);
        for (uint64_t o = 0; o < bytes; o += 4096) rule(wired.insert(pages.emplace_back(base + o)).second, "a page has two owners");
        return pages;
    }
    for (uint64_t n = 0; n < bytes / 4096; ++n) {
        if (!(n % 4)) do ++nextCluster; while (isWired(0x880000000 + (nextCluster * 40503 % 0x100000) * 16384));
        pages.push_back(0x880000000 + (nextCluster * 40503 % 0x100000) * 16384 + n % 4 * 4096);
        rule(wired.insert(pages.back()).second, "a page has two owners");
    }
    return pages;
}
}  // namespace dmashim

// XNU's record of each page (osfmk/vm/vm_page.h), for 4 GiB that only contiguous pieces come from.
struct vm_page {
    uint32_t pageq[2], specialq[2], listq[2], next, object;
    uint64_t offset;
    uint16_t wire_count;
    struct {uint8_t q_state : 4, on_specialq : 2, lopage : 1, canonical : 1;};
    struct {uint8_t gobbled : 1, laundry : 1, others : 6;};
    uint32_t busy : 1, wanted : 1, tabled : 1, hashed : 1, unused : 1, clustered : 1, pmapped : 1, xpmapped : 1, wpmapped : 1,
        free_when_done : 1, absent : 1, error : 1, dirty : 1, cleaning : 1, precious : 1, overwriting : 1, more : 16;
};
static_assert(sizeof(vm_page) == 48);
inline unsigned vm_pages_count = 2048 * 512, vm_pages_first_pnum = 0x780000, vm_page_free_count = 100000, vm_page_free_reserved = 7000;
inline vm_page *vm_pages = static_cast<vm_page *>(calloc(vm_pages_count, sizeof(vm_page)));
namespace dmashim {
inline uint64_t searchAt;                            // the 2 MiB block where XNU's search goes on
inline uint64_t passTakes;                           // us for each block that it passes
inline uint64_t longest;                             // us of the longest search so far
inline bool vanishes;                                // what looked free is gone when the search comes
inline std::set<uint64_t> given;                     // blocks given out
inline vm_page *pagesOf(uint64_t block) {return vm_pages + block * 512;}
inline void setBlock(uint64_t block, unsigned state) {
    for (unsigned i = 0; i < 512; ++i) {pagesOf(block)[i] = {}; pagesOf(block)[i].q_state = state & 15; pagesOf(block)[i].busy = 1;}
}
// n free blocks from XNU's place on, `gap` used ones before each.
inline void setAvailable(uint64_t n, uint64_t gap = 2) {
    for (uint64_t i = 0; i < 2048; ++i) {
        const uint64_t block = (searchAt + i) % 2048;
        if (given.count(block)) continue;
        const bool is = i % (gap + 1) == gap && n;
        setBlock(block, is ? 3 : 1);
        n -= is;
    }
}
// vm_page_is_relocatable(): 0 no queue, 1 wired, 3 free, 4 a CPU's free list, 7 pageout, 14 wired for I/O.
inline bool relocatable(const vm_page &m) {
    if (m.q_state == 1 || m.q_state == 14 || m.gobbled || m.laundry || m.wanted || m.cleaning || m.overwriting || m.free_when_done) return false;
    if (m.q_state == 0 || m.q_state == 4 || m.q_state == 7) return false;
    return m.q_state == 3 || (m.tabled && !m.busy);
}
// vm_page_find_contiguous() for 2 MiB: the block, or -1 after three passes.
inline int64_t findContiguous() {
    for (uint64_t i = 0; i < 2048 && !vanishes; ++i) {
        const uint64_t block = (searchAt + i) % 2048;
        unsigned good = 0;
        while (good < 512 && relocatable(pagesOf(block)[good])) ++good;
        if (good < 512) continue;
        longest = std::max(longest, i * passTakes);
        now += i * passTakes;
        searchAt = (block + 1) % 2048;
        return int64_t(block);
    }
    longest = std::max(longest, 3 * 2048 * passTakes);
    now += 3 * 2048 * passTakes;
    searchAt = 0;
    return -1;
}
}  // namespace dmashim

typedef uint64_t IOByteCount, addr64_t, vm_size_t;
typedef uint32_t IODirection;
typedef uint32_t IOOptionBits, IOReturn;
typedef const void *task_t;
struct IOLock {};
typedef uint32_t UInt32;
struct IOAddressRange {uint64_t address, length;};
enum {kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3, kIOMemoryPageable = 0x400, kIOMemoryMapperNone = 0x800,
      kIOMemoryPersistent = 0x80, kIOMemoryPhysicallyContiguous = 0x10, kIOMapWriteCombineCache = 0x400000};
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = 0xe00002bd;
inline const int kKernelTask = 0;
inline const task_t kernel_task = &kKernelTask;
inline IOLock gShimLocks[2];                         // the driver makes the search's first, and keeps it over a second start
inline IOLock *IOLockAlloc() {
    static unsigned made;
    return dmashim::fails() ? nullptr : &gShimLocks[made++ != 0];
}
inline void IOLockLock(IOLock *lock) {
    dmashim::rule(!dmashim::lockHeld, "the lock is taken twice");
    if (lock == gShimLocks) {
        dmashim::rule(!dmashim::searchHeld, "the search's lock is taken twice");
        dmashim::searchHeld = true;
        return;
    }
    dmashim::rule(!dmashim::searchHeld, "the innermost lock under the search's");
    dmashim::lockHeld = true;
}
inline void IOLockUnlock(IOLock *lock) {
    if (lock == gShimLocks) {
        dmashim::rule(dmashim::searchHeld && !dmashim::lockHeld, "the search's lock is not held");
        dmashim::searchHeld = false;
        return;
    }
    dmashim::rule(dmashim::lockHeld, "the lock is not held");
    dmashim::lockHeld = false;
}
inline void IOSleep(unsigned) {dmashim::rule(!dmashim::lockHeld, "sleeps with the lock held");}
__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...) {
    dmashim::rule(!dmashim::lockHeld, "logs with the lock held");
    static char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    dmashim::log += line;
}
namespace pianoram {
struct Gate {uint64_t top;};
inline Gate gate() {return {SmmuModel::kTop};}
inline bool linearMapped(uint64_t pa) {return !dmashim::noAlias && dmashim::isWired(pa);}
}
inline void disable_preemption() {
    dmashim::rule(!dmashim::pinned && !dmashim::lockHeld, "cache maintenance under a lock");
    dmashim::pinned = true;
}
inline void enable_preemption() {
    dmashim::rule(dmashim::pinned && !(dmashim::barriers & 1), "unfinished cache pass");
    dmashim::pinned = false;
}
inline uintptr_t cacheLineBytes() {return 64;}
inline void cacheBarrier() {
    dmashim::rule(dmashim::pinned, "cache barrier without pinning");
    ++dmashim::barriers;
}
inline uintptr_t phystokv(uint64_t pa) {
    dmashim::rule(pianoram::linearMapped(pa), "no kernel alias for cache maintenance");
    return pa + 0x1000000000ull;
}
inline void cacheLine(PfCacheOp op, uintptr_t at) {
    dmashim::rule(dmashim::pinned && (dmashim::barriers & 1), "cache operation outside barriers");
    if (dmashim::atCacheLine) dmashim::atCacheLine(op, at);
    const auto line = dmashim::dirty.find((at - 0x1000000000ull) & ~0xfffull);
    if (line != dmashim::dirty.end() && op == PfCacheOp::CleanInvalidate && !--line->second) dmashim::dirty.erase(line);
}

// A caller's virtual range, as PianoA830's BoImport pins one: withAddressRange makes it, prepare() wires its pages,
// getPhysicalSegment walks them, complete() unwires them. Its pages come from the shim's fake physical memory.
// The caller's address space, as mach_vm_region shows it: one shared region, or the regions a test lists.
using mach_vm_address_t = uint64_t;
using mach_vm_size_t = uint64_t;
using mach_msg_type_number_t = uint32_t;
using vm_region_info_t = int *;
struct vm_region_top_info_data_t {unsigned obj_id, ref_count, private_pages_resident, shared_pages_resident; unsigned char share_mode;};
enum {SM_COW = 1, SM_PRIVATE = 2, SM_EMPTY = 3, SM_SHARED = 4, VM_REGION_TOP_INFO = 12, VM_REGION_TOP_INFO_COUNT = 5, KERN_SUCCESS = 0};
namespace dmashim {
struct Region {uint64_t start, size; unsigned char mode;};
inline std::vector<Region> regions;
inline unsigned regionCalls;
}
inline const void *get_task_map(task_t task) {return task;}
inline int mach_vm_region(const void *map, mach_vm_address_t *start, mach_vm_size_t *size, int flavor, vm_region_info_t info,
                          mach_msg_type_number_t *count, void *) {
    dmashim::rule(map && flavor == VM_REGION_TOP_INFO && *count == VM_REGION_TOP_INFO_COUNT && !dmashim::lockHeld, "bad region query");
    ++dmashim::regionCalls;
    auto *const top = reinterpret_cast<vm_region_top_info_data_t *>(info);
    if (dmashim::regions.empty()) {*start &= ~0xfffffull; *size = 1ull << 40; top->share_mode = SM_SHARED; return KERN_SUCCESS;}
    for (const dmashim::Region &r : dmashim::regions)
        if (*start < r.start + r.size) {*start = r.start; *size = r.size; top->share_mode = r.mode; return KERN_SUCCESS;}
    return 1;
}

// What the descriptors have in common.
class IOMemoryDescriptor {
    int references = 1;
public:
    IOMemoryDescriptor() {++dmashim::live;}
    virtual ~IOMemoryDescriptor() {--dmashim::live;}
    virtual bool pageable() const {return false;}
    virtual IOReturn prepare(IODirection = 0) {return kIOReturnSuccess;}
    virtual IOReturn complete(IODirection = 0) {return kIOReturnSuccess;}
    virtual IOByteCount getLength() const = 0;
    virtual addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits = 0) = 0;
    virtual void free() {delete this;}
    int held() const {return references;}
    void retain() {++references;}
    void release() {
        dmashim::rule(references > 0, "a descriptor is released too often");
        if (!--references) free();
    }
    static IOMemoryDescriptor *withAddressRange(uint64_t user, uint64_t bytes, IODirection dir, task_t task);
    static IOMemoryDescriptor *withAddressRanges(IOAddressRange *ranges, UInt32 count, IOOptionBits options, task_t task);
};

class UserRange : public IOMemoryDescriptor {
public:
    uint64_t address = 0, length = 0;
    IODirection direction = 0;
    bool persistent = false, prepared = false;
    std::vector<uint64_t> pages;
    UserRange() {++dmashim::sources;}
    ~UserRange() override {
        dmashim::rule(!prepared, "imported pages released prepared");
        if (!prepared) drop();
        --dmashim::sources;
        ++dmashim::releases;
    }
    uint64_t run = 0;                                // the base of a contiguous range, instead of pages
    void drop() {
        for (const uint64_t pa : pages) {dmashim::wired.erase(pa); dmashim::smmu.dram.erase(pa);}
        dmashim::wiredRuns.erase(run);
    }
    void place() {
        using namespace dmashim;
        constexpr uint64_t block = 2 << 20;
        const auto large = [&](uint64_t bytes) {
            const uint64_t base = nextLarge;
            nextLarge += (bytes + block - 1) / block * block;
            return base;
        };
        if (layout == Layout::Contiguous) wiredRuns[run = large(length)] = length;
        else if (layout == Layout::Scattered) pages = takePages(length);
        else for (uint64_t at = 0; at < length;) {
            const bool whole = layout == Layout::Misaligned;
            const uint64_t bytes = whole ? length : std::min<uint64_t>(length - at, block);
            if (whole || (at / block % 2 == 0 && bytes == block)) {
                const uint64_t base = whole ? large(bytes + 4096) + 4096 : large(bytes);
                for (uint64_t o = 0; o < bytes; o += 4096) wired.insert(pages.emplace_back(base + o));
            } else for (const uint64_t pa : takePages(bytes)) pages.push_back(pa);
            at += bytes;
        }
    }
    IOReturn prepare(IODirection dir) override {
        if (dmashim::fails()) return kIOReturnNoMemory;
        dmashim::rule(!prepared && (dir & 3) == (direction & 3), "bad prepare");
        prepared = true;
        ++dmashim::prepares;
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection dir) override {
        dmashim::rule(prepared && (dir & 3) == (direction & 3), "bad complete");
        if (dmashim::atComplete) dmashim::atComplete();
        drop();
        prepared = false;
        ++dmashim::completes;
        return kIOReturnSuccess;
    }
    IOByteCount getLength() const override {return length;}
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits = 0) override {
        const uint64_t n = offset / 4096;
        if (run && prepared && offset < length) {
            if (segment) *segment = length - offset;
            return run + offset;
        }
        if (!prepared || n >= pages.size()) return 0;
        if (segment) {
            uint64_t end = n + 1;
            while (end < pages.size() && pages[end] == pages[end - 1] + 4096) ++end;
            *segment = end * 4096 - offset;
        }
        return pages[n] + offset % 4096;
    }
};
inline IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t user, uint64_t bytes, IODirection dir, task_t task) {
    if (!user || (user & 4095) || !bytes || (bytes & 4095) || !task) return nullptr;
    if (dmashim::readOnlyRange && (dir & kIODirectionIn)) return nullptr;
    auto *md = new UserRange;
    md->address = user;
    md->length = bytes;
    md->direction = dir;
    md->persistent = (dir & kIOMemoryPersistent) != 0;
    md->place();
    return md;
}

// The VM object behind a contiguous piece: its pages live as long as somebody wires them.
struct PieceObject {
    uint64_t pa, bytes;
    int64_t block;
    int wires = 0;
    void wire() {if (!wires++) for (uint64_t o = 0; o < bytes; o += 4096) dmashim::rule(dmashim::wired.insert(pa + o).second, "a page has two owners");}
    void unwire() {
        dmashim::rule(wires > 0, "a piece is unwired too often");
        if (--wires) return;
        for (uint64_t o = 0; o < bytes; o += 4096) {dmashim::wired.erase(pa + o); dmashim::dirty.erase(pa + o);}
        dmashim::given.erase(block);
        dmashim::setBlock(block, 3);
    }
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
    bool isPageable = false;
    bool holds = false;                              // the pages are wired by prepare(), or at once without kIOMemoryPageable
    std::vector<uint64_t> pages;
    std::set<uint64_t> known;                        // pages whose address was given out: it does not change while they are wired
    std::vector<uint64_t> view;                      // the kernel's mapping
    uint64_t length = 0;
public:
    std::shared_ptr<PieceObject> piece;              // a contiguous one
    uint64_t kernelAddress = 0;                      // ... and where the kernel maps it
    IOBufferMemoryDescriptor() {dmashim::objects.insert(this);}
    ~IOBufferMemoryDescriptor() override {dmashim::objects.erase(this);}
    bool pageable() const override {return isPageable;}
    static void *operator new(size_t bytes) noexcept {return dmashim::fails() ? nullptr : ::operator new(bytes, std::nothrow);}
    static void operator delete(void *object) {::operator delete(object);}
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t task, IOOptionBits options, uint64_t bytes, uint64_t align) {
        auto *memory = new IOBufferMemoryDescriptor;
        if (memory && !memory->initWithPhysicalMask(task, options, bytes, align, 0)) {memory->release(); return nullptr;}
        return memory;
    }
    bool initContiguous(task_t task, IOOptionBits options, uint64_t bytes, uint64_t align) {
        using namespace dmashim;
        rule(task == kernel_task && !lockHeld && searchHeld && align == bytes && bytes == 2 << 20 && (options & kIOMapWriteCombineCache) &&
             !(options & kIOMemoryPageable), "a strange contiguous piece");
        ++searched;
        if (slowSearches && slowSearches--) now += searchTakes;
        const bool failed = fails();
        const int64_t block = failed ? -1 : findContiguous();
        if (block < 0) {++missed; return false;}
        given.insert(block);
        setBlock(block, strange ? 9 : 14);           // wired for I/O by the descriptor
        piece = std::make_shared<PieceObject>(PieceObject{(vm_pages_first_pnum + uint64_t(block) * 512) * 4096 + (misplaced ? 4096 : 0), bytes, block});
        piece->wire();
        for (uint64_t o = 0; o < bytes; o += 4096) dirty[piece->pa + o] = 64;
        length = bytes;
        // Side by side in chunks of eight slots, in no order, as XNU's guard objects put small pieces. Never used again.
        static constexpr uint64_t order[8] = {2, 3, 0, 7, 6, 4, 5, 1};
        const uint64_t slot = pieceSlots++;
        kernelAddress = 0xfffffff000000000ull + (slot / 8 * 8 + order[slot % 8]) * bytes;
        pieceBytesHigh = std::max(pieceBytesHigh, pieceBytes += bytes);
        return true;
    }
    bool initWithPhysicalMask(task_t task, IOOptionBits options, uint64_t bytes, uint64_t align, uint64_t mask) {
        dmashim::rule(!mask, "a buffer asks for a physical range");
        if (options & kIOMemoryPhysicallyContiguous) return initContiguous(task, options, bytes, align);
        if (dmashim::fails()) return false;
        isPageable = options & kIOMemoryPageable;
        length = bytes;
        if (task) view.assign(bytes / 8, ~0ull);
        pages.resize(bytes / 4096);
        if (!(options & kIOMemoryPageable)) {pages = dmashim::takePages(bytes); holds = true;}
        return true;
    }
    IOReturn prepare(IODirection = 0) override {
        if (dmashim::fails()) return kIOReturnNoMemory;
        dmashim::rule(!holds, "prepared twice");
        pages = dmashim::takePages(pages.size() * 4096);
        holds = true;
        return kIOReturnSuccess;
    }
    void drop() {
        dmashim::rule(holds, "pages go back that nobody holds");
        for (const uint64_t pa : pages) {
            dmashim::wired.erase(pa);
            dmashim::smmu.dram.erase(pa);
        }
        holds = false;
    }
    IOReturn complete(IODirection = 0) override {drop(); return kIOReturnSuccess;}
    IOByteCount getLength() const override {return length;}
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *run, IOOptionBits = 0) override {
        if (piece) {if (run) *run = length - offset; return piece->pa + offset;}      // wired from the start
        const uint64_t n = offset / 4096;
        if (!holds || n >= pages.size() || (!known.count(n) && dmashim::fails())) return 0;
        known.insert(n);
        if (run) {
            uint64_t end = n + 1;
            while (end < pages.size() && pages[end] == pages[end - 1] + 4096) ++end;
            *run = end * 4096 - offset;
        }
        return pages[n] + offset % 4096;
    }
    virtual vm_size_t getCapacity() const {return length;}
    virtual void *getBytesNoCopy() {
        if (piece) return reinterpret_cast<void *>(kernelAddress);
        return view.empty() ? nullptr : view.data();
    }
    // The physical page behind a word of the kernel's mapping, for cleanTable().
    bool publish(const uint64_t *entries, uint64_t bytes) {
        if (view.empty() || entries < view.data() || entries >= view.data() + view.size()) return false;
        const uint64_t from = uint64_t(entries - view.data()), to = from + bytes / 8;
        for (uint64_t i = from; i < to; ++i) {
            auto &page = dmashim::smmu.dram[pages[i / 512]];
            page.resize(512, ~0ull);
            page[i % 512] = view[i];
        }
        return true;
    }
    void free() override {
        if (holds) drop();
        if (piece) {dmashim::pieceBytes -= length; piece->unwire();}
        delete this;
    }
};

// A descriptor over the kernel addresses of contiguous pieces: it finds their objects now, and the addresses may go.
class KernelRanges : public IOMemoryDescriptor {
public:
    std::vector<std::shared_ptr<PieceObject>> objects;
    uint64_t length = 0;
    bool prepared = false;
    KernelRanges() {++dmashim::sources;}
    ~KernelRanges() override {dmashim::rule(!prepared, "pieces released prepared"); --dmashim::sources;}
    IOByteCount getLength() const override {return length;}
    IOReturn prepare(IODirection) override {
        if (dmashim::fails()) return kIOReturnNoMemory;
        for (const auto &object : objects) {dmashim::rule(object->wires > 0, "wires pages that are gone"); object->wire();}
        prepared = true;
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection) override {
        dmashim::rule(prepared, "bad complete");
        if (dmashim::atComplete) dmashim::atComplete();
        for (const auto &object : objects) object->unwire();
        prepared = false;
        return kIOReturnSuccess;
    }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits = 0) override {
        dmashim::rule(!dmashim::pinned && !dmashim::lockHeld, "a descriptor is asked under a lock");
        if (!prepared || offset >= length) return 0;
        const PieceObject &object = *objects[offset / objects[0]->bytes];
        if (segment) *segment = object.bytes - offset % object.bytes;
        return object.pa + offset % object.bytes;
    }
};
inline IOMemoryDescriptor *IOMemoryDescriptor::withAddressRanges(IOAddressRange *ranges, UInt32 count, IOOptionBits options, task_t task) {
    dmashim::rule(count && task == kernel_task && (options & kIOMemoryPersistent) && (options & 3) == 3, "bad kernel ranges");
    if (dmashim::fails()) return nullptr;
    // memoryReferenceCreate() joins ranges whose addresses follow each other and asks for one memory entry over them. XNU's map
    // lock panics when that covers two slots of a guard object chunk (!vmrl_is_kernel_pmap, vm_map_lock.c).
    for (UInt32 i = 1; i < count; ++i)
        dmashim::rule(ranges[i - 1].address + ranges[i - 1].length != ranges[i].address, "panic: a joined range over two allocations");
    auto *md = new KernelRanges;
    for (UInt32 i = 0; i < count; ++i)
        for (IOBufferMemoryDescriptor *from : dmashim::objects)
            if (from->piece && uintptr_t(from->getBytesNoCopy()) == ranges[i].address && from->getLength() == ranges[i].length) {
                md->objects.push_back(from->piece);
                md->length += ranges[i].length;
            }
    dmashim::rule(md->objects.size() == count, "a range that is no piece");
    return md;
}

class IOSubMemoryDescriptor : public IOMemoryDescriptor {
    IOMemoryDescriptor *parent;
    uint64_t start, length;
public:
    IOSubMemoryDescriptor(IOMemoryDescriptor *of, uint64_t from, uint64_t bytes) : parent(of), start(from), length(bytes) {of->retain();}
    static IOSubMemoryDescriptor *withSubRange(IOMemoryDescriptor *of, uint64_t from, uint64_t bytes, IODirection) {
        return dmashim::fails() ? nullptr : new IOSubMemoryDescriptor(of, from, bytes);
    }
    IOByteCount getLength() const override {return length;}
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits = 0) override {
        return parent->getPhysicalSegment(start + offset, segment);
    }
    void free() override {parent->release(); delete this;}
};
class IOMultiMemoryDescriptor : public IOMemoryDescriptor {
    std::vector<IOMemoryDescriptor *> parts;
public:
    static void *operator new(size_t bytes) noexcept {return dmashim::fails() ? nullptr : ::operator new(bytes, std::nothrow);}
    static void operator delete(void *object) {::operator delete(object);}
    bool initWithDescriptors(IOMemoryDescriptor **list, UInt32 count, IODirection, bool) {
        for (UInt32 i = 0; i < count; ++i) {parts.push_back(list[i]); list[i]->retain();}
        for (const IOMemoryDescriptor *part : parts) if (part->pageable() != parts[0]->pageable()) return false;
        return !dmashim::fails();
    }
    IOByteCount getLength() const override {
        IOByteCount all = 0;
        for (const IOMemoryDescriptor *part : parts) all += part->getLength();
        return all;
    }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits = 0) override {
        for (IOMemoryDescriptor *part : parts) {
            if (offset < part->getLength()) return part->getPhysicalSegment(offset, segment);
            offset -= part->getLength();
        }
        return 0;
    }
    void free() override {
        for (IOMemoryDescriptor *part : parts) part->release();
        delete this;
    }
};
inline void *dmashim_alloc(size_t bytes) {
    dmashim::rule(!dmashim::lockHeld && !dmashim::searchHeld, "allocates with a lock held");
    if (dmashim::fails()) return nullptr;
    ++dmashim::allocations;
    return calloc(1, bytes);
}
#define IOMallocType(type) dmashim_alloc(sizeof(type))
#define IOFreeType(object, type) do {type *&erased = object; --dmashim::allocations; ::free(erased); erased = nullptr;} while (0)
#define IONew(type, count) static_cast<type *>(dmashim_alloc((count) * sizeof(type)))
#define IODelete(object, type, count) do {--dmashim::allocations; ::free(object); object = nullptr;} while (0)
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, super)

// ---- the hardware half of PianoFastrpcDma.cpp ----
struct SmmuIo {
    uint32_t rd(uint32_t off) {
        dmashim::rule(dmashim::lockHeld, "an SMMU read without the lock");
        return dmashim::smmu.rd(off);
    }
    void wr(uint32_t off, uint32_t v) {
        dmashim::rule(dmashim::lockHeld, "an SMMU write without the lock");
        dmashim::smmu.wr(off, v);
    }
    bool idle(uint32_t off) {return dmashim::smmu.idle(off);}
};
inline uint64_t uptimeUs() {return dmashim::now;}
inline bool mapSmmu(uint64_t) {return !dmashim::fails();}
inline void cleanTable(const uint64_t *entries, uint64_t bytes) {
    for (IOBufferMemoryDescriptor *memory : dmashim::objects) if (memory->publish(entries, bytes)) return;
    dmashim::rule(false, "cleanTable() on something that is no table");
}
#endif
