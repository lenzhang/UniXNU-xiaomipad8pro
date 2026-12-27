/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_STATUS_H
#define NATIVE_ADRENO_STATUS_H
#include <IOKit/IOTypes.h>
#include "NativeAdrenoABI.h"
#include <stddef.h>
#include <stdint.h>

/* Maximum live BO handles in one connection, shared by the publish policy and the user-client core. */
inline constexpr size_t NativeAdrenoClientMaxObjects=16384;

/* IOReturn values the shared (host-tested) code returns beyond the host fixture's set. They carry the kernel's own values
 * (IOKit/IOReturn.h); host tests compare against these names, the kernel build checks them against IOReturn.h below. */
static constexpr IOReturn NativeAdrenoReturnNotResponding=IOReturn(0xe00002edu);   /* kIOReturnNotResponding: the device is lost */
static constexpr IOReturn NativeAdrenoReturnAborted=IOReturn(0xe00002ebu);          /* kIOReturnAborted: the connection is closing */
#if defined(kIOReturnNotResponding) && defined(kIOReturnAborted)
static_assert(NativeAdrenoReturnNotResponding==kIOReturnNotResponding && NativeAdrenoReturnAborted==kIOReturnAborted,
              "NativeAdreno status codes are IOReturn.h's");
#endif
/* The client ranges a recovery or a fault names (range r is the publish shell's place r), one entry per job. UniXNU-piano (2026-12-23,
 * W-091): it was a mask with one bit per place, which capped the places at 64. The jobs in flight are bounded by the ring
 * (NativeAdrenoSubmitJobs), so this set is too, whatever the number of places. Comparisons are between the ranges named. */
enum : uint32_t {NativeAdrenoRangesMax=76};
class NativeAdrenoRanges final {
    uint16_t count_=0,range_[NativeAdrenoRangesMax]={};
    constexpr bool covers(const NativeAdrenoRanges &other) const
    {
        for(uint32_t i=0;i<other.count_;++i)if(!has(other.range_[i]))return false;
        return true;
    }
public:
    /* False when the set is full or the range does not fit an entry: nothing is added then. */
    constexpr bool add(uint32_t range)
    {
        if(count_>=NativeAdrenoRangesMax || range>UINT16_MAX)return false;
        range_[count_++]=uint16_t(range);
        return true;
    }
    /* The entries that name range: its jobs. */
    constexpr uint32_t jobs(uint32_t range) const
    {
        uint32_t n=0;
        for(uint32_t i=0;i<count_;++i)if(range_[i]==range)++n;
        return n;
    }
    constexpr bool has(uint32_t range) const {return jobs(range)!=0;}
    /* The one range every entry names; UINT32_MAX for an empty set or several ranges. */
    constexpr uint32_t only() const {return count_ && jobs(range_[0])==count_?range_[0]:UINT32_MAX;}
    constexpr explicit operator bool() const {return count_!=0;}
    /* f(range) once for every range named, in the order of its first job. */
    template<class F> void each(F f) const
    {
        for(uint32_t i=0;i<count_;++i) {
            uint32_t first=0;
            while(range_[first]!=range_[i])++first;
            if(first==i)f(uint32_t(range_[i]));
        }
    }
    constexpr bool operator==(const NativeAdrenoRanges &other) const {return covers(other) && other.covers(*this);}
    constexpr NativeAdrenoRanges operator|(const NativeAdrenoRanges &other) const
    {
        NativeAdrenoRanges both=*this;
        for(uint32_t i=0;i<other.count_;++i)(void)both.add(other.range_[i]);
        return both;
    }
};
/* The set of one range. */
static inline constexpr NativeAdrenoRanges NativeAdrenoRangeBit(uint32_t range)
{
    NativeAdrenoRanges one;
    (void)one.add(range);
    return one;
}

/* Monotonic fault and suspend counters of ONE connection, for Turnip's device_check_status and device_get_suspend_count (GetStatus).
 * Turnip compares the fault count with the value it saw last: a change means its context is lost (vk_device_set_lost). Counts are
 * per connection. A page fault charges its address window. A hang costs its queue, not its context.
 * Device loss blocks all connections until recovery succeeds. A new connection starts with zero counts and an open status.
 * A connection whose jobs hang the GPU NativeAdrenoHangLimit times, each within NativeAdrenoHangWindowUs of the last, takes no more
 * work, whatever recovers later. The process may open a new one. */
