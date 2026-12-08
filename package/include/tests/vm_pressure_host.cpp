// SPDX-License-Identifier: GPL-2.0-or-later
// The pressure pass's handler table, order and pass as k27 0136 and 0139 leave them: the host test of osfmk/arm64/piano_vm_kpi.h,
// the same plain-C functions the kernel compiles (piano_vm_kpi_pass_take, piano_vm_kpi_pass_run, piano_mem_row_line). run.sh takes
// the header out of patches/k27/0136-*.patch with 0139's hunks applied over it, and the two mach stubs.
// Checked (0136): the drivers' copy of the ABI (PianoRam.h) and the kernel header agree; a pass calls the classes CACHE,
// BACKGROUND, FOREGROUND, RENDER_SERVER and inside a class the order of registration, whatever the slot order and whatever the
// registration order (20000 random tables, like test_reclaim's order proof); the old piano_vm_pressure_register lands in the
// foreground class; a slot unregistered after the pass's snapshot is skipped at its turn and its busy mark keeps the slot from
// being handed out again until the call ends; the table's cap and the refusals (full, duplicate, a class that is not one).
// Checked (0139): the table takes 16 handlers; the snapshot of a pass run up to a class holds exactly the classes below it; over
// 20000 random tables and targets the pass adds what the handlers that return bytes report (a handler of the old ABI, 0), stops at
// the first handler after which the sum has reached the target and with no target calls every one, never holds the lock across a
// call and ends every slot's turn; a pointer of either kind identifies a handler; the refusal rule of a re-entrant call; and the
// ledger: PianoMem.h's Row is the kernel's struct piano_mem_row and the kernel's own formatter prints what Row::line() prints.
// Build: run.sh extracts the kernel header and the stubs and compiles this file against them.
#include <PianoRam.h>
#include <piano_vm_kpi.h>
#define PIANO_MEM_KERNEL_HALF 1
#include <PianoMem.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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
static void h8(void *,uint32_t,uint32_t) {}
static void h9(void *,uint32_t,uint32_t) {}
static void h10(void *,uint32_t,uint32_t) {}
static void h11(void *,uint32_t,uint32_t) {}
static void h12(void *,uint32_t,uint32_t) {}
static void h13(void *,uint32_t,uint32_t) {}
static void h14(void *,uint32_t,uint32_t) {}
static void h15(void *,uint32_t,uint32_t) {}
static const piano_vm_pressure_fn kHandlers[16]={h0,h1,h2,h3,h4,h5,h6,h7,h8,h9,h10,h11,h12,h13,h14,h15};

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

/* =====================================================================================================================
 * k27 0139. The pass over a snapshot with the kernel's own ops: the host's stand-ins record the table's lock (a handler must
 * never run under it, a turn must end under it), count the calls, clear a slot's busy mark and tell its waiter.
 * ===================================================================================================================== */
struct Handler {unsigned id;uint64_t bytes;unsigned calls;};
static bool held;
static unsigned counted,lockErrors,reasonErrors,calls;
static unsigned char callLog[PIANO_VM_PRESSURE_SLOTS];
static const uint32_t kPassReasons=PIANO_VM_PRESSURE_WIRED_SHORTAGE|PIANO_VM_PRESSURE_SYNCHRONOUS;

/* The ABI of before k27 0139: it returns nothing, so it counts 0 whatever its table row would say. */
static void plainHandler(void *ref,uint32_t reasons,uint32_t level)
{
  Handler &h=*static_cast<Handler *>(ref);(void)reasons;(void)level;
  if(held)++lockErrors;
  callLog[calls++]=(unsigned char)h.id;++h.calls;
}
/* k27 0139: the bytes the call released. */
static uint64_t bytesHandler(void *ref,uint32_t reasons,uint32_t level)
{
  Handler &h=*static_cast<Handler *>(ref);(void)level;
  if(held)++lockErrors;
  if((reasons&kPassReasons)!=kPassReasons)++reasonErrors;
  callLog[calls++]=(unsigned char)h.id;++h.calls;
  return h.bytes;
}
static void opsLock(void *) {if(held)++lockErrors;held=true;}
static void opsUnlock(void *) {held=false;}
static void opsCounted(void *) {++counted;}
static void opsTurnEnd(void *,struct piano_vm_pressure_slot *slot) {if(!held)++lockErrors;slot->busy=false;}
static void opsWoke(void *,struct piano_vm_pressure_slot *) {if(held)++lockErrors;}
static const struct piano_vm_kpi_pass_ops kOps={opsLock,opsUnlock,opsCounted,opsTurnEnd,opsWoke};

