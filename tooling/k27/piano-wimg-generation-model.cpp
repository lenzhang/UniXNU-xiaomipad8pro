// SPDX-License-Identifier: GPL-2.0-or-later
// The host half of test-piano-wimg-generation.py: k27 0174's functions, cut from the patched XNU tree into gen.inc files, over a model of
// what they stand on (VM objects and their lock, pages, UPLs, the pmap's attribute table, the CPU caches), with PianoDpu's epoch
// (DpuClean.h) on top. Not compiled by itself.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "DpuClean.h"

#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::fflush(stdout); std::_Exit(1); } } while (0)

// ------------------------------------------------------------------------------------------------ what the kernel code stands on
#define assert(x) CHECK(x)
#define TRUE 1
#define FALSE 0
#define MACRO_BEGIN do {
#define MACRO_END } while (0)
typedef int boolean_t;
typedef uint32_t ppnum_t;
typedef unsigned int UInt;
typedef uint32_t UInt32;
typedef uint64_t vm_address_t;

#define MO_relaxed __ATOMIC_RELAXED
#define MO_acquire __ATOMIC_ACQUIRE
#define MO_release __ATOMIC_RELEASE
#define os_atomic_load(p, m) __atomic_load_n(p, MO_##m)
#define os_atomic_store(p, v, m) __atomic_store_n(p, v, MO_##m)
#define os_atomic_inc(p, m) __atomic_add_fetch(p, 1, MO_##m)
#define os_atomic_thread_fence(m) std::atomic_thread_fence(std::memory_order_##m)

#include "wimg.inc"   // the VM_WIMG_* values and HAS_DEFAULT_CACHEABILITY of osfmk/vm/memory_types.h and osfmk/arm64

// The machine: the attribute of each physical page, and whether the CPU caches hold a line of it that memory does not have.
constexpr unsigned kPhysPages = 4096;
struct Physical {
  std::atomic<uint8_t> attribute{VM_WIMG_DEFAULT};
  std::atomic<bool> dirty{false};
};
static Physical phys[kPhysPages];
static bool cacheable(ppnum_t pn) { return phys[pn].attribute.load(std::memory_order_acquire) != VM_WIMG_WCOMB; }

struct vm_page {
  ppnum_t pn;
};
typedef vm_page *vm_page_t;
#define VM_PAGE_GET_PHYS_PAGE(m) ((m)->pn)

struct vm_object {
  std::mutex lock;
  bool locked = false;
  std::vector<vm_page_t> memq;
  uint8_t wimg_bits = VM_WIMG_USE_DEFAULT;
  uint32_t set_cache_attr = FALSE;
  uint32_t activity_in_progress = 0;
  bool kernel = false;
  bool transposed = false;
  bool private_ = false;   // a device pager's: its pages are private ones, a second name for physical pages
  uint64_t wimg_generation = 0;
};
typedef vm_object *vm_object_t;
static void vm_object_lock(vm_object_t o) { o->lock.lock(); o->locked = true; }
static void vm_object_unlock(vm_object_t o) { o->locked = false; o->lock.unlock(); }
#define vm_object_lock_assert_exclusive(o) CHECK((o)->locked)
#define vm_object_paging_only_wait(o, i) vm_object_lock_assert_exclusive(o)
#define is_kernel_object(o) ((o)->kernel)
unsigned int vm_object_change_wimg_mode_count = 0;

struct upl_page_info { ppnum_t phys_addr; };
typedef upl_page_info upl_page_info_t;
typedef upl_page_info_t *upl_page_info_array_t;
struct upl {
  vm_object_t map_object;
  int flags;
  std::vector<upl_page_info_t> list;
};
typedef upl *upl_t;

enum { UNIFIED_PAGE_LIST_TYPE_UPL_ARRAY, UNIFIED_PAGE_LIST_TYPE_VM_PAGE_OBJ_Q };
struct unified_page_list_t {
  union {
    struct {
      upl_page_info_array_t upl_info;
      unsigned int upl_size;
    } upl;
    void *pageq;
  };
  uint8_t type;
};