static constexpr uint64_t NativeAdrenoHangWindowUs=60000000;
static constexpr unsigned NativeAdrenoHangLimit=3;
struct NativeAdrenoStatusCounts {
    uint64_t faults;
    uint64_t suspends;
};
class NativeAdrenoStatus final {
    enum State : uint8_t {Open, Lost};
    uint64_t faults_=0,suspends_=0;
    State state_=Open;
    uint64_t hang_us_=0;    /* the recovery owner's alone, as hangs_ */
    unsigned hangs_=0;
    bool barred_=false;
public:
    void noteFault() {__atomic_fetch_add(&faults_,1,__ATOMIC_RELAXED);}
    /* The recovery owner calls this for a live connection of a GPU that came back. */
    void revive() {__atomic_store_n(&state_,Open,__ATOMIC_RELEASE);}
    void loseContext() {__atomic_store_n(&state_,Lost,__ATOMIC_RELEASE);noteFault();}
    /* One of its jobs hung the GPU. True: it takes no more work, and its jobs in flight are to be cancelled. */
    bool noteHang(uint64_t now_us)
    {
        if(now_us-hang_us_>=NativeAdrenoHangWindowUs)hangs_=0;
        hang_us_=now_us;
        if(++hangs_>=NativeAdrenoHangLimit)__atomic_store_n(&barred_,true,__ATOMIC_RELEASE);
        return __atomic_load_n(&barred_,__ATOMIC_RELAXED);
    }
    bool contextLost() const
    {
        return __atomic_load_n(&state_,__ATOMIC_ACQUIRE)==Lost || __atomic_load_n(&barred_,__ATOMIC_ACQUIRE);
    }
    void noteSuspend() {__atomic_fetch_add(&suspends_,1,__ATOMIC_RELAXED);}
    uint64_t faults() const {return __atomic_load_n(&faults_,__ATOMIC_RELAXED);}
    uint64_t suspends() const {return __atomic_load_n(&suspends_,__ATOMIC_RELAXED);}
    NativeAdrenoStatusCounts counts() const {return {faults(),suspends()};}
    /* UniXNU-piano (2026-12-23, W-097): the connection's GPU use (NativeAdrenoUsage.h publishes it as the registry entry's
     * accumulatedGPUTime and lastSubmittedTime). noteGpuTime: a retired job's CP-side span (A830CpTiming.h Busy), added by
     * NativeAdrenoSubmit under its Ring lock; noteUntimed: a job retired without one (a recovery dropped it, or the CP reused its
     * timing slot before it retired); noteSubmitted: the mach time of an accepted submission (the publish shell, connection lock).
     * Each counter is monotonic on its own (relaxed); the submit object reaches them through the const owner of a job. */
    void noteGpuTime(uint64_t ns) const {__atomic_fetch_add(&gpu_ns_,ns,__ATOMIC_RELAXED);}
    void noteUntimed() const {__atomic_fetch_add(&untimed_,1,__ATOMIC_RELAXED);}
    void noteSubmitted(uint64_t mach) const {__atomic_store_n(&submitted_,mach,__ATOMIC_RELAXED);}
    uint64_t gpuNs() const {return __atomic_load_n(&gpu_ns_,__ATOMIC_RELAXED);}
    uint64_t untimed() const {return __atomic_load_n(&untimed_,__ATOMIC_RELAXED);}
    uint64_t submitted() const {return __atomic_load_n(&submitted_,__ATOMIC_RELAXED);}
    /* Whose connection it is (NativeAdrenoFrameLedger::open()), before its first job. 0: a process without a row of its own. */
    void setProcess(uint64_t who) const {process_=who;}
    uint64_t process() const {return process_;}
    /* What a connection of such a process has had of the GPU (NativeAdrenoSubmit::Account): NativeAdrenoSubmit under its Ring lock. */
    void noteRingUsed(uint64_t used) const {if(used>ring_used_)ring_used_=used;}
    uint64_t ringUsed() const {return ring_used_;}
    /* The connection's progress page (NativeAdrenoAbiProgress), a zeroed page the client maps read-only: attached once, when the
     * client first asks for it. What passed before is not on it, so those fences are WaitFence's to answer. NativeAdrenoSubmit
     * writes the queues under its Ring lock; closeProgress ends the page's use, whoever still has it mapped. */
    void attachProgress(NativeAdrenoAbiProgress *page,uint64_t generation)
    {
        __atomic_store_n(&page->issued,issued_,__ATOMIC_RELAXED);
        __atomic_store_n(&page->generation,generation,__ATOMIC_RELEASE);
        __atomic_store_n(&progress_,page,__ATOMIC_RELEASE);
    }
    void closeProgress()
    {if(NativeAdrenoAbiProgress *page=progress())__atomic_store_n(&page->generation,uint64_t(0),__ATOMIC_RELEASE);}
    /* Each accepted job's, before its client has the fence. The connection's lock is held, as for attachProgress. */
    void noteIssued(uint64_t sequence) const
    {issued_=sequence;if(NativeAdrenoAbiProgress *page=progress())raise(&page->issued,sequence);}
    void noteCompleted(uint32_t queue,uint64_t sequence) const
    {if(NativeAdrenoAbiProgress *page=progress())raise(&page->queues[queue].completed,sequence);}
    /* The accepted frees finished so far (NativeAdrenoAbiBoFreeReply). */
    void noteReclaimed(uint64_t sequence) const {if(NativeAdrenoAbiProgress *page=progress())raise(&page->reclaimed,sequence);}
    /* Before any completion at or past it. */
    void noteDiscarded(uint32_t queue,uint64_t sequence) const
    {if(NativeAdrenoAbiProgress *page=progress())raise(&page->queues[queue].discarded,sequence);}
private:
    NativeAdrenoAbiProgress *progress() const {return __atomic_load_n(&progress_,__ATOMIC_ACQUIRE);}
    static void raise(uint64_t *at,uint64_t value)
    {if(value>__atomic_load_n(at,__ATOMIC_RELAXED))__atomic_store_n(at,value,__ATOMIC_RELEASE);}
    NativeAdrenoAbiProgress *progress_=nullptr;
    mutable uint64_t gpu_ns_=0,untimed_=0,submitted_=0,ring_used_=0,process_=0,issued_=0;
};