/* One pass as piano_vm_pressure_deliver runs it: the snapshot under the lock, then the pass. */
static uint64_t deliver(struct piano_vm_pressure_slot *slots,uint32_t below,uint64_t want)
{
  struct piano_vm_pressure_slot *taken[PIANO_VM_PRESSURE_SLOTS];
  unsigned count;
  opsLock(nullptr);
  count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,below);
  opsUnlock(nullptr);
  return piano_vm_kpi_pass_run(&kOps,nullptr,taken,count,kPassReasons,PIANO_VM_PRESSURE_NORMAL,want);
}

/* A full table of alternating kinds. `ordered` gets its slots of a class below `below`, by class and then by serial. */
static unsigned fill(struct piano_vm_pressure_slot *slots,struct piano_vm_pressure_slot *ordered[PIANO_VM_PRESSURE_SLOTS],
    Handler *handlers,uint32_t below)
{
  std::vector<piano_vm_pressure_slot*> belowClass;
  std::memset(slots,0,PIANO_VM_PRESSURE_SLOTS*sizeof *slots);
  for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i) {
    slots[i].fn=i&1?piano_vm_kpi_pointer(bytesHandler):plainHandler;   /* as register_bytes and register_class store them */
    slots[i].returns_bytes=(i&1)!=0;
    slots[i].ref=&handlers[i];
    slots[i].serial=i;
    slots[i].cls=(uint8_t)((i*7u)%4u);
    if(slots[i].cls<below)belowClass.push_back(&slots[i]);
  }
  std::stable_sort(belowClass.begin(),belowClass.end(),[](piano_vm_pressure_slot *a,piano_vm_pressure_slot *b) {
    return a->cls!=b->cls ? a->cls<b->cls : a->serial<b->serial;});
  for(size_t i=0;i<belowClass.size();++i)ordered[i]=belowClass[i];
  return (unsigned)belowClass.size();
}

/* The ledger's text as the kernel hands it out: a sink that keeps every piece, and one that refuses the second. */
struct Sink {std::string text;unsigned pieces=0;};
static int sinkTake(void *ctx,const char *text,size_t len) {auto *s=static_cast<Sink *>(ctx);s->text.append(text,len);++s->pieces;return 0;}
static int sinkStop(void *ctx,const char *text,size_t len) {auto *s=static_cast<Sink *>(ctx);(void)text;(void)len;return ++s->pieces==2?7:0;}

