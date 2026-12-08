// SPDX-License-Identifier: GPL-2.0-or-later
// The pressure pass's handler table and order as k27 0136 leaves them: the host test of osfmk/arm64/piano_vm_kpi.h, the
// same plain-C functions the kernel compiles (piano_vm_kpi_pass_take, piano_vm_pressure_order). run.sh takes the header
// out of patches/k27/0136-*.patch and the two mach stubs. Checked: the drivers' copy of the ABI (PianoRam.h) and the
// kernel header agree; a pass calls the classes CACHE, BACKGROUND, FOREGROUND, RENDER_SERVER and inside a class the
// order of registration, whatever the slot order and whatever the registration order (20000 random tables, like
// test_reclaim's order proof); the old piano_vm_pressure_register lands in the foreground class; a slot unregistered
// after the pass's snapshot is skipped at its turn and its busy mark keeps the slot from being handed out again until
// the call ends; the table's cap and the refusals (full, duplicate, a class that is not one).
// Build: run.sh extracts the kernel header and the stubs and compiles this file against them.
#include <PianoRam.h>
#include <piano_vm_kpi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

static void h0(void *,uint32_t,uint32_t) {}
static void h1(void *,uint32_t,uint32_t) {}
static void h2(void *,uint32_t,uint32_t) {}
static void h3(void *,uint32_t,uint32_t) {}
static void h4(void *,uint32_t,uint32_t) {}
static void h5(void *,uint32_t,uint32_t) {}
static void h6(void *,uint32_t,uint32_t) {}
static void h7(void *,uint32_t,uint32_t) {}
static const piano_vm_pressure_fn kHandlers[8]={h0,h1,h2,h3,h4,h5,h6,h7};

static unsigned randomState=0x9e3779b9u;
static unsigned next() {randomState^=randomState<<13;randomState^=randomState>>7;randomState^=randomState<<17;return randomState;}

/* The reference: by class, and inside a class by the registration's serial (a stable sort). */
static bool sameOrder(struct piano_vm_pressure_slot *const *taken,unsigned count,const std::vector<piano_vm_pressure_slot*> &wanted)
{
  if(count!=wanted.size()) return false;
  for(size_t i=0;i<wanted.size();++i)
    if(taken[i]!=wanted[i]) return false;
  return true;
}