// The two writers of pp_attr_table. The per-page one cleans the page when it leaves copyback; the batch over a UPL's array does not
// (osfmk/arm/pmap/pmap.c, pmap_batch_set_cache_attributes and pmap_set_cache_attributes_priv).
static void (*onAttribute)() = nullptr;   // after each page: another CPU
static void setAttribute(ppnum_t pn, unsigned attr, bool sync)
{
  attr = attr & VM_WIMG_USE_DEFAULT || !attr ? unsigned(VM_WIMG_DEFAULT) : attr & VM_WIMG_MASK;
  phys[pn].attribute.store(uint8_t(attr), std::memory_order_relaxed);
  if (onAttribute) onAttribute();
  if (sync && attr == VM_WIMG_WCOMB) phys[pn].dirty = false;
}
static void pmap_set_cache_attributes(ppnum_t pn, unsigned attr) { setAttribute(pn, attr, true); }
static void pmap_batch_set_cache_attributes(const unified_page_list_t *list, unsigned attr)
{
  if (list->type == UNIFIED_PAGE_LIST_TYPE_UPL_ARRAY) {
    for (unsigned i = 0; i < list->upl.upl_size; ++i) setAttribute(list->upl.upl_info[i].phys_addr, attr, false);
  } else {
    for (vm_page_t m : *static_cast<std::vector<vm_page_t> *>(list->pageq)) setAttribute(m->pn, attr, true);
  }
}

// ---------------------------------------------------------------------------------------------------- the kernel's code, as patched
#define private private_   // the field's name in the kernel, which C++ keeps for itself
#include "generation.inc"   // vm_object_internal.h: next, arm, update_begin, update_end; vm_object.c: the counter
#undef private
#include "pageout.inc"      // vm_pageout.c: vm_object_set_pmap_cache_attr, upl_get_wimg_generation
#include "object.inc"       // vm_object.c: vm_object_change_wimg_mode

enum { VMPI_NONE = 0, VMPI_BATCH_PMAP_OP = 4 };
static void insertPage(vm_page_t mem, vm_object_t object, int flags)   // vm_page_insert_internal
{
  vm_object_lock_assert_exclusive(object);
  unsigned int cache_attr;
#include "insert.inc"
  object->memq.push_back(mem);
}
static void removePage(vm_page_t mem, vm_object_t m_object)   // vm_page_remove
{
  vm_object_lock_assert_exclusive(m_object);
  m_object->memq.erase(std::find(m_object->memq.begin(), m_object->memq.end(), mem));
#include "remove.inc"
}
static void vm_object_transpose(vm_object_t object1, vm_object_t object2)
{
#include "transpose-begin.inc"
  std::vector<vm_page_t> one = object1->memq, two = object2->memq;
  for (vm_page_t m : one) removePage(m, object1);
  for (vm_page_t m : two) removePage(m, object2);
  for (vm_page_t m : two) insertPage(m, object1, VMPI_NONE);
  for (vm_page_t m : one) insertPage(m, object2, VMPI_NONE);
  std::swap(object1->wimg_bits, object2->wimg_bits);
  std::swap(object1->set_cache_attr, object2->set_cache_attr);
#include "transpose-end.inc"
}
// The pages change objects, and of all UPLs of the two objects only these two learn it.
static void upl_transpose(upl_t upl1, upl_t upl2)
{
  vm_object_t object1 = upl1->map_object, object2 = upl2->map_object;
  vm_object_lock(object1);
  vm_object_lock(object2);
  vm_object_transpose(object1, object2);
  vm_object_unlock(object2);
  vm_object_unlock(object1);
#include "repoint.inc"
}
// vm_object_iopl_request over pages [first, first + count) of the object, `fresh` of them not resident yet (inserted with the batch
// flag, their attribute set together at the end).
static upl_t wire(vm_object_t object, size_t first, size_t count, std::vector<vm_page_t> fresh = {})
{
  upl_t upl = new struct upl{object, UPL_IO_WIRE, {}};
  vm_object_lock(object);
  ++object->activity_in_progress;
  const boolean_t set_cache_attr_needed = !fresh.empty() && !HAS_DEFAULT_CACHEABILITY(object->wimg_bits & VM_WIMG_MASK);
  for (vm_page_t m : fresh) insertPage(m, object, VMPI_BATCH_PMAP_OP);
  CHECK(first + count <= object->memq.size());
  for (size_t i = 0; i < count; ++i) upl->list.push_back({object->memq[first + i]->pn});
  upl_page_info_array_t user_page_list = upl->list.data();
  const unsigned size_in_pages = unsigned(count);
#include "finish.inc"
  vm_object_unlock(object);
  return upl;
}
static void unwire(upl_t upl)
{
  vm_object_lock(upl->map_object);
  CHECK(upl->map_object->activity_in_progress);
  --upl->map_object->activity_in_progress;
  vm_object_unlock(upl->map_object);
  delete upl;
}