int main()
{
  unsigned checks=0,orders=0,passes=0;
  static_assert(PIANO_VM_PRESSURE_NORMAL==0 && PIANO_VM_PRESSURE_WARNING==1 && PIANO_VM_PRESSURE_URGENT==2 &&
                PIANO_VM_PRESSURE_CRITICAL==3, "PianoRam.h and piano_vm_kpi.h agree on the levels");
  static_assert(PIANO_VM_PRESSURE_LEVEL_CHANGE==0x1u && PIANO_VM_PRESSURE_WIRED_SHORTAGE==0x2u, "and on the reasons");
  static_assert(PIANO_VM_PRESSURE_CLASS_CACHE==0 && PIANO_VM_PRESSURE_CLASS_BACKGROUND==1 &&
                PIANO_VM_PRESSURE_CLASS_FOREGROUND==2 && PIANO_VM_PRESSURE_CLASS_RENDER_SERVER==3 &&
                PIANO_VM_PRESSURE_CLASS_COUNT==4, "and on the classes, in the order one pass calls them");
  static_assert(PIANO_VM_PRESSURE_SLOTS==16, "at most 16 handlers, as PianoRam.h says (k27 0139; 8 until then)");
  static_assert(PIANO_VM_PRESSURE_SYNCHRONOUS==0x4u, "and on the reason of k27 0139: a driver's own synchronous pass");
  checks+=5;
  /* The table's rules as piano_vm_kpi.c uses them: find, free, the empty slot, the cap, the classes. */
  static struct piano_vm_pressure_slot slots[PIANO_VM_PRESSURE_SLOTS];
  static struct piano_vm_pressure_slot *ordered[PIANO_VM_PRESSURE_SLOTS];
  static Handler handlers[PIANO_VM_PRESSURE_SLOTS];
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
    const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot,PIANO_VM_PRESSURE_CLASS_COUNT);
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
    CHECK(piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot,PIANO_VM_PRESSURE_CLASS_COUNT)==4);
    CHECK(snapshot[0]==&slots[1] && snapshot[1]==&slots[0] && snapshot[2]==&slots[2] && snapshot[3]==&slots[3]);
    checks+=2;
  }
  /* A slot unregistered after the snapshot is skipped at its turn (its fn is read again before the call, as
   * piano_vm_kpi_pass_run does), and its busy mark keeps it from being handed out again until its turn ends -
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
    const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,snapshot,PIANO_VM_PRESSURE_CLASS_COUNT);
    CHECK(count==4);
    for(unsigned i=0;i<4;++i) CHECK(slots[i].busy);                                   /* every taken slot is marked for the pass's length */
    CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==4);                 /* an empty slot is free; the taken ones are not */
    slots[1].fn=nullptr;                                                             /* unregistered after the snapshot */
    unsigned called=0;
    for(unsigned i=0;i<count;++i) {                                                  /* the turn ends whatever the handler did */
      piano_vm_pressure_slot *slot=snapshot[i];
      if(slot->fn) ++called;                                                          /* fn read again: the turn may be skipped */
      slot->busy=false;
    }
    CHECK(called==3);
    CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==1);                 /* the unregistered slot, once its turn cleared busy */
    checks+=5;
  }

  /* ===================================================================================================================
   * k27 0139.
   * =================================================================================================================== */
  /* The table takes 16 handlers of either kind (the 17th has no slot: KERN_NO_SPACE), and a pointer of either kind
   * identifies its handler: unregister finds a handler registered by register_bytes with the pointer it was given. */
  for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i) {
    handlers[i].id=i;handlers[i].bytes=0;handlers[i].calls=0;
    slots[i].fn=i&1?piano_vm_kpi_pointer(bytesHandler):plainHandler;
    slots[i].returns_bytes=(i&1)!=0;
    slots[i].ref=&handlers[i];slots[i].serial=i;slots[i].cls=(uint8_t)(i&3u);slots[i].busy=false;
  }
  CHECK(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==-1);
  CHECK(piano_vm_kpi_pointer(bytesHandler)!=nullptr && piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,piano_vm_kpi_pointer(bytesHandler),&handlers[15])==15);
  CHECK(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,plainHandler,&handlers[14])==14);
  checks+=3;
  /* The bound: a pass run up to a class takes exactly the classes below it, in the pass's order, and marks only them
   * busy. The cache class has nothing below it; the class past the render server takes every one. */
  for(uint32_t below=0;below<=PIANO_VM_PRESSURE_CLASS_COUNT;++below) {
    struct piano_vm_pressure_slot *taken[PIANO_VM_PRESSURE_SLOTS];
    const unsigned n=fill(slots,ordered,handlers,below);
    opsLock(nullptr);
    const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,below);
    opsUnlock(nullptr);
    CHECK(count==n);
    for(unsigned i=0;i<count;++i) {
      CHECK(taken[i]==ordered[i] && taken[i]->cls<below && taken[i]->busy);
      if(i)CHECK(!piano_vm_kpi_after(taken[i-1],taken[i]));
    }
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i)CHECK(slots[i].busy==(slots[i].cls<below));
    checks+=2+count;
  }
  /* The stop rule: the kernel's own pass has no target; a synchronous one stops once the sum has reached its target. */
  CHECK(!piano_vm_kpi_pass_stops(0,0) && !piano_vm_kpi_pass_stops(UINT64_MAX,0));
  CHECK(!piano_vm_kpi_pass_stops(0,1) && piano_vm_kpi_pass_stops(1,1) && piano_vm_kpi_pass_stops(4095,4095) && piano_vm_kpi_pass_stops(4096,4096));
  /* The refusal rule: a call from the thread that runs the pass in flight is refused (it is inside a handler); any
   * other thread is allowed and waits for the turn; so is a class that is not one refused, and the cache class allowed. */
  CHECK(!piano_vm_kpi_reclaim_allowed((void *)1u,(void *)1u,PIANO_VM_PRESSURE_CLASS_BACKGROUND));
  CHECK(piano_vm_kpi_reclaim_allowed((void *)2u,(void *)1u,PIANO_VM_PRESSURE_CLASS_BACKGROUND) &&
        piano_vm_kpi_reclaim_allowed(nullptr,(void *)1u,PIANO_VM_PRESSURE_CLASS_COUNT));
  CHECK(!piano_vm_kpi_reclaim_allowed(nullptr,(void *)1u,PIANO_VM_PRESSURE_CLASS_COUNT+1) && piano_vm_kpi_reclaim_allowed(nullptr,(void *)1u,PIANO_VM_PRESSURE_CLASS_CACHE));
  checks+=5;
  /* Every random table, bound and target through the kernel's own pass: the registered handlers below the bound are
   * called once each in the reference order until the target is reached; the pass returns what the handlers that
   * report bytes reported (a handler of the old ABI 0); with no target every one is called; no handler runs under the
   * lock and every slot ends its turn, also the ones the pass did not reach. */
  for(unsigned round=0;round<20000;++round) {
    const uint32_t below=next()%(PIANO_VM_PRESSURE_CLASS_COUNT+1u);
    const unsigned n=fill(slots,ordered,handlers,below);
    uint64_t sum=0,want=0;
    unsigned called=0;
    bool stopped=false;
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i) {     /* some slots stay empty; the byte figures are random, 0 included */
      if(!(next()%5u))slots[i].fn=nullptr;
      handlers[i].bytes=(next()&7u)?uint64_t(next()%4096u)*4096u:0;
    }
    const unsigned kind=next()%4u;
    if(kind==1)want=uint64_t(next()%20000u)*4096u;        /* a target the pass may or may not reach */
    else if(kind==2)want=UINT64_MAX;                      /* never reached: every handler is called */
    calls=0;counted=0;
    const uint64_t freed=deliver(slots,below,want);
    for(unsigned i=0;i<n;++i) {                           /* the reference, by its own rule: below the bound, in order, until reached */
      const piano_vm_pressure_slot *slot=ordered[i];
      if(!stopped && slot->fn) {
        const Handler &h=*static_cast<const Handler *>(slot->ref);
        if(!(called<calls && callLog[called]==h.id))CHECK(false);
        ++called;
        if(slot->returns_bytes)sum+=h.bytes;
        stopped=want && sum>=want;
      }
    }
    CHECK(called==calls && counted==calls && freed==sum);
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;++i)CHECK(!slots[i].busy);
    ++passes;
  }
  CHECK(lockErrors==0 && reasonErrors==0 && !held);
  checks+=2;
  /* The ledger: PianoMem.h's Row is the kernel's struct piano_mem_row, and the kernel's own formatter (no stdio in
   * the kernel) prints what Row::line() prints, over random rows with the largest values; the rows go out one line
   * each, and a reader's error stops the reading and is returned. */
  {
    static_assert(sizeof(pianomem::Row)==sizeof(struct piano_mem_row) && offsetof(pianomem::Row,client)==offsetof(struct piano_mem_row,client) &&
                  offsetof(pianomem::Row,bytes)==offsetof(struct piano_mem_row,bytes) && offsetof(pianomem::Row,tables)==offsetof(struct piano_mem_row,tables) &&
                  offsetof(pianomem::Row,contiguous)==offsetof(struct piano_mem_row,contiguous) && offsetof(pianomem::Row,peakActive)==offsetof(struct piano_mem_row,peak_active) &&
                  offsetof(pianomem::Row,refusedIova)==offsetof(struct piano_mem_row,refused_iova) && offsetof(pianomem::Row,refusedMemory)==offsetof(struct piano_mem_row,refused_memory) &&
                  offsetof(pianomem::Row,reclaimed)==offsetof(struct piano_mem_row,reclaimed) && offsetof(pianomem::Row,topPid)==offsetof(struct piano_mem_row,top_pid) &&
                  offsetof(pianomem::Row,topBytes)==offsetof(struct piano_mem_row,top_bytes),"PianoMem.h's Row is the kernel's struct piano_mem_row");
    static const char *const names[4]={"","gpu","video","camera"};
    char driverText[PIANO_MEM_ROW_TEXT],kernelText[PIANO_MEM_ROW_TEXT];
    std::string lines;
    struct piano_mem_row kept[3];
    for(unsigned round=0;round<4000;++round) {
      pianomem::Row driver;
      struct piano_mem_row kernelRow;
      memset(&kernelRow,0,sizeof kernelRow);
      uint64_t *figures[6][2]={{&driver.tables,&kernelRow.tables},{&driver.contiguous,&kernelRow.contiguous},{&driver.peakActive,&kernelRow.peak_active},
                               {&driver.refusedIova,&kernelRow.refused_iova},{&driver.refusedMemory,&kernelRow.refused_memory},{&driver.reclaimed,&kernelRow.reclaimed}};
      const char *name=names[next()%4u];
      driver.client=name;kernelRow.client=name;
      for(unsigned i=0;i<6;++i) {                          /* the same figure in the driver's row and the kernel's */
        const unsigned pick=next()%6u;
        const uint64_t value=pick==0?0:pick==1?UINT64_MAX:pick==2?4096:uint64_t(next())<<20;
        driver.bytes[i]=value;kernelRow.bytes[i]=value;
        const uint64_t counter=pick==0?0:pick==1?UINT64_MAX:pick==2?4096:uint64_t(next())<<12;
        *figures[i][0]=counter;*figures[i][1]=counter;
      }
      driver.topPid=next()%100000u;kernelRow.top_pid=driver.topPid;
      driver.topBytes=next()?uint64_t(next())<<16:0;kernelRow.top_bytes=driver.topBytes;
      const int fromDriver=driver.line(driverText,sizeof driverText),fromKernel=piano_mem_row_line(&kernelRow,kernelText,sizeof kernelText);
      if(!(fromDriver==fromKernel && fromDriver>0 && size_t(fromDriver)<sizeof driverText && !std::strcmp(driverText,kernelText)))CHECK(false);
      if(round<3) {kept[round]=kernelRow;lines+=std::string(driverText)+"\n";}   /* the first three rows, for the ledger's text */
    }
    const struct piano_mem_row *rows[3]={&kept[0],&kept[1],&kept[2]};
    Sink sink,refused;
    if(piano_mem_rows_emit(rows,3,sinkTake,&sink)!=0 || sink.pieces!=6 || sink.text!=lines)CHECK(false);   /* one line per row, with its newline */
    if(piano_mem_rows_emit(rows,0,sinkTake,&sink)!=0 || sink.pieces!=6)CHECK(false);                        /* no rows: nothing */
    if(piano_mem_rows_emit(rows,3,sinkStop,&refused)!=7 || refused.pieces!=2)CHECK(false);                  /* the reader's error is returned */
    checks+=3;
  }
  std::printf("PASS: pressure pass order (k27 0136, 0139): %u checks: PianoRam.h and the kernel header agree on the levels, the reasons "
      "and the classes; the pass calls CACHE, BACKGROUND, FOREGROUND, RENDER_SERVER and inside a class the order of registration "
      "over %u random tables; the old register means the foreground class; a slot unregistered after the snapshot is skipped and "
      "its busy mark holds the slot until its turn ends; the cap of 16, a duplicate and a class that is not one; a pass up to a class "
      "takes the classes below it; over %u random tables and targets the kernel's own pass sums the bytes the handlers report (the old "
      "ABI 0), stops at the target, never holds the lock across a call and ends every turn; a re-entrant call is refused; PianoMem.h's "
      "row is the kernel's and prints the same line\n",checks,orders,passes);
  return 0;
}