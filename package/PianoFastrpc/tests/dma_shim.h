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
inline bool lockHeld, pinned;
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
inline bool readOnlyRange;                           // the caller's mapping cannot be written
inline uint64_t nextLarge = 0x1000000000;
// Runs of four pages, in no order.
inline std::vector<uint64_t> takePages(uint64_t bytes) {
    std::vector<uint64_t> pages;
    for (uint64_t n = 0; n < bytes / 4096; ++n) {
        if (!(n % 4)) ++nextCluster;
        pages.push_back(0x880000000 + (nextCluster * 40503 % 0x100000) * 16384 + n % 4 * 4096);
        rule(wired.insert(pages.back()).second, "a page has two owners");
    }
    return pages;
}
}  // namespace dmashim

typedef uint64_t IOByteCount, addr64_t, vm_size_t;
typedef uint32_t IODirection;
typedef uint32_t IOOptionBits, IOReturn;
typedef const void *task_t;
struct IOLock {};
enum {kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3, kIOMemoryPageable = 0x400, kIOMemoryMapperNone = 0x800,
      kIOMemoryPersistent = 0x80, kIOMapWriteCombineCache = 0x400000};
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = 0xe00002bd;
inline const int kKernelTask = 0;
inline const task_t kernel_task = &kKernelTask;
inline IOLock *IOLockAlloc() {static IOLock lock; return dmashim::fails() ? nullptr : &lock;}
inline void IOLockLock(IOLock *) {
    dmashim::rule(!dmashim::lockHeld, "the lock is taken twice");
    dmashim::lockHeld = true;
}
inline void IOLockUnlock(IOLock *) {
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

class IOMemoryDescriptor {
public:
    uint64_t address = 0, length = 0;
    IODirection direction = 0;
    bool persistent = false, prepared = false;
    int references = 1;
    std::vector<uint64_t> pages;
    IOMemoryDescriptor() {++dmashim::sources;}
    virtual ~IOMemoryDescriptor() {
        dmashim::rule(!prepared, "imported pages released prepared");
        if (!prepared) drop();
        --dmashim::sources;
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
    bool holds() const {return prepared;}
    static IOMemoryDescriptor *withAddressRange(uint64_t user, uint64_t bytes, IODirection dir, task_t task) {
        if (!user || (user & 4095) || !bytes || (bytes & 4095) || !task) return nullptr;
        if (dmashim::readOnlyRange && (dir & kIODirectionIn)) return nullptr;
        auto *md = new IOMemoryDescriptor;
        md->address = user;
        md->length = bytes;
        md->direction = dir;
        md->persistent = (dir & kIOMemoryPersistent) != 0;
        md->place();
        return md;
    }
    IOReturn prepare(IODirection dir) {
        if (dmashim::fails()) return kIOReturnNoMemory;
        dmashim::rule(!prepared && (dir & 3) == (direction & 3), "bad prepare");
        prepared = true;
        ++dmashim::prepares;
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection dir) {
        dmashim::rule(prepared && (dir & 3) == (direction & 3), "bad complete");
        if (dmashim::atComplete) dmashim::atComplete();
        drop();
        prepared = false;
        ++dmashim::completes;
        return kIOReturnSuccess;
    }
    virtual IOByteCount getLength() const {return length;}
    virtual addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *segment, IOOptionBits) {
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
    void retain() {++references;}
    void release() {
        dmashim::rule(references > 0, "a descriptor is released too often");
        if (!--references) {++dmashim::releases; delete this;}
    }
};

class IOBufferMemoryDescriptor {
    int references = 1;
    bool holds = false;                              // the pages are wired by prepare(), or at once without kIOMemoryPageable
    std::vector<uint64_t> pages;
    std::set<uint64_t> known;                        // pages whose address was given out: it does not change while they are wired
    std::vector<uint64_t> view;                      // the kernel's mapping
    uint64_t length = 0;
public:
    IOBufferMemoryDescriptor() {dmashim::objects.insert(this);}
    virtual ~IOBufferMemoryDescriptor() {dmashim::objects.erase(this);}
    static void *operator new(size_t bytes) noexcept {return dmashim::fails() ? nullptr : ::operator new(bytes, std::nothrow);}
    static void operator delete(void *object) {::operator delete(object);}
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t task, IOOptionBits options, uint64_t bytes, uint64_t align) {
        auto *memory = new IOBufferMemoryDescriptor;
        if (memory && !memory->initWithPhysicalMask(task, options, bytes, align, 0)) {memory->release(); return nullptr;}
        return memory;
    }
    bool initWithPhysicalMask(task_t task, IOOptionBits options, uint64_t bytes, uint64_t, uint64_t mask) {
        dmashim::rule(!mask, "a buffer asks for a physical range");
        if (dmashim::fails()) return false;
        length = bytes;
        if (task) view.assign(bytes / 8, ~0ull);
        pages.resize(bytes / 4096);
        if (!(options & kIOMemoryPageable)) {pages = dmashim::takePages(bytes); holds = true;}
        return true;
    }
    IOReturn prepare() {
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
    IOReturn complete() {drop(); return kIOReturnSuccess;}
    virtual IOByteCount getLength() const {return length;}
    virtual addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *run, IOOptionBits) {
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
    virtual void *getBytesNoCopy() {return view.empty() ? nullptr : view.data();}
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
    void retain() {++references;}
    void release() {if (!--references) free();}
    virtual void free() {
        if (holds) drop();
        delete this;
    }
};
inline void *dmashim_alloc(size_t bytes) {
    dmashim::rule(!dmashim::lockHeld, "allocates with the lock held");
    if (dmashim::fails()) return nullptr;
    ++dmashim::allocations;
    return calloc(1, bytes);
}
#define IOMallocType(type) dmashim_alloc(sizeof(type))
#define IOFreeType(object, type) do {type *&erased = object; --dmashim::allocations; free(erased); erased = nullptr;} while (0)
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
inline bool mapSmmu(uint64_t) {return !dmashim::fails();}
inline void cleanTable(const uint64_t *entries, uint64_t bytes) {
    for (IOBufferMemoryDescriptor *memory : dmashim::objects) if (memory->publish(entries, bytes)) return;
    dmashim::rule(false, "cleanTable() on something that is no table");
}
#endif