// The descriptors.
struct MixedData {
  std::vector<uint64_t> bytes;
  size_t length = 0;
  const void *getBytes() const { return bytes.data(); }
  size_t getLength() const { return length; }
};
class IOMapper;
class IOMemoryDescriptor {
 public:
  virtual ~IOMemoryDescriptor() = default;
  uint64_t getWimgGeneration(void);
};
class IOGeneralMemoryDescriptor : public IOMemoryDescriptor {
 public:
  unsigned _wireCount = 0;
  MixedData *_memoryEntries = nullptr;
  uint64_t getWimgGeneration(void);
  void prepare(const std::vector<upl_t> &upls);
  void complete();
};
class IOSubMemoryDescriptor : public IOMemoryDescriptor {
 public:
  IOMemoryDescriptor *_parent = nullptr;
  uint64_t getWimgGeneration(void);
};
class IOMultiMemoryDescriptor : public IOMemoryDescriptor {
 public:
  IOMemoryDescriptor **_descriptors = nullptr;
  UInt32 _descriptorsCount = 0;
  uint64_t getWimgGeneration(void);
};
class IOOtherMemoryDescriptor : public IOMemoryDescriptor {};   // IOInterleavedMemoryDescriptor and whatever else there is
#define OSDynamicCast(type, p) dynamic_cast<type *>(p)
#include "descriptor.inc"   // IOMemoryDescriptor.cpp: ioPLBlock, ioGMDData and their macros, the accessors and the KPI; Sub and Multi

void IOGeneralMemoryDescriptor::prepare(const std::vector<upl_t> &upls)
{
  if (_wireCount++) return;
  constexpr unsigned pages = 3;   // some page list before the IOPLs
  const size_t bytes = offsetof(ioGMDData, fPageList) + pages * sizeof(upl_page_info_t);
  const size_t at = (bytes + sizeof(upl_t) - 1) / sizeof(upl_t) * sizeof(upl_t);
  _memoryEntries = new MixedData;
  _memoryEntries->bytes.assign((at + upls.size() * sizeof(ioPLBlock)) / 8 + 1, 0);
  ioGMDData *data = getDataP(_memoryEntries);
  data->fPageCnt = unsigned((at - offsetof(ioGMDData, fPageList)) / sizeof(upl_page_info_t));
  CHECK(reinterpret_cast<char *>(getIOPLList(data)) == reinterpret_cast<char *>(data) + at);
  for (size_t i = 0; i < upls.size(); ++i) getIOPLList(data)[i].fIOPL = upls[i];
  _memoryEntries->length = at + upls.size() * sizeof(ioPLBlock);
  CHECK(getNumIOPL(_memoryEntries, data) == upls.size());
}
void IOGeneralMemoryDescriptor::complete()
{
  CHECK(_wireCount);
  if (--_wireCount) return;
  ioGMDData *data = getDataP(_memoryEntries);
  for (UInt i = 0; i < getNumIOPL(_memoryEntries, data); ++i)
    if (upl_t upl = getIOPLList(data)[i].fIOPL) unwire(upl);
  delete _memoryEntries;
  _memoryEntries = nullptr;
}