/* Shared ABI flags. The caller owns the slot lock across reopen and the sweep, so a new
 * mount cannot acquire the old window while releaseAll unmaps and frees its last BOs. */
struct NativeAdrenoRecoveryGate {
    uint32_t lost=0,recovering=0;
    bool closed() const {return __atomic_load_n(&recovering,__ATOMIC_ACQUIRE)!=0;}
    bool deviceLost() const {return __atomic_load_n(&lost,__ATOMIC_ACQUIRE)!=0;}
    template<class ClearFence,class Reap>
    unsigned reopen(ClearFence clearFence,Reap reap) {
        if(__atomic_exchange_n(&lost,0u,__ATOMIC_ACQ_REL))clearFence();
        __atomic_store_n(&recovering,0u,__ATOMIC_RELEASE);
        return reap();
    }
};

/* Device-level fault plumbing of the publish shell (NativeAdrenoPublish.cpp), for the GPU interrupt and SMMU bottom halves, the
 * watchdog and the recovery (ARCHITECTURE 4.12.3, 4.13.4). All of them run in thread context (thread_call or a kernel thread),
 * never in an interrupt handler: they take the publish shell's locks. Before native_adreno_publish() they only count. */
#ifdef __cplusplus
extern "C" {
#endif
/* Record a CB0 fault: whose window holds FAR, or for FAR outside the windows whose jobs alone were on the ring. The SMMU ended the
 * access and the job goes on, so it costs nobody a recovery (the donor's too). */
struct A830SmmuFault;
void native_adreno_note_page_fault(const struct A830SmmuFault &fault);
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-21, 20261121-ws-crash CROSS-WINDOW.txt 4(a) D2): the state at the bottom half that found a CB0 fault (the poll:
 * up to a tick after the fault, FAR is sticky and the GPU kept running), for its "gpu fault detail" lines: the fences now and, when GX
 * was up (ibs), BR's [0] and BV's [1] IB1/IB2 base and dwords left and the BR ring read pointer. index: the fault's line number this
 * boot (1..lines). native_adreno_note_fault_detail adds whose jobs are in flight, what is mapped at FAR and FAR - 4 GiB and what the
 * command words at the IBs hold; it prints only, after native_adreno_note_page_fault, in the same thread context. */
struct NativeAdrenoFaultDetail {
    uint64_t far;
    uint32_t index,lines;
    uint8_t ring;                 /* the one the CP is on, with its own numbers */
    uint32_t completed,issued;
    bool ibs;
    uint32_t rptr;
    uint64_t ib1[2],ib2[2];
    uint32_t ib1_rem[2],ib2_rem[2];
    /* The UCHE client of the fault (UniXNU-piano, 20261208-gm-lane REA F1): A8XX_UCHE_CLIENT_PF read in the same GX window as the IBs
     * (uche: it was read; uche_pf its raw value) and the fault's FSYNR1 low byte (mid: 3 BR/BV, 8 LPAC), which picks the name table. */
    bool uche;
    uint8_t mid;
    uint32_t uche_pf;
};
void native_adreno_note_fault_detail(const NativeAdrenoFaultDetail *detail);
/* "uche_client_pf 0x<raw> (<client>)" for the detail's last line (the publish shell prefixes "fault detail <n>/<lines>: "), or
 * "uche_client_pf ?" when the register was not read (GX not up). The client is the register's bits 6:0 read through the table of
 * FSYNR1's mid (3: BR_/BV_ VFD SP VSC VPC HLSQ PC LRZ TP, then STCHE; 8: the LPAC SP, HLSQ and TP; the holes and every other index
 * "idx <n>"). Our own table of register facts. At most NativeAdrenoUcheClientBytes with the NUL. */