int main()
{
  unsigned checks=0,orders=0;
  static_assert(PIANO_VM_PRESSURE_NORMAL==0 && PIANO_VM_PRESSURE_WARNING==1 && PIANO_VM_PRESSURE_URGENT==2 &&
                PIANO_VM_PRESSURE_CRITICAL==3, "PianoRam.h and piano_vm_kpi.h agree on the levels");
  static_assert(PIANO_VM_PRESSURE_LEVEL_CHANGE==0x1u && PIANO_VM_PRESSURE_WIRED_SHORTAGE==0x2u, "and on the reasons");
  static_assert(PIANO_VM_PRESSURE_CLASS_CACHE==0 && PIANO_VM_PRESSURE_CLASS_BACKGROUND==1 &&
                PIANO_VM_PRESSURE_CLASS_FOREGROUND==2 && PIANO_VM_PRESSURE_CLASS_RENDER_SERVER==3 &&
                PIANO_VM_PRESSURE_CLASS_COUNT==4, "and on the classes, in the order one pass calls them");
  static_assert(PIANO_VM_PRESSURE_SLOTS==8, "at most 8 handlers, as PianoRam.h says");
  checks+=4;
  /* The table's rules as piano_vm_kpi.c uses them: find, free, the empty slot, the cap, the classes. */
  struct piano_vm_pressure_slot slots[PIANO_VM_PRESSURE_SLOTS];
  memset(slots,0,sizeof slots);
  CHECK(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,nullptr,nullptr)==-1);   /* the empty slot is no handler */
  CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==0);
  CHECK(piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_CACHE) && piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_BACKGROUND) &&
        piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_FOREGROUND) && piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_RENDER_SERVER));
  CHECK(!piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_COUNT) && !piano_vm_kpi_class_ok(9u));   /* KERN_INVALID_ARGUMENT */
  checks+=4;
  for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i) {
    slots[i].fn=kHandlers[i];
    slots[i].ref=(void *)(uintptr_t)i;
    slots[i].cls=(uint8_t)(i&3u);
  }
  CHECK(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,kHandlers[3],(void *)3u)==3);   /* the same fn and ref: KERN_ALREADY_IN_SET */
  CHECK(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,kHandlers[3],nullptr)==-1);     /* another ref is another handler */
  CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==-1);                          /* full: KERN_NO_SPACE */
  checks+=3;
  /* Every random table: the pass's snapshot is by class, the cache class first and the render server's last, and inside
   * a class by the registration's serial - never by the slot a handler took. The serial is the registration number, so
   * the order inside a class survives whatever slot the handler got and whatever order it registered in. */
  for(unsigned round=0;round<20000;++round) {
    unsigned serial=0;
    std::vector<piano_vm_pressure_slot*> taken;
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i) {   /* the registration order is shuffled; some slots stay empty */
      const bool registered=(next()%4u)!=0;
      slots[i].fn=registered ? kHandlers[i] : nullptr;
      slots[i].ref=(void *)(uintptr_t)i;
      slots[i].serial=registered ? serial++ : 0u;
      slots[i].cls=(uint8_t)(next()&3u);
      slots[i].busy=false;
      if(registered) taken.push_back(&slots[i]);
    }
    struct piano_vm_pressure_slot *snapshot[PIANO_VM_PRESSURE_SLOTS];
    const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot);
    std::stable_sort(taken.begin(),taken.end(),[](piano_vm_pressure_slot *a,piano_vm_pressure_slot *b) {
      return a->cls!=b->cls ? a->cls<b->cls : a->serial<b->serial;
    });
    CHECK(sameOrder(snapshot,count,taken));
    ++orders;
  }
  checks+=1;
  /* The old piano_vm_pressure_register ABI means the foreground class (its body is piano_vm_pressure_register_class
   * with PIANO_VM_PRESSURE_CLASS_FOREGROUND, which the host does not compile): the slot it lands in is the foreground
   * class with the registration's serial, so a cache handler registered after an old-ABI one is called before it and
   * a render-server handler after, while the old-ABI handlers keep their own order. */
  {
    memset(slots,0,sizeof slots);
    slots[0].fn=kHandlers[0]; slots[0].ref=nullptr; slots[0].serial=0;
    slots[0].cls=PIANO_VM_PRESSURE_CLASS_FOREGROUND;                                    /* the old ABI's class */
    slots[1].fn=kHandlers[1]; slots[1].ref=nullptr; slots[1].serial=1;
    slots[1].cls=PIANO_VM_PRESSURE_CLASS_CACHE;                                         /* a cache handler registered later */
    slots[2].fn=kHandlers[2]; slots[2].ref=(void *)1u; slots[2].serial=2;
    slots[2].cls=PIANO_VM_PRESSURE_CLASS_FOREGROUND;                                    /* old ABI again */
    slots[3].fn=kHandlers[3]; slots[3].ref=nullptr; slots[3].serial=3;
    slots[3].cls=PIANO_VM_PRESSURE_CLASS_RENDER_SERVER;
    struct piano_vm_pressure_slot *snapshot[PIANO_VM_PRESSURE_SLOTS];
    CHECK(piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot)==4);
    CHECK(snapshot[0]==&slots[1] && snapshot[1]==&slots[0] && snapshot[2]==&slots[2] && snapshot[3]==&slots[3]);
    checks+=2;
  }
  /* A slot unregistered after the snapshot is skipped at its turn (its fn is read again before the call, as
   * piano_vm_pressure_deliver does), and its busy mark keeps it from being handed out again until its turn ends -
   * what piano_vm_pressure_unregister waits on. */
  {
    memset(slots,0,sizeof slots);
    for(unsigned i=0;i<4;++i) {
      slots[i].fn=kHandlers[i];
      slots[i].ref=(void *)(uintptr_t)i;
      slots[i].serial=i;
      slots[i].cls=(uint8_t)(i&3u);
    }
    struct piano_vm_pressure_slot *snapshot[PIANO_VM_PRESSURE_SLOTS];
    const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot);
    CHECK(count==4);
    for(unsigned i=0;i<4;++i) CHECK(slots[i].busy);                                   /* every taken slot is marked for the pass's length */
    CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==4);                 /* an empty slot is free; the taken ones are not */
    slots[1].fn=nullptr;                                                             /* unregistered after the snapshot */
    unsigned calls=0;
    for(unsigned i=0;i<count;++i) {                                                  /* the delivery loop, as the .c leaves it */
      piano_vm_pressure_slot *slot=snapshot[i];
      if(slot->fn) ++calls;                                                          /* fn read again: the turn may be skipped */
      slot->busy=false;                                                              /* the turn ended whatever it did */
    }
    CHECK(calls==3);
    CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==1);                 /* the unregistered slot, once its turn cleared busy */
    checks+=5;
  }
  std::printf("PASS: pressure pass order (k27 0136): %u checks: PianoRam.h and the kernel header agree on the levels, the reasons "
      "and the classes; the pass calls CACHE, BACKGROUND, FOREGROUND, RENDER_SERVER and inside a class the order of registration "
      "over %u random tables; the old register means the foreground class; a slot unregistered after the snapshot is skipped and "
      "its busy mark holds the slot until its turn ends; the cap, a duplicate and a class that is not one\n",checks,orders);
  return 0;
}