// ----------------------------------------------------------------------------------------------------------------- PianoDpu's side
using namespace pianodpu::flip;
struct Window {
  IOMemoryDescriptor *memory;
  std::vector<ppnum_t> pages;
  CleanEpoch epoch{};
  unsigned walks = 0, wholes = 0, ranges = 0, barriers = 0;
  size_t rangePages = 0;

  CleanEpoch::Action flip()
  {
    const uint64_t generation = piano_memory_wimg_generation(memory);
    return epoch.prepare(cleanEligibility(true, kSurfaceWriteCombined, generation), generation,
        [&] {
          ++walks;
          return cachePages(unsigned(pages.size()), [&](unsigned i) { return pages[i]; },
                            [](ppnum_t pn, unsigned &attr) { attr = phys[pn].attribute.load(std::memory_order_relaxed); return true; },
                            VM_WIMG_MASK, VM_WIMG_WCOMB).allWriteCombined();
        },
        [&](bool whole) {
          ++(whole ? wholes : ranges);
          for (ppnum_t pn : pages) phys[pn].dirty = false;
          return true;
        },
        [&] { ++barriers; }).action;
  }
  // What the DPU would read is what the CPU wrote.
  bool coherent() const
  {
    return std::none_of(pages.begin(), pages.end(), [](ppnum_t pn) { return phys[pn].dirty.load(); });
  }
};
// A frame a CPU draws: a line of each page, in the cache or, through a write-combined mapping, in memory.
static void draw(const std::vector<ppnum_t> &pages)
{
  for (ppnum_t pn : pages)
    if (cacheable(pn)) phys[pn].dirty.store(true);
}

struct Pages {
  std::vector<vm_page> storage;
  explicit Pages(ppnum_t base, size_t n) { for (size_t i = 0; i < n; ++i) storage.push_back({ppnum_t(base + i)}); }
  std::vector<vm_page_t> all() { std::vector<vm_page_t> v; for (auto &m : storage) v.push_back(&m); return v; }
};
static std::vector<ppnum_t> numbers(const upl_t upl)
{
  std::vector<ppnum_t> v;
  for (const auto &p : upl->list) v.push_back(p.phys_addr);
  return v;
}

// A surface: a write-combined object of 64 pages, the first 48 of them wired for the window.
struct Surface {
  Pages pages;
  vm_object object;
  IOGeneralMemoryDescriptor memory;
  Window window{&memory, {}};
  explicit Surface(ppnum_t base, uint8_t mode = VM_WIMG_WCOMB) : pages(base, 64)
  {
    for (auto &m : pages.storage) { phys[m.pn].attribute = VM_WIMG_DEFAULT; phys[m.pn].dirty = false; }
    vm_object_lock(&object);
    vm_object_change_wimg_mode(&object, mode);
    vm_object_unlock(&object);
    CHECK(object.wimg_generation == 0);
    upl_t upl = wire(&object, 0, 48, pages.all());
    window.pages = numbers(upl);
    memory.prepare({upl});
  }
  ~Surface() { memory.complete(); CHECK(!object.activity_in_progress); }
  void rewrite(uint8_t mode)
  {
    vm_object_lock(&object);
    vm_object_change_wimg_mode(&object, mode);
    vm_object_unlock(&object);
  }
  // n frames, each drawn by a CPU and flipped.
  void frames(unsigned n)
  {
    for (unsigned i = 0; i < n; ++i) {
      draw(window.pages);
      window.flip();
      CHECK(window.coherent());
    }
  }
};

static void testUnchanged()
{
  Surface s(0);
  CHECK(s.object.wimg_generation && !s.object.set_cache_attr == false);
  s.frames(1000);
  CHECK(s.window.walks == 1 && s.window.wholes == 1 && s.window.barriers == 999 && !s.window.ranges);
}

// Each writer of the VM: exactly one walk and one whole-backing clean at the next flip, however many pages it changed.
static void testWriters()
{
  Surface s(0);
  s.frames(3);
  unsigned expected = 1;
  const auto once = [&](unsigned rangeFrames) {
    const uint64_t before = s.window.epoch.generation;
    const unsigned ranges = s.window.ranges;
    s.frames(5);
    ++expected;
    CHECK(s.window.walks == expected && s.window.wholes == expected && s.window.ranges == ranges + rangeFrames);
    CHECK(s.object.wimg_generation > before && s.window.epoch.generation == s.object.wimg_generation);
  };

  s.rewrite(VM_WIMG_DEFAULT);   // the object rewritten to copyback: every frame is cleaned from now on
  once(4);
  s.rewrite(VM_WIMG_WCOMB);
  once(0);
  s.rewrite(VM_WIMG_DEFAULT);   // there and back between two flips
  draw(s.window.pages);
  s.rewrite(VM_WIMG_WCOMB);
  once(0);

  Pages more(100, 16);
  vm_object_lock(&s.object);    // the per-page setter: a page put into the object, and one taken out of it
  insertPage(&more.storage[0], &s.object, VMPI_NONE);
  vm_object_unlock(&s.object);
  CHECK(!cacheable(100));
  once(0);
  vm_object_lock(&s.object);
  removePage(&more.storage[0], &s.object);
  vm_object_unlock(&s.object);
  CHECK(cacheable(100));
  once(0);

  // The UPL's batch: another request wires pages that were not resident. The insert itself changes no attribute and no generation.
  const uint64_t generation = s.object.wimg_generation;
  vm_object_lock(&s.object);
  insertPage(&more.storage[15], &s.object, VMPI_BATCH_PMAP_OP);
  CHECK(s.object.wimg_generation == generation && cacheable(115));
  s.object.memq.pop_back();
  vm_object_unlock(&s.object);
  std::vector<vm_page_t> fresh;
  for (unsigned i = 1; i < 9; ++i) fresh.push_back(&more.storage[i]);
  upl_t upl = wire(&s.object, 64, 8, fresh);
  CHECK(!cacheable(101) && !cacheable(108));
  once(0);
  unwire(upl);
  s.frames(3);
  CHECK(s.window.walks == expected);   // giving it back changes nothing
}

// IOMemoryMap::redirect to another memory: two UPLs over the whole of two objects, and the exchange of what the objects hold.
static void redirect(vm_object_t a, vm_object_t b)
{
  upl_t one = wire(a, 0, a->memq.size()), two = wire(b, 0, b->memq.size());
  upl_transpose(one, two);
  CHECK(one->map_object == b && two->map_object == a);
  unwire(one);
  unwire(two);
}