enum : unsigned {NativeAdrenoUcheClientBytes=48};
static inline void NativeAdrenoUcheClientText(char *out,const NativeAdrenoFaultDetail &d)
{
    static const char *const br_bv[17]={
        "BR_VFD","BR_SP","BR_VSC","BR_VPC","BR_HLSQ","BR_PC","BR_LRZ","BR_TP",
        "BV_VFD","BV_SP","BV_VSC","BV_VPC","BV_HLSQ","BV_PC","BV_LRZ","BV_TP","STCHE"};
    static const char *const lpac[8]={nullptr,"SP_LPAC",nullptr,nullptr,"HLSQ_LPAC",nullptr,nullptr,"TP_LPAC"};
    unsigned at=0;
    const auto put=[&](char c) {if(at+1<NativeAdrenoUcheClientBytes)out[at++]=c;};
    const auto text=[&](const char *s) {while(*s)put(*s++);};
    text("uche_client_pf ");
    if(!d.uche) {
        put('?');
    } else {
        text("0x");
        bool started=false;
        for(int shift=28;shift>=0;shift-=4) {
            const unsigned nibble=(d.uche_pf>>shift)&15;
            started=started || nibble || !shift;
            if(started)put("0123456789abcdef"[nibble]);
        }
        const unsigned idx=d.uche_pf&0x7f;
        const char *name=nullptr;
        if(d.mid==3 && idx<17)name=br_bv[idx];
        else if(d.mid==8 && idx<8)name=lpac[idx];
        text(" (");
        if(name)text(name);
        else {
            text("idx ");
            if(idx>=100)put(char('0'+idx/100));
            if(idx>=10)put(char('0'+idx/10%10));
            put(char('0'+idx%10));
        }
        put(')');
    }
    out[at]=0;
}
#endif
/* Global device loss, only when a recovery's own step failed (ARCHITECTURE 4.13.4): every connection's faults += 1, every later submission
 * fails with kIOReturnNotResponding, waiters return it, and newUserClient refuses new GPU connections. reason is an A830Reason
 * (recorded). A client's exit or a minute brings another try. */
void native_adreno_device_lost(uint32_t reason);
/* The recovery's part of the publish shell (A830Recovery, ARCHITECTURE 4.13.4):
 * begin: no submission reaches a ring, submissions and new connections wait. Nobody is at fault yet.
 * plan: once the GPU stopped. The job it stood in is given up when blame says a client's job can cause the fault, when the GPU stood in it
 *       at an earlier recovery that blamed nobody, or when it is faulted_fence, whose shaders still fault. Its queue goes with it, and
 *       those fences answer NativeAdrenoAbiFenceDiscarded; the program's other queues, and every other program, run again. Returns the
 *       jobs given up; *replayed those that run again. The program is charged one hang (never the render server), and at
 *       NativeAdrenoHangLimit its connection gets no more of the GPU.
 * end(true) places the jobs, records a suspend, reopens and reaps orphans under the slot lock. end(false) publishes final loss. Both wake the
 * waiters. */
void native_adreno_recovery_begin(void);
uint32_t native_adreno_recovery_plan(bool blame,uint32_t *replayed,uint32_t faulted_fence);
struct A830HangSnapshot;
void native_adreno_recovery_end(bool recovered,uint8_t cause,const struct A830HangSnapshot *snapshot);
#ifdef ADRENO830_MACOS
/* Last recovery event for machdep.piano_gpu_recovery. */
void native_adreno_recovery_event(char *out,size_t capacity);
/* UniXNU-piano (2026-11-22, test only: piano-gpu-fault-test=1, machdep.piano_gpu_fault_hold): the next submission of any live connection
 * of process pid starts with the hold (NativeAdrenoSubmit::armHold): the CP stops in that job, a real hang whose culprit is known.
 * Returns the connections armed (0: none of that process; nothing armed); name (optional, 20 bytes) gets the process's name. */
unsigned native_adreno_fault_hold(int pid,char *name);
#endif
/* retire_call of the GPU interrupt (fence interrupt, ARCHITECTURE 4.12.3 step 3 and 5.4 "回收"): releases the BO references of every
 * job the CP has passed, so completed work never pins buffers or job slots. Cheap when nothing completed. */
void native_adreno_retire_completed(void);
#ifdef __cplusplus
}
#endif
#endif
