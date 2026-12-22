/* SPDX-License-Identifier: MIT */
/* host-test: A830CpTiming.h (header only; the AdrenoPM4 kit through the harness) */
/* The per-submit CP-side timing's own parts (UniXNU-piano, 2026-12-13, REA-a830-submit-timing-1213): the two packets (the
 * direct profiler's CP_REG_TO_MEM of the counter pair, the S8 self-test's CP_MEM_WRITE tag), the slot and its 64-entry wrap, the
 * counter against mach time (the 5/4 k27 line, 1/1, the host's 625/12; the 48-bit rollover inside a submission; the relation
 * kept, a slow notice, a jump), the last-256 window's mean/p50/p95/max and the line machdep.piano_gpu_cp_timing prints. */
#include "A830CpTiming.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

namespace {
using namespace a830cptiming;
constexpr uint64_t kMs=CounterHz/1000;   /* counter ticks per millisecond */
constexpr uint64_t kScratchIova=0x302000;
alignas(32) volatile uint32_t slots[RingBytes/4];
uint32_t scratch[WindowSamples];
uint64_t s,e,d;

/* A slot as the CP leaves it for seq: the tag last. The high word carries 16 bits above the counter's 48. */
void cpWrites(uint32_t seq,uint64_t start,uint64_t end,uint64_t done)
{
    volatile uint32_t *slot=slots+SlotWords*(seq&(Slots-1));
    const uint64_t tagged=done|uint64_t(0xa5a5)<<48;
    __atomic_store_n(slot+StartWord,uint32_t(start),__ATOMIC_RELAXED);
    __atomic_store_n(slot+StartWord+1,uint32_t(start>>32),__ATOMIC_RELAXED);
    __atomic_store_n(slot+EndWord,uint32_t(end),__ATOMIC_RELAXED);
    __atomic_store_n(slot+EndWord+1,uint32_t(end>>32),__ATOMIC_RELAXED);
    __atomic_store_n(slot+DoneWord,uint32_t(tagged),__ATOMIC_RELAXED);
    __atomic_store_n(slot+DoneWord+1,uint32_t(tagged>>32),__ATOMIC_RELAXED);
    __atomic_store_n(slot+TagWord,seq,__ATOMIC_RELEASE);
}

void packets()
{
    uint32_t words[16]={};
    const uint64_t iova=kScratchIova+OffsetInScratch+SlotBytes*5;
    CHECK(Stamp(words,16,0,iova)==StampWords);
    CHECK(words[0]==0x703e8003u);   /* PKT7 CP_REG_TO_MEM, three payload words: parity over count and opcode */
    CHECK(words[1]==0x400808e7u);   /* REG 0x8E7 | CNT 2 << 18 | 64B << 30 */
    CHECK(words[2]==uint32_t(iova) && words[3]==uint32_t(iova>>32) && words[4]==0);
    /* adreno_pm4.xml cp_reg_to_mem_0: REG 0..17, CNT 18..29, 64B 30, ACCUMULATE 31 */
    CHECK((words[1]&0x3ffffu)==0x8e7u && ((words[1]>>18)&0xfffu)==2u && (words[1]>>30&1u)==1u && (words[1]>>31)==0);
    uint32_t header=0;
    CHECK(AdrenoPM4Type7(0x3e,3,&header)==AdrenoPM4Success && header==words[0]);
    AdrenoPM4Packet plan[4];
    size_t count=0;
    CHECK(AdrenoPM4Plan(words,StampWords,plan,4,&count)==AdrenoPM4Success && count==1 && plan[0].type==7 &&
          plan[0].identifier==0x3e && plan[0].payload_words==3);
    CHECK(Stamp(words,16,StampWords,iova+8)==2*StampWords && words[4]==0x703e8003u && words[8]==0);
    for(auto &w:words)w=0xdeadbeef;   /* refusals write nothing */
    CHECK(Stamp(nullptr,16,0,iova)==0 && Stamp(words,16,0,iova|4)==0 && Stamp(words,3,0,iova)==0 &&
          Stamp(words,8,5,iova)==0 && Stamp(words,16,16,iova)==0);
    CHECK(words[0]==0xdeadbeef && words[7]==0xdeadbeef);
    CHECK(Tag(words,16,0,iova,0x12345678u)==TagWords);
    CHECK(words[0]==0x703d8003u && words[1]==uint32_t(iova) && words[2]==uint32_t(iova>>32) && words[3]==0x12345678u);
    CHECK(words[4]==0xdeadbeef);
    CHECK(Tag(nullptr,16,0,iova,1)==0 && Tag(words,3,0,iova,1)==0 && Tag(words,8,5,iova,1)==0 && Tag(words,16,0,iova|2,1)==0);
    CHECK(Tag(words,16,13,iova,7)==0 && words[12]==0xdeadbeef);
    static_assert(SubmitWords==16 && PrologueWords==4 && FenceWords==12 && RingBytes==2048 && OffsetInScratch==0x800,
                  "the words a timed framed submission adds, the slots");
}

void slotRead()
{
    for(size_t i=0;i<RingBytes/4;++i)__atomic_store_n(&slots[i],0u,__ATOMIC_RELAXED);
    CHECK(!Read(slots,1,&s,&e,&d) && !Read(slots,64,&s,&e,&d));
    cpWrites(65,1000,3000,9000);
    CHECK(Read(slots,65,&s,&e,&d) && s==1000 && e==3000 && d==9000);   /* the 16 bits above the 48 are dropped */
    CHECK(!Read(slots,1,&s,&e,&d));       /* the same slot (65 & 63): another seqno's stamps are not its */
    CHECK(!Read(slots,66,&s,&e,&d) && !Read(slots,129,&s,&e,&d));
    /* the wrap: seqno 64 + k shares the slot of k; the newest wins and only its tag reads */
    cpWrites(1,7,8,9);
    CHECK(Read(slots,1,&s,&e,&d) && s==7 && !Read(slots,65,&s,&e,&d));
    cpWrites(0xfffffffeu,(uint64_t(1)<<48)|5,(uint64_t(1)<<40)|6,(uint64_t(1)<<48)-1);
    CHECK(Read(slots,0xfffffffeu,&s,&e,&d) && s==5 && e==((uint64_t(1)<<40)|6) && d==(uint64_t(1)<<48)-1);
    CHECK(!Read(slots,0xfffffffeu,nullptr,&e,&d) && !Read(nullptr,0xfffffffeu,&s,&e,&d));
}

void clockAndRelation()
{
    Clock c;
    CHECK(c.ToMach(kMs)==kMs && c.Span(10,15)==5 && c.Period()==(uint64_t(1)<<48));   /* until told: 19.2 MHz, 1/1 */
    c.SetRate(24000000);                                                  /* the k27 line: baseline 0042 scales by 5/4 */
    CHECK(c.Num()==5 && c.Den()==4 && c.ToMach(kMs)==24000 && c.ToMach((uint64_t(1)<<48)|12345)==12345*5/4);
    CHECK(c.Period()==5ull<<46 && c.Limit()==240000000ull && c.Us(24000)==1000 && c.Us(24114)==1005 &&
          c.Us(240000000ull)==kNone && c.Slack()==48000);
    /* the counter's 48-bit rollover inside one submission: 1 ms before the wrap to 4 ms after it is 5 ms */
    const uint64_t before=(uint64_t(1)<<48)-kMs,after=4*kMs;
    CHECK(c.Span(c.ToMach(before),c.ToMach(after))==120000 && c.Us(c.Span(c.ToMach(before),c.ToMach(after)))==5000);
    CHECK(c.Span(c.ToMach(after),c.ToMach(before))==c.Period()-120000);   /* backwards: never a span */
    c.SetRate(19200000);                                                  /* Unscaled hardware rate. */
    CHECK(c.Num()==1 && c.Den()==1 && c.Period()==(uint64_t(1)<<48) && c.ToMach(before)==before);
    c.SetRate(1000000000ull);                                             /* the host double: nanoseconds, 625/12 */
    CHECK(c.Num()==625 && c.Den()==12 && c.ToMach(kMs)==1000000 && c.Us(1000000000ull)==1000000 && c.ToMach(12)==625);
    CHECK(c.Span(c.ToMach(before),c.ToMach(after))==5000000);
    c.SetRate(0);
    CHECK(c.Num()==625);                                                  /* a zero rate changes nothing */
    /* the relation: kept (and tightened), a slow notice, a jump */
    c.SetRate(24000000);
    const uint64_t base=1000000000000ull,ms=24000;
    uint64_t latency=0;
    CHECK(c.Observe(base,base+3*ms,&latency)==Clock::Verdict::On && latency==3*ms && c.Offset()==3*ms && c.Jumps()==0);
    CHECK(c.Observe(base+ms,base+ms+4*ms,&latency)==Clock::Verdict::On && c.Offset()==3*ms);   /* a slower notice: kept */
    CHECK(c.Observe(base+2*ms,base+2*ms+2*ms,&latency)==Clock::Verdict::On && c.Offset()==2*ms);   /* quicker: tightened */
    CHECK(c.Observe(base+3*ms,base+3*ms+2*ms+2*ms,&latency)==Clock::Verdict::On && c.Offset()==2*ms);   /* at the slack */
    CHECK(c.Observe(base+4*ms,base+4*ms+40*ms,&latency)==Clock::Verdict::Away && latency==40*ms && c.Offset()==2*ms);
    CHECK(c.Observe(base+50*ms,base+50*ms+2*ms,&latency)==Clock::Verdict::On && c.Slow()==1 && c.Jumps()==0 && c.Offset()==2*ms);
    CHECK(c.Observe(base+60*ms,base+60*ms+2*ms,&latency)==Clock::Verdict::On && c.Slow()==1);   /* an ordinary one after it */
    /* the counter stopped for a second: two completions away in turn move the relation */
    CHECK(c.Observe(base+70*ms,base+70*ms+2*ms+1000*ms,&latency)==Clock::Verdict::Away && c.Jumps()==0 && c.Slow()==1);
    CHECK(c.Observe(base+72*ms,base+72*ms+3*ms+1000*ms,&latency)==Clock::Verdict::Moved && c.Jumps()==1 && c.Slow()==1);
    CHECK(c.Offset()==1003*ms);
    CHECK(c.Observe(base+74*ms,base+74*ms+1002*ms,&latency)==Clock::Verdict::On && c.Offset()==1002*ms && c.Jumps()==1);
    /* below the relation by more than the slack: the same two steps */
    CHECK(c.Observe(base+76*ms,base+76*ms+10*ms,&latency)==Clock::Verdict::Away);
    CHECK(c.Observe(base+78*ms,base+78*ms+12*ms,&latency)==Clock::Verdict::Moved && c.Jumps()==2 && c.Offset()==12*ms);
    c.ResetCounters();
    CHECK(c.Jumps()==0 && c.Slow()==0 && c.Offset()==12*ms);   /* the counters start over, the relation stays */
}

/* The model: mach = counter x 5/4 + off over the counter's unwrapped count (the readings wrap mod 2^48; mach time does not).
 * A submit is stamped by the host stMs before the CP start (a negative stMs: after it), issues exMs of user words, takes drMs
 * to its fence, and its notice comes latencyMs after "done". The counter walks on. */
struct Model {
    Window w;
    uint64_t counter=1000*kMs;   /* unwrapped */
    const uint64_t off=7000000000000ull,ms=24000;
    Model() {w.Start(24000000);}
    void submit(int64_t stMs,uint64_t exMs,uint64_t drMs,uint64_t latencyMs,bool stamp=true,bool newest=true,bool polled=false)
    {
        const uint64_t start=counter,end=start+exMs*kMs,done=end+drMs*kMs;
        const uint64_t at=start*5/4+off,host=stMs<0?at+uint64_t(-stMs)*ms:at-uint64_t(stMs)*ms;
        w.Add(start&kCounterMask,end&kCounterMask,done&kCounterMask,done*5/4+off+latencyMs*ms,stamp,
              host&((uint64_t(1)<<StampBits)-1),newest,polled);
        counter=done+50*kMs;
    }
};
void same(const Summary &a,const Summary &b)
{
    if(a.n!=b.n || a.mean!=b.mean || a.p50!=b.p50 || a.p95!=b.p95 || a.max!=b.max) {
        std::fprintf(stderr,"got {%u,%u,%u,%u,%u} want {%u,%u,%u,%u,%u}\n",a.n,a.mean,a.p50,a.p95,a.max,b.n,b.mean,b.p50,
                     b.p95,b.max);
        std::exit(1);
    }
}

void window()
{
    Model m;
    m.submit(1,20,3,2);   /* the first completion is the relation: its 2 ms of notice is in every submit-to-start, and signal is
                           * what a notice took beyond the quickest one seen */
    Report r=m.w.Make(scratch);
    CHECK(r.samples==1 && r.seen==1 && !r.untimed && !r.invalid && !r.early && !r.polled && !r.batched && !r.slow && !r.jumps &&
          !r.pending && r.num==5 && r.den==4);
    same(r.st,Summary{1,3000,3000,3000,3000});   /* 1 ms + the relation's 2 ms */
    same(r.ex,Summary{1,20000,20000,20000,20000});
    same(r.dr,Summary{1,3000,3000,3000,3000});
    same(r.sg,Summary{1,0,0,0,0});
    m.submit(2,10,1,2,true,false);      /* seen in a pass behind a newer seqno: no latency of its own */
    m.submit(0,5,1,3,false);            /* accounted without its stamp; noticed 1 ms beyond the quickest */
    m.submit(1,5,1,4,true,true,true);   /* noticed by a poll, 2 ms beyond (at the slack: still the relation) */
    m.submit(-5,5,1,2);                 /* its stamp is after where the relation puts its start */
    m.submit(1,20000,1,2);              /* 20 s of user words: not a submission of this counter */
    r=m.w.Make(scratch);
    CHECK(r.samples==5 && r.seen==6 && r.batched==1 && r.polled==1 && r.early==1 && r.invalid==1 && !r.slow && !r.jumps && !r.pending);
    same(r.st,Summary{3,3333,3000,4000,4000});      /* 3000, 4000, 3000 */
    same(r.ex,Summary{5,9000,5000,20000,20000});    /* 20000, 10000, 5000, 5000, 5000 */
    same(r.dr,Summary{5,1400,1000,3000,3000});
    same(r.sg,Summary{4,750,0,2000,2000});          /* the batched one has none: 0, 1000, 2000, 0 */
    /* the counter's 48-bit rollover inside a submission: 1 ms before the wrap to 4 ms after it. Its "done" reads past the
     * wrap, so its notice sits a period away from the relation: held until the next completion agrees (a jump), then both
     * are recorded. */
    m.counter=(uint64_t(1)<<48)-kMs;
    m.submit(1,4,1,2);
    r=m.w.Make(scratch);
    CHECK(r.pending==1 && r.samples==5 && r.seen==7 && !r.jumps);
    m.submit(1,2,1,2);
    r=m.w.Make(scratch);
    CHECK(r.samples==7 && r.seen==8 && r.jumps==1 && !r.pending && !r.slow && r.invalid==1);
    same(r.ex,Summary{7,7286,5000,20000,20000});    /* ..., 4000 (across the wrap), 2000 */
    same(r.dr,Summary{7,1286,1000,3000,3000});
    same(r.st,Summary{5,3200,3000,4000,4000});      /* the held one sits right: the period vanishes in the stamp's 40 bits */
    same(r.sg,Summary{6,500,0,2000,2000});          /* the held one's latency is against the new relation: 0 */
    /* a slow notice (20 ms): away from the relation, then the next completion is back on it */
    m.submit(1,2,1,20);
    CHECK(m.w.Make(scratch).pending==1);
    m.submit(1,2,1,2);
    r=m.w.Make(scratch);
    CHECK(r.samples==9 && r.slow==1 && r.jumps==1 && !r.pending);
    same(r.sg,Summary{8,2625,0,18000,18000});      /* the slow one: 18 ms beyond the relation's 2 ms */
    /* the window keeps the last WindowSamples records */
    for(uint32_t i=0;i<300;++i)m.submit(1,(i%97)+1,1,2);
    r=m.w.Make(scratch);
    CHECK(r.samples==WindowSamples && r.seen==310 && r.st.n==WindowSamples && r.st.max==3000);
    std::vector<uint32_t> ex;   /* 9 records before the loop fell out with the first 44 of it: 309 - 256 = 53 */
    for(uint32_t i=53-9;i<300;++i)ex.push_back(((i%97)+1)*1000);
    std::sort(ex.begin(),ex.end());
    CHECK(ex.size()==WindowSamples);
    uint64_t sum=0;
    for(uint32_t v:ex)sum+=v;
    same(r.ex,Summary{WindowSamples,uint32_t((sum+ex.size()/2)/ex.size()),ex[(uint64_t(ex.size())*50+99)/100-1],
                      ex[(uint64_t(ex.size())*95+99)/100-1],ex.back()});
    /* the line of a real window */
    char text[TextBytes];
    const size_t n=Format(text,sizeof text,r);
    CHECK(n && n<sizeof text && !std::strncmp(text,"cp-timing samples=256 seen=310 ",31) &&
          std::strstr(text," untimed=0 invalid=1 early=1 slow=1 jumps=1 pending=0 mach-per-tick=5/4 (us, last 256 framed "
                      "submissions)\nsubmit-to-start n=256 mean=3000 p50=3000 p95=3000 max=3000\n"));
    /* reset: the window and the counters, not the relation */
    m.w.Reset();
    r=m.w.Make(scratch);
    CHECK(r.samples==0 && !r.seen && !r.invalid && !r.early && !r.jumps && !r.slow && !r.pending && r.st.n==0 && r.sg.max==0);
    m.submit(1,2,1,2);
    r=m.w.Make(scratch);
    CHECK(r.samples==1 && !r.jumps && r.st.mean==3000);
    m.w.Miss();
    CHECK(m.w.Make(scratch).untimed==1);
    /* without a scratch nothing is summarized */
    CHECK(m.w.Make(nullptr).samples==1 && m.w.Make(nullptr).st.n==0);
}

void line()
{
    Report r{};
    r.samples=256;r.seen=8192;r.untimed=40;r.invalid=1;r.early=2;r.polled=3;r.batched=4;r.slow=5;r.jumps=6;r.pending=0;
    r.num=5;r.den=4;
    r.st=Summary{256,112,95,260,4400};r.ex=Summary{250,23100,22800,26000,41000};r.sg=Summary{100,90,70,180,5200};
    char text[TextBytes];
    const size_t n=Format(text,sizeof text,r);
    const std::string want=
        "cp-timing samples=256 seen=8192 untimed=40 invalid=1 early=2 slow=5 jumps=6 pending=0 mach-per-tick=5/4 "
        "(us, last 256 framed submissions)\n"
        "submit-to-start n=256 mean=112 p50=95 p95=260 max=4400\n"
        "cp-exec n=250 mean=23100 p50=22800 p95=26000 max=41000\n"
        "fence-drain n=0 mean=0 p50=0 p95=0 max=0\n"
        "signal n=100 mean=90 p50=70 p95=180 max=5200\n";
    CHECK(n==want.size() && text[n]==0 && !std::memcmp(text,want.data(),n));
    CHECK(want.size()+1<=TextBytes);
    /* a structured snapshot fits in its entirety or nothing is written */
    char small[64];
    CHECK(Format(small,sizeof small,r)==0 && small[0]==0);
    char exact[TextBytes];
    char *tight=exact+TextBytes-(n+1);
    CHECK(Format(tight,n+1,r)==n && !std::memcmp(tight,want.data(),n) && Format(tight,n,r)==0 && tight[0]==0);
    CHECK(Format(nullptr,sizeof text,r)==0 && Format(text,0,r)==0);
    CHECK(text[0]=='c');   /* a zero capacity leaves the buffer alone */
}
}

int main()
{
    packets();
    slotRead();
    clockAndRelation();
    window();
    line();
    std::puts("PASS: CP-side timing: the CP_REG_TO_MEM and CP_MEM_WRITE packets, the 64 slots and their wrap, the counter against "
              "mach time (5/4, 1/1, 625/12; the 48-bit rollover; a slow notice, a jump), the last-256 window's mean/p50/p95/max "
              "and the machdep.piano_gpu_cp_timing line");
    return 0;
}