// Three UPLs and two changes: the window's own UPL keeps naming the object its pages left. The exchange is the first change; the second
// is made to the pages through the object they are in now, by each of the writers. Every frame a CPU drew has to reach memory.
static void testTransposed()
{
  Surface s(0), t(200);
  s.frames(3);
  t.frames(3);
  CHECK(s.window.walks == 1 && s.window.barriers == 2 && t.window.walks == 1 && t.window.barriers == 2);
  const std::vector<ppnum_t> pages = s.window.pages;

  redirect(&s.object, &t.object);
  CHECK(t.object.memq[0]->pn == pages[0] && s.object.memq[0]->pn == t.window.pages[0]);   // the wired pages are in the other object
  for (unsigned round = 0; round < 3; ++round) {
    s.frames(2);
    t.frames(2);
    t.rewrite(VM_WIMG_DEFAULT);   // the pages of s, through the object that holds them (its own again in the last round)
    CHECK(cacheable(round < 2 ? pages[0] : t.window.pages[0]));
    s.frames(3);
    t.rewrite(VM_WIMG_WCOMB);
    s.frames(3);
    s.rewrite(VM_WIMG_DEFAULT);   // and those of t
    t.frames(3);
    s.rewrite(VM_WIMG_WCOMB);
    t.frames(3);
    // Another device that wires the objects now gets no value either: it would be one for the wrong pages of the older UPLs.
    IOGeneralMemoryDescriptor import;
    import.prepare({wire(&s.object, 0, 48), wire(&t.object, 0, 48)});
    s.frames(3);
    t.rewrite(VM_WIMG_DEFAULT);
    s.frames(2);
    t.frames(2);
    s.rewrite(VM_WIMG_DEFAULT);
    s.frames(2);
    t.frames(2);
    CHECK(!piano_memory_wimg_generation(&import) && !s.object.wimg_generation && !t.object.wimg_generation);
    import.complete();
    if (round == 1) redirect(&s.object, &t.object);   // and back again
  }
  CHECK(s.window.walks == 1 && s.window.wholes == 1 && s.window.barriers == 2 && s.window.ranges > 20);   // a flip cleans its rows

  // A third object: the pages of the window's UPL are now two exchanges away from the object it names.
  Surface u(400);
  u.frames(2);
  redirect(&t.object, &u.object);
  for (Surface *owner : {&s, &t, &u}) {
    owner->rewrite(VM_WIMG_DEFAULT);
    for (Surface *shown : {&s, &t, &u}) shown->frames(2);
    owner->rewrite(VM_WIMG_WCOMB);
    for (Surface *shown : {&s, &t, &u}) shown->frames(2);
  }

  // A surface that was never exchanged keeps its epoch through all of it.
  Surface v(600);
  v.frames(100);
  redirect(&s.object, &t.object);
  v.frames(100);
  CHECK(v.window.walks == 1 && v.window.wholes == 1 && v.window.barriers == 199 && !v.window.ranges);
}

// A mapping of physical ranges (a device pager): its object holds private pages, which name the pages of the surface a second time. A
// memory made over that mapping gets no value, for the changes are made to the surface's object.
static void testPrivatePages()
{
  Surface s(0);
  Pages alias(0, 48);
  vm_object pager;
  pager.private_ = true;
  pager.wimg_bits = VM_WIMG_WCOMB;
  vm_object_lock(&pager);
  for (auto *m : alias.all()) insertPage(m, &pager, VMPI_NONE);
  vm_object_unlock(&pager);
  IOGeneralMemoryDescriptor over;
  over.prepare({wire(&pager, 0, 48)});
  Window window{&over, s.window.pages};
  for (auto mode : {VM_WIMG_WCOMB, VM_WIMG_DEFAULT, VM_WIMG_WCOMB, VM_WIMG_DEFAULT}) {
    s.rewrite(uint8_t(mode));
    for (int i = 0; i < 3; ++i) {
      draw(window.pages);
      window.flip();
      CHECK(window.coherent());
    }
  }
  CHECK(!pager.wimg_generation && !window.walks && window.ranges == 12);
  over.complete();
}

// Objects no device uses are not armed: nothing is published for them and no value is spent.
static void testUnarmed()
{
  Pages pages(0, 8);
  vm_object object;
  const uint64_t last = vm_object_wimg_generation_last;
  vm_object_lock(&object);
  for (auto mode : {VM_WIMG_WCOMB, VM_WIMG_DEFAULT, VM_WIMG_WCOMB}) {
    for (auto *m : pages.all()) insertPage(m, &object, VMPI_NONE);
    vm_object_change_wimg_mode(&object, uint8_t(mode));
    for (auto *m : pages.all()) removePage(m, &object);
  }
  vm_object_unlock(&object);
  CHECK(object.wimg_generation == 0 && vm_object_wimg_generation_last == last);

  vm_object kernel;   // the kernel object: its lock is only held shared there
  kernel.kernel = true;
  vm_object_lock(&kernel);
  for (auto *m : pages.all()) insertPage(m, &kernel, VMPI_NONE);
  vm_object_unlock(&kernel);
  upl_t upl = wire(&kernel, 0, 8);
  CHECK(kernel.wimg_generation == 0 && upl_get_wimg_generation(upl) == 0);
  unwire(upl);
}

// The surface imported by the GPU: another descriptor over the same object. Its prepare and complete change no attribute (every page is
// resident), so the window keeps its epoch; a change is seen through both.
static void testImported()
{
  Surface s(0);
  s.frames(3);
  const uint64_t generation = s.object.wimg_generation;
  for (int i = 0; i < 10; ++i) {
    IOGeneralMemoryDescriptor import;
    import.prepare({wire(&s.object, 0, 48)});
    CHECK(import.getWimgGeneration() == generation && s.memory.getWimgGeneration() == generation);
    Window gpu{&import, s.window.pages};
    CHECK(gpu.flip() == CleanEpoch::Action::initialized && gpu.flip() == CleanEpoch::Action::skipped);
    s.frames(1);
    import.complete();
    CHECK(piano_memory_wimg_generation(&import) == 0);
    s.frames(1);
  }
  CHECK(s.window.walks == 1 && s.window.wholes == 1);
  IOGeneralMemoryDescriptor import;
  import.prepare({wire(&s.object, 0, 48)});
  s.rewrite(VM_WIMG_DEFAULT);
  s.rewrite(VM_WIMG_WCOMB);
  CHECK(import.getWimgGeneration() == s.object.wimg_generation && s.object.wimg_generation != generation);
  s.frames(3);
  CHECK(s.window.walks == 2 && s.window.wholes == 2);
  import.complete();
}

// An object freed and another one made at its address: it starts without a value (vm_object_template) and gets one nobody has.
static void testReuse()
{
  std::vector<uint64_t> seen;
  CleanEpoch stale;
  alignas(Surface) static uint8_t storage[sizeof(Surface)];
  for (int i = 0; i < 50; ++i) {
    auto *s = new (storage) Surface(0, i & 1 ? VM_WIMG_DEFAULT : VM_WIMG_WCOMB);
    CHECK(std::find(seen.begin(), seen.end(), s->object.wimg_generation) == seen.end());
    seen.push_back(s->object.wimg_generation);
    s->window.epoch = stale;   // a window that forgot to forget still looks again
    s->frames(2);
    CHECK(s->window.walks == 1 && s->window.wholes == 1);
    stale = s->window.epoch;
    s->~Surface();
  }
}

static void testDescriptors()
{
  Surface s(0), t(200);
  CHECK(piano_memory_wimg_generation(nullptr) == 0);
  IOGeneralMemoryDescriptor empty;
  CHECK(piano_memory_wimg_generation(&empty) == 0);
  empty.prepare({});
  CHECK(piano_memory_wimg_generation(&empty) == 0);
  empty.complete();
  IOOtherMemoryDescriptor unknown;
  CHECK(piano_memory_wimg_generation(&unknown) == 0);

  // More than one IOPL (a memory above the size of one UPL, or of two objects): any change changes the value.
  IOGeneralMemoryDescriptor both;
  both.prepare({wire(&s.object, 0, 8), wire(&t.object, 0, 8), wire(&s.object, 8, 8)});
  IOSubMemoryDescriptor sub;
  sub._parent = &both;
  IOMemoryDescriptor *parts[] = {&s.memory, &sub, &t.memory};
  IOMultiMemoryDescriptor multi;
  multi._descriptors = parts;
  multi._descriptorsCount = 3;
  uint64_t last = 0;
  for (int i = 0; i < 6; ++i) {
    const uint64_t now = piano_memory_wimg_generation(&both);
    CHECK(now && now != last && now == std::max(s.object.wimg_generation, t.object.wimg_generation));
    CHECK(piano_memory_wimg_generation(&sub) == now && piano_memory_wimg_generation(&multi) == now);
    last = now;
    (i & 1 ? s : t).rewrite(i & 2 ? VM_WIMG_DEFAULT : VM_WIMG_WCOMB);
  }

  // One object being changed leaves all of them without an answer.
  vm_object_lock(&t.object);
  const bool armed = vm_object_wimg_update_begin(&t.object);
  CHECK(armed && !piano_memory_wimg_generation(&both) && !piano_memory_wimg_generation(&sub) && !piano_memory_wimg_generation(&multi));
  CHECK(piano_memory_wimg_generation(&s.memory) == s.object.wimg_generation);
  CHECK(!vm_object_wimg_update_begin(&t.object));   // nested in the first: only the outer end publishes
  vm_object_wimg_update_end(&t.object, false);
  CHECK(!t.object.wimg_generation);
  vm_object_wimg_update_end(&t.object, armed);
  vm_object_unlock(&t.object);
  CHECK(piano_memory_wimg_generation(&multi) == t.object.wimg_generation);
  parts[1] = &unknown;
  CHECK(!piano_memory_wimg_generation(&multi));
  multi._descriptorsCount = 0;
  CHECK(!piano_memory_wimg_generation(&multi));

  // UPLs that hold nothing: none, a vector of others, one that is not wired for I/O.
  for (int flags : {UPL_IO_WIRE | UPL_VECTOR, 0}) {
    struct upl other{&s.object, flags, {}};
    CHECK(upl_get_wimg_generation(&other) == 0);
  }
  struct upl vector{nullptr, UPL_IO_WIRE | UPL_VECTOR, {}};
  CHECK(upl_get_wimg_generation(&vector) == 0 && upl_get_wimg_generation(nullptr) == 0);
  IOGeneralMemoryDescriptor fixed;   // the kernel's own text: its IOPL has no UPL
  fixed.prepare({nullptr});
  CHECK(piano_memory_wimg_generation(&fixed) == 0);
  fixed.complete();
  both.complete();
}

// A flip at every point inside a change: after each page a CPU draws and the DPU is given the frame.
static Surface *probed;
static void testInsideChange()
{
  Surface s(0);
  s.frames(2);
  probed = &s;
  static unsigned probes;
  probes = 0;
  for (auto mode : {VM_WIMG_DEFAULT, VM_WIMG_WCOMB, VM_WIMG_DEFAULT, VM_WIMG_WCOMB}) {
    onAttribute = [] {
      ++probes;
      probed->frames(1);
      CHECK(!probed->window.epoch.known());   // no answer while it changes: this frame's range, nothing kept
    };
    s.rewrite(uint8_t(mode));
    onAttribute = nullptr;
    s.frames(3);
  }
  CHECK(probes == 4 * 64 && s.window.walks == 5 && s.window.wholes == 5);
}

// The same with threads: one that draws and flips, one that changes attributes with each of the writers.
static void testConcurrent()
{
  Surface s(0);
  Pages more(100, 8);
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> frames{0};
  std::thread writer([&] {
    for (unsigned round = 0; round < 4000; ++round) {
      switch (round % 4) {
        case 0: s.rewrite(VM_WIMG_DEFAULT); break;
        case 1: s.rewrite(VM_WIMG_WCOMB); break;
        case 2: {
          std::vector<vm_page_t> fresh = more.all();
          upl_t upl = wire(&s.object, 64, 8, fresh);
          unwire(upl);
          break;
        }
        case 3:
          vm_object_lock(&s.object);
          for (auto *m : more.all()) removePage(m, &s.object);
          vm_object_unlock(&s.object);
          break;
      }
      for (const uint64_t from = frames; frames < from + round % 3;) std::this_thread::yield();
    }
    stop = true;
  });
  while (!stop) {
    s.frames(1);
    ++frames;
  }
  writer.join();
  const unsigned walks = s.window.walks;
  s.frames(4);
  CHECK(s.window.walks <= walks + 1 && s.window.epoch.known() && s.window.barriers);
  std::printf("concurrent: %llu frames, %u walks, %u whole cleans, %u range cleans, %u skips\n",
              static_cast<unsigned long long>(frames.load()), s.window.walks, s.window.wholes, s.window.ranges, s.window.barriers);
}

int main()
{
  testUnchanged();
  testWriters();
  testTransposed();
  testPrivatePages();
  testUnarmed();
  testImported();
  testReuse();
  testDescriptors();
  testInsideChange();
  testConcurrent();
  std::puts("k27 0174 WIMG generation: all passed");
}
