/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-26, gpu-frame-ledger): how many pictures each process makes for the render server, how many of them it reads,
 * and whose jobs the GPU works on. Counters since boot, read with machdep.piano_gpu_frames.
 *
 * One place sees both sides of a hand-over in submission order: after a job was issued, NativeAdrenoUserClient::noteSurfaces reports
 * each IOSurface the job writes and each one it holds, and NativeAdrenoSurfaceSync.cpp has one record per surface for all processes.
 *
 * A picture is a run of writes of one process to one surface. A new one begins with the first write
 *   (a) after the render server read the surface, or
 *   (b) after a job in between, of the same process, wrote another shared surface, or
 *   (c) by another process than the one that wrote last.
 * So an upload, a render and a last-row copy in three jobs are one picture. Where the rule is wrong:
 *   - two pictures drawn over each other with no read and no other surface between them count as one (a single buffer);
 *   - two surfaces drawn alternately in several jobs each (A, B, A, B) count one picture per job, the unread ones as replaced.
 * `writes` (surfaces written, summed over the jobs) shows both: compare it with `pictures`.
 *
 * Shared: the render server read the surface at least once while another process' write was the last. Before that nothing is a picture:
 * a glyph atlas or a depth buffer never becomes one (`private_writes`). The first read counts the picture it finds. Pictures that were
 * overwritten before that first read are not known.
 *
 * Read: a job of the render server holds the surface, and the last write was another process' earlier job. The render server is the
 * connection NativeAdrenoPublish.cpp mount() marks (setRenderServer). A job that binds a surface without sampling it counts too.
 *
 * Not seen: whether a picture that was read reached the panel (compare rates with the display's flip ring); a surface the display scans
 * without the render server; what a CPU drew; the surfaces of a job without a complete manifest (`unlisted` jobs).
 *
 * pictures = read + replaced + freed + those not read yet (at most one per surface).
 *
 * GPU time is the queue meter's service time (A830Fence.h): from the later of a job's hand-over and the completion before it to its own
 * completion. Several completions seen at once share one time: when they are of one process it gets the time, otherwise nobody does
 * (`mixed_us`, and the jobs count as `untimed`).
 *
 * No lock, no allocation. open() and close() are serialized by the caller; everything else is atomic and may run anywhere.
 *
 * Cost: a Submit counts in the surface's line, one or two adds; a process' row is its own counts plus those of the lines it writes.
 * A line's counts move to the row when another process writes the surface or the surface goes away (fold), never on a Submit of the
 * usual kind. snapshot() copies everything between two folds; the counters in it can differ by the jobs in progress on other CPUs. */
#ifndef NATIVE_ADRENO_FRAME_LEDGER_H
#define NATIVE_ADRENO_FRAME_LEDGER_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>   /* snprintf */
#else
#include <stdio.h>
#endif

/* What a row counts. */
enum NativeAdrenoFrameCount : unsigned {
    NativeAdrenoFramePictures,       /* begun */
    NativeAdrenoFrameRead,           /* read by the render server at least once */
    NativeAdrenoFrameReplaced,       /* overwritten before it ever read them */
    NativeAdrenoFrameFreed,          /* the surface went away before it ever read them */
    NativeAdrenoFrameReread,         /* render server jobs that read a picture again */
    NativeAdrenoFrameWrites,         /* shared surfaces written, summed over the jobs; not the render server's */
    NativeAdrenoFramePrivateWrites,  /* the same for surfaces the render server has not read */
    NativeAdrenoFrameUnlisted,       /* jobs that hold an IOSurface and have no complete manifest: no surface of theirs is counted */
    NativeAdrenoFrameJobs,           /* jobs the queue meter accounted */
    NativeAdrenoFrameUntimed,        /* of them without a time of their own */
    NativeAdrenoFrameTicks,          /* service time, absolute time */
    NativeAdrenoFrameCounts
};
enum NativeAdrenoFrameTotal : unsigned {
    NativeAdrenoFrameMixedTicks,     /* service time of completions seen at once that belong to several processes */
    NativeAdrenoFrameLostJobs,       /* completions without their stamp: nobody's */
    NativeAdrenoFrameSkippedJobs,    /* fences a recovery forced; the time of the jobs it replays is not known either */
    NativeAdrenoFrameLateReads,      /* a read noted after a newer write of the surface: that picture counts as replaced */
    NativeAdrenoFrameRowsFull,       /* connections without a row: they count in the row "other" */
    NativeAdrenoFrameSurfacesFull,   /* shared surfaces without a line; they count in their process' row */
    NativeAdrenoFrameAdmitted,       /* swaps the display driver admitted, per lane */
    NativeAdrenoFrameTotals=NativeAdrenoFrameAdmitted+4
};
enum : uint32_t {
    /* The rows that are no process'. */
    NativeAdrenoFrameOther=0,        /* processes that found no free row */
    NativeAdrenoFrameDriver=1,       /* the driver's own jobs */
    NativeAdrenoFrameGone=2,         /* what the rows given to new processes had counted */
    NativeAdrenoFrameFirst=3,
    NativeAdrenoFrameRows=128,NativeAdrenoFrameSurfaces=128,
    NativeAdrenoFrameLineBytes=512
};
static_assert(NativeAdrenoFrameRows<=256,"a row fits the ring's stamp flags and the surface state");
/* The connection and ring need the slot only while the row is pinned by open or outstanding jobs.
 * Surfaces outlive both. Keep the full serial and slot together with the fence in one atomic transition. */
using NativeAdrenoFrameState=unsigned __int128;
static_assert(__atomic_always_lock_free(sizeof(NativeAdrenoFrameState),nullptr),"surface updates must be lock free");
constexpr uint32_t NativeAdrenoFrameRowOf(uint64_t who) {return who&0xff;}

/* A surface's part, in its record; all zero is a surface nobody wrote. */
struct NativeAdrenoFrameSurface {
    NativeAdrenoFrameState state;   /* fence and flags below, full writer in the high word */
    struct NativeAdrenoFrameLine *line;   /* in the ledger's table, from the first read on; null: none */
    uint32_t id,pages;
};

/* A shared surface's counts, two to a word so that a Submit adds once. They are the last writer's. */
struct NativeAdrenoFrameLine {
    uint32_t serial;            /* 0: free, all ones: being filled in */
    uint32_t id,pages;
    uint64_t owner;    /* owner: who wrote last */
    uint64_t made;              /* pictures << 32 | writes: 49 days at 1000 a second */
    uint64_t seen;              /* read << 32 | read again */
    uint64_t replaced;
};

class NativeAdrenoFrameLedger {
    using State=NativeAdrenoFrameState;
    using Surface=NativeAdrenoFrameSurface;
    using Line=NativeAdrenoFrameLine;
    /* In this order the masks a Submit tests (Written|Read, Read|Listed, Kept) are runs of bits, one instruction each. */
    enum : uint64_t {Written=UINT64_C(1)<<56,Read=UINT64_C(1)<<57,
        Listed=UINT64_C(1)<<58,     /* it has a line, and the line is for who wrote last */
        Unlined=UINT64_C(1)<<59,    /* the table was full */
        Shared=UINT64_C(1)<<60,
        Kept=Shared|Listed|Unlined,One=UINT64_C(1)<<32};
    struct Row {
        uint64_t identity;      /* low word: serial (zero if unused), high: surface credits in flight */
        uint32_t serial() const {return uint32_t(get(identity));}
        int32_t pid;
        uint32_t connections;
        uint32_t closed;        /* the newest fence when the last connection closed */
        uint64_t order;         /* of that close; 0 while a connection is open */
        uint64_t writes;        /* the fences of the last two jobs that wrote a shared surface, the newer one on top */
        uint64_t counts[NativeAdrenoFrameCounts];
        bool render,settled;    /* settled: the meter accounted `closed` */
        char name[20];
    };
    Row rows_[NativeAdrenoFrameRows];
    Line lines_[NativeAdrenoFrameSurfaces];
    uint64_t totals_[NativeAdrenoFrameTotals];
    uint64_t closes_,folds_begun_,folds_ended_;
    uint32_t serials_,line_serials_;

    static State get(const State &from) {return __atomic_load_n(&from,__ATOMIC_RELAXED);}
    static uint64_t get(const uint64_t &from) {return __atomic_load_n(&from,__ATOMIC_RELAXED);}
    static uint32_t get(const uint32_t &from) {return __atomic_load_n(&from,__ATOMIC_RELAXED);}
    static void add(uint64_t &to,uint64_t by=1) {if(by)__atomic_fetch_add(&to,by,__ATOMIC_RELAXED);}
    static bool later(uint32_t fence,uint32_t than) {return int32_t(fence-than)>0;}
    static uint64_t whoOf(State state) {return uint64_t(state>>64);}
    /* The row of who wrote; when another process has it by now, the one that took over its counts. */
    uint32_t rowOf(uint64_t who) const
    {
        const uint32_t at=NativeAdrenoFrameRowOf(who);
        return at<NativeAdrenoFrameRows && rows_[at].serial()==who>>8?at:uint32_t(NativeAdrenoFrameGone);
    }
    /* A surface without a line counts in the row at once. */
    __attribute__((noinline)) void unlined(uint64_t who,uint64_t made,uint64_t seen,uint64_t replaced,uint64_t freed=0)
    {
        /* Its writer may have exited. Pin before checking the serial, through the last credit.
         * A concurrent open can change only an unpinned identity. Neither side waits. */
        Row &row=rows_[NativeAdrenoFrameRowOf(who)];
        __atomic_fetch_add(&row.identity,uint64_t(One),__ATOMIC_ACQUIRE);
        uint64_t (&to)[NativeAdrenoFrameCounts]=rows_[rowOf(who)].counts;
        add(to[NativeAdrenoFramePictures],made>>32);add(to[NativeAdrenoFrameWrites],uint32_t(made));
        add(to[NativeAdrenoFrameRead],seen>>32);add(to[NativeAdrenoFrameReread],uint32_t(seen));
        add(to[NativeAdrenoFrameReplaced],replaced);add(to[NativeAdrenoFrameFreed],freed);
        __atomic_fetch_sub(&row.identity,uint64_t(One),__ATOMIC_RELEASE);
    }
    void foldBegin() {__atomic_fetch_add(&folds_begun_,UINT64_C(1),__ATOMIC_RELAXED);__atomic_thread_fence(__ATOMIC_SEQ_CST);}
    void foldEnd() {__atomic_fetch_add(&folds_ended_,UINT64_C(1),__ATOMIC_RELEASE);}
    uint32_t lineSerial()
    {
        uint32_t serial;
        do serial=__atomic_add_fetch(&line_serials_,1u,__ATOMIC_RELAXED); while(!(serial+1) || !serial);
        return serial;
    }
    /* The line's counts go to its writer's row. It starts again at zero, so it is another line for who reads the text (serial; 0: free). */
    void fold(Line &line,uint64_t owner,uint32_t serial)
    {
        foldBegin();
        const auto take=[](uint64_t &word) {return __atomic_exchange_n(&word,UINT64_C(0),__ATOMIC_RELAXED);};
        unlined(get(line.owner),take(line.made),take(line.seen),take(line.replaced));
        __atomic_store_n(&line.owner,owner,__ATOMIC_RELAXED);
        __atomic_store_n(&line.serial,serial,__ATOMIC_RELEASE);
        foldEnd();
    }
    /* The render server reads the surface for the first time. */
    __attribute__((noinline)) void takeLine(Surface &surface,uint64_t who)
    {
        for(Line &line:lines_) {
            uint32_t free=0;
            if(get(line.serial) || !__atomic_compare_exchange_n(&line.serial,&free,~0u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
            __atomic_store_n(&line.made,UINT64_C(0),__ATOMIC_RELAXED);
            __atomic_store_n(&line.seen,UINT64_C(0),__ATOMIC_RELAXED);
            __atomic_store_n(&line.replaced,UINT64_C(0),__ATOMIC_RELAXED);
            __atomic_store_n(&line.id,surface.id,__ATOMIC_RELAXED);
            __atomic_store_n(&line.pages,surface.pages,__ATOMIC_RELAXED);
            __atomic_store_n(&line.owner,who,__ATOMIC_RELAXED);
            __atomic_store_n(&line.serial,lineSerial(),__ATOMIC_RELEASE);
            Line *none=nullptr;
            if(!__atomic_compare_exchange_n(&surface.line,&none,&line,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))
                __atomic_store_n(&line.serial,0u,__ATOMIC_RELEASE);
            return;
        }
        if(!(__atomic_fetch_or(&surface.state,uint64_t(Unlined),__ATOMIC_RELAXED)&Unlined))add(totals_[NativeAdrenoFrameSurfacesFull]);
    }
    /* What is not a picture read again. old: the state found, written by a process. */
    __attribute__((noinline)) void readSlow(Surface &surface,State old,uint32_t fence)
    {
        while(!(old&Read)) {
            if(!(old&Written))return;
            if(!later(fence,uint32_t(old))) {add(totals_[NativeAdrenoFrameLateReads]);return;}
            if(!(old&(Shared|Unlined)) && !__atomic_load_n(&surface.line,__ATOMIC_ACQUIRE)) {
                takeLine(surface,whoOf(old));
                old=get(surface.state);
                continue;
            }
            Line *const line=__atomic_load_n(&surface.line,__ATOMIC_ACQUIRE);
            if(__atomic_compare_exchange_n(&surface.state,&old,old|Shared|Read|(line?Listed:Unlined),true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {
                const uint64_t made=old&Shared?0:uint64_t(One);   /* the first read finds a picture nobody counted */
                if(!line) {unlined(whoOf(old),made,One,0);return;}
                if(made) {
                    if(get(line->owner)!=whoOf(old))setOwner(*line,whoOf(old));
                    add(line->made,made);
                }
                add(line->seen,One);
                return;
            }
        }
        if(!later(fence,uint32_t(old))) {add(totals_[NativeAdrenoFrameLateReads]);return;}
        if(Line *line=__atomic_load_n(&surface.line,__ATOMIC_ACQUIRE))add(line->seen);
        else unlined(whoOf(old),0,1,0);
    }
    /* The render server or another process wrote last, or the surface has no line. Two processes that write it at once can get each
     * other's picture. */
    __attribute__((noinline)) void wroteSlow(Surface &surface,State old,uint64_t who,uint32_t between)
    {
        const bool begins=whoOf(old)!=who || (old&(Written|Read))!=Written || later(between,uint32_t(old));
        const bool lost=begins && (old&(Written|Read))==Written;
        const uint64_t made=(begins?uint64_t(One):0)+1;
        Line *const line=__atomic_load_n(&surface.line,__ATOMIC_ACQUIRE);
        if(!line) {if(lost)unlined(whoOf(old),0,0,1);unlined(who,made,0,0);return;}
        if(lost)add(line->replaced);
        if(get(line->owner)!=who)setOwner(*line,who);
        add(line->made,made);
    }
    void setOwner(Line &line,uint64_t who) {fold(line,who,lineSerial());}

public:
    /* A process opened a connection: who it is. seen: the newest fence the queue meter accounted. A process has one row from its first
     * open to its last close; a pid that comes back may be another process, so that is a new row. */
    uint64_t open(int pid,const char *name,bool render,uint32_t seen)
    {
        char kept[sizeof Row::name]={};
        for(size_t i=0;name[i] && i+1<sizeof kept;++i)kept[i]=uint8_t(name[i])<' ' || name[i]==127?'?':name[i];
        uint32_t at;
        for(;;) {
            uint32_t unused=0,oldest=0;
            for(uint32_t i=NativeAdrenoFrameFirst;i<NativeAdrenoFrameRows;++i) {
                Row &row=rows_[i];
                if(!row.serial()) {if(!unused)unused=i;continue;}
                if(row.connections) {
                    if(row.pid==pid && row.render==render && !memcmp(row.name,kept,sizeof kept)) {
                        __atomic_store_n(&row.connections,row.connections+1,__ATOMIC_RELAXED);
                        return i|uint64_t(row.serial())<<8;
                    }
                    continue;
                }
                if(!row.settled && !later(row.closed,seen))__atomic_store_n(&row.settled,true,__ATOMIC_RELAXED);   /* its last jobs are counted */
                if(row.settled && !(get(row.identity)>>32) && (!oldest || row.order<rows_[oldest].order))oldest=i;
            }
            at=unused?unused:oldest;
            /* Never reissue a serial, including at exhaustion. Excess connections use other. */
            if(!at || serials_==UINT32_MAX) {add(totals_[NativeAdrenoFrameRowsFull]);return NativeAdrenoFrameOther;}
            foldBegin();
            uint64_t idle=rows_[at].serial();
            if(__atomic_compare_exchange_n(&rows_[at].identity,&idle,uint64_t(serials_+1),false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))break;
            foldEnd();   /* a surface of its last process is being counted there just now: look for another row */
        }
        Row &row=rows_[at];
        __atomic_store_n(&serials_,serials_+1,__ATOMIC_RELAXED);
        for(unsigned i=0;i<NativeAdrenoFrameCounts;++i)
            add(rows_[NativeAdrenoFrameGone].counts[i],__atomic_exchange_n(&row.counts[i],uint64_t(0),__ATOMIC_RELAXED));
        __atomic_store_n(&row.writes,uint64_t(seen)<<32|seen,__ATOMIC_RELAXED);   /* before all of its jobs */
        __atomic_store_n(&row.pid,pid,__ATOMIC_RELAXED);
        __atomic_store_n(&row.render,render,__ATOMIC_RELAXED);
        for(size_t i=0;i<sizeof kept;++i)__atomic_store_n(&row.name[i],kept[i],__ATOMIC_RELAXED);
        __atomic_store_n(&row.connections,1u,__ATOMIC_RELAXED);
        foldEnd();
        __atomic_store_n(&row.settled,false,__ATOMIC_RELAXED);__atomic_store_n(&row.order,uint64_t(0),__ATOMIC_RELAXED);
        return at|uint64_t(serials_)<<8;
    }
    /* issued: the newest fence of the ring. */
    void close(uint64_t who,uint32_t issued)
    {
        const uint32_t at=NativeAdrenoFrameRowOf(who);
        if(at<NativeAdrenoFrameFirst || at>=NativeAdrenoFrameRows || rowOf(who)!=at)return;
        Row &row=rows_[at];
        if(!row.connections)return;
        __atomic_store_n(&row.connections,row.connections-1,__ATOMIC_RELAXED);
        if(row.connections)return;
        __atomic_store_n(&row.closed,issued,__ATOMIC_RELAXED);__atomic_store_n(&closes_,closes_+1,__ATOMIC_RELAXED);
        __atomic_store_n(&row.order,closes_,__ATOMIC_RELAXED);
    }

    /* A job of this process with this fence writes the surface. */
    void wrote(Surface &surface,uint64_t writer,uint32_t fence)
    {
        const uint32_t at=NativeAdrenoFrameRowOf(writer);
        Row &row=rows_[at];
        const uint64_t who=uint64_t(row.serial())<<8|at;   /* pinned until the submitting connection closes */
        const State self=State(who)<<64|Written|fence;
        State old=__atomic_load_n(&surface.state,__ATOMIC_ACQUIRE);
        while(!(old&Shared))
            if(__atomic_compare_exchange_n(&surface.state,&old,self|(old&Unlined),true,__ATOMIC_RELAXED,__ATOMIC_ACQUIRE)) {
                add(row.counts[NativeAdrenoFramePrivateWrites]);
                return;
            }
        /* The newest earlier job of the process that wrote a shared surface. Two connections that get here at once can hide one from
         * each other: a picture more or less, no more. */
        const uint64_t writes=get(row.writes);
        uint32_t between=uint32_t(writes>>32);
        if(between==fence)between=uint32_t(writes);
        else __atomic_store_n(&row.writes,uint64_t(fence)<<32|between,__ATOMIC_RELAXED);
        uint32_t newest;
        do {
            /* Two connections can issue in one order and get here in the other: the newer fence stays. */
            newest=fence;
            if(__builtin_expect(later(uint32_t(old),fence),0) && (old&Written))newest=uint32_t(old);
        } while(!__atomic_compare_exchange_n(&surface.state,&old,State(who)<<64|Written|newest|(uint64_t(old)&Kept),true,
            __ATOMIC_RELAXED,__ATOMIC_ACQUIRE));
        if(__builtin_expect(whoOf(old)!=who || !(old&Written) || !(old&Listed),0)) {wroteSlow(surface,old,who,between);return;}
        Line &line=*__atomic_load_n(&surface.line,__ATOMIC_RELAXED);
        uint64_t made=1;
        if((old&Read) || later(between,uint32_t(old))) {
            made+=One;
            if(!(old&Read))__atomic_fetch_add(&line.replaced,UINT64_C(1),__ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&line.made,made,__ATOMIC_RELAXED);
    }
    /* A job of the render server with this fence writes the surface. Its own drawing is nobody's picture. */
    void covered(Surface &surface,uint32_t fence)
    {
        State old=get(surface.state);
        do {
            /* The app can report a newer write before this notification, including on a retry. */
            if(!(old&Written) || !later(fence,uint32_t(old)))return;
        } while(!__atomic_compare_exchange_n(&surface.state,&old,(old&Kept)|fence,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
        if((old&(Written|Shared|Read))!=(Written|Shared))return;
        if(Line *line=__atomic_load_n(&surface.line,__ATOMIC_ACQUIRE))add(line->replaced);
        else unlined(whoOf(old),0,0,1);
    }
    /* A job of the render server with this fence holds the surface. */
    void read(Surface &surface,uint32_t fence)
    {
        const State old=__atomic_load_n(&surface.state,__ATOMIC_ACQUIRE);
        if((old&Read) && (old&Listed) && later(fence,uint32_t(old)))
            __atomic_fetch_add(&__atomic_load_n(&surface.line,__ATOMIC_RELAXED)->seen,UINT64_C(1),__ATOMIC_RELAXED);
        else if(old&Written)readSlow(surface,old,fence);
    }
    /* The surface's record goes away; no job is noted any more. */
    void freed(Surface &surface)
    {
        const State old=get(surface.state);
        if((old&(Written|Shared|Read))==(Written|Shared))unlined(whoOf(old),0,0,0,1);
        if(Line *line=surface.line)fold(*line,0,0);
    }
    void unlisted(uint64_t who) {add(rows_[NativeAdrenoFrameRowOf(who)].counts[NativeAdrenoFrameUnlisted]);}
    void total(unsigned which,uint64_t by=1) {add(totals_[which],by);}
    void admitted(uint32_t lane) {if(lane<4)add(totals_[NativeAdrenoFrameAdmitted+lane]);}

    /* The completions one pass of the queue meter accounts (one pass at a time). */
    class Pass {
        NativeAdrenoFrameLedger &ledger_;
        uint64_t ticks_=0;
        uint32_t row_=NativeAdrenoFrameRows,lost_=0;   /* row_: NativeAdrenoFrameRows: none yet */
        bool mixed_=false;
    public:
        explicit Pass(NativeAdrenoFrameLedger &ledger) : ledger_(ledger) {}
        void job(uint32_t row,uint64_t ticks)
        {
            mixed_=mixed_ || (row_!=NativeAdrenoFrameRows && row_!=row);
            row_=row;ticks_+=ticks;
            ledger_.tally(row,NativeAdrenoFrameJobs);
        }
        void lost(uint32_t jobs) {lost_+=jobs;}
        /* each(untimed): calls untimed(row) for every job of the pass again. */
        template<class Each> void end(Each each)
        {
            if(lost_)ledger_.total(NativeAdrenoFrameLostJobs,lost_);
            if(row_==NativeAdrenoFrameRows)return;
            if(!mixed_ && !lost_) {ledger_.tally(row_,NativeAdrenoFrameTicks,ticks_);return;}
            ledger_.total(NativeAdrenoFrameMixedTicks,ticks_);
            each([this](uint32_t row) {ledger_.tally(row,NativeAdrenoFrameUntimed);});
        }
    };
    void tally(uint32_t at,NativeAdrenoFrameCount what,uint64_t by=1) {add(rows_[at].counts[what],by);}

    /* A row with the lines it writes. */
    __attribute__((noinline)) uint64_t rowCount(uint32_t at,NativeAdrenoFrameCount what) const
    {
        uint64_t sum=get(rows_[at].counts[what]);
        for(const Line &line:lines_)
            if(what<=NativeAdrenoFrameWrites && listed(line) && rowOf(get(line.owner))==at)sum+=lineCount(line,what);
        return sum;
    }
    uint64_t totalOf(unsigned which) const {return get(totals_[which]);}
    /* Everything as it was between two folds. False: folds all the time, try again later. */
    bool snapshot(NativeAdrenoFrameLedger &to) const
    {
        static_assert(sizeof(NativeAdrenoFrameLedger)%8==0 && alignof(NativeAdrenoFrameLedger)==8,"copied word by word");
        for(unsigned tries=0;tries<100;++tries) {
            const uint64_t ended=__atomic_load_n(&folds_ended_,__ATOMIC_ACQUIRE);
            const auto *from=reinterpret_cast<const uint64_t *>(this);
            auto *out=reinterpret_cast<uint64_t *>(&to);
            for(size_t i=0;i<sizeof *this/8;++i)out[i]=__atomic_load_n(from+i,__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(__atomic_load_n(&folds_begun_,__ATOMIC_RELAXED)==ended)return true;
        }
        return false;
    }

    /* The text of a snapshot: a header, a "p" line per row that counted something or is open, an "s" line per shared surface, and the end
     * line. The name is last on its line, it may have spaces. us(ticks): microseconds. out(text,length): 0, or an error that ends it.
     * line: NativeAdrenoFrameLineBytes. */
    template<class Us,class Out> __attribute__((noinline)) int print(char *line,uint64_t now_us,uint32_t issued,uint32_t accounted,Us us,Out out) const
    {
        using ull=unsigned long long;
        const size_t size=NativeAdrenoFrameLineBytes;
        const auto t=[this](unsigned which) {return (ull)totals_[which];};
        const auto send=[&](int length) {return length>0 && size_t(length)<size?out(line,size_t(length)):-1;};
        int error=send(snprintf(line,size,"piano_gpu_frames 1 now_us=%llu fence=%u accounted=%u admitted=%llu/%llu/%llu/%llu mixed_us=%llu "
            "lost=%llu skipped=%llu late=%llu rows_full=%llu surfaces_full=%llu\n",(ull)now_us,issued,accounted,
            t(NativeAdrenoFrameAdmitted),t(NativeAdrenoFrameAdmitted+1),t(NativeAdrenoFrameAdmitted+2),t(NativeAdrenoFrameAdmitted+3),
            (ull)us(totals_[NativeAdrenoFrameMixedTicks]),t(NativeAdrenoFrameLostJobs),t(NativeAdrenoFrameSkippedJobs),
            t(NativeAdrenoFrameLateReads),t(NativeAdrenoFrameRowsFull),t(NativeAdrenoFrameSurfacesFull)));
        unsigned rows=0,surfaces=0;
        for(uint32_t i=0;i<NativeAdrenoFrameRows && !error;++i) {
            const Row &row=rows_[i];
            uint64_t c[NativeAdrenoFrameCounts],any=row.connections;
            for(unsigned n=0;n<NativeAdrenoFrameCounts;++n)any|=c[n]=rowCount(i,NativeAdrenoFrameCount(n));
            if(!any)continue;
            const char *role=i==NativeAdrenoFrameOther?"other":i==NativeAdrenoFrameDriver?"driver":i==NativeAdrenoFrameGone?"gone":
                row.render?"ws":"app";
            ++rows;
            error=send(snprintf(line,size,"p row=%u pid=%d role=%s open=%u pictures=%llu read=%llu replaced=%llu freed=%llu reread=%llu "
                "writes=%llu private_writes=%llu unlisted=%llu jobs=%llu untimed=%llu gpu_us=%llu name=%.19s\n",
                row.serial(),row.pid,role,row.connections,(ull)c[NativeAdrenoFramePictures],(ull)c[NativeAdrenoFrameRead],
                (ull)c[NativeAdrenoFrameReplaced],(ull)c[NativeAdrenoFrameFreed],(ull)c[NativeAdrenoFrameReread],(ull)c[NativeAdrenoFrameWrites],
                (ull)c[NativeAdrenoFramePrivateWrites],(ull)c[NativeAdrenoFrameUnlisted],(ull)c[NativeAdrenoFrameJobs],
                (ull)c[NativeAdrenoFrameUntimed],(ull)us(c[NativeAdrenoFrameTicks]),i<NativeAdrenoFrameFirst?role:row.name));
        }
        for(const Line &from:lines_) {
            if(error || !listed(from))continue;
            ++surfaces;
            error=send(snprintf(line,size,"s line=%u id=%u row=%u kib=%llu pictures=%u read=%u replaced=%llu reread=%u writes=%u\n",
                from.serial,from.id,rows_[rowOf(from.owner)].serial(),(ull)from.pages*4,unsigned(from.made>>32),unsigned(from.seen>>32),
                (ull)from.replaced,unsigned(from.seen),unsigned(from.made)));
        }
        return error?error:send(snprintf(line,size,"end rows=%u surfaces=%u\n",rows,surfaces));
    }

private:
    static bool listed(const Line &line) {const uint32_t serial=get(line.serial);return serial && serial+1;}
    static uint64_t lineCount(const Line &line,NativeAdrenoFrameCount what)
    {
        switch(what) {
        case NativeAdrenoFramePictures:return get(line.made)>>32;
        case NativeAdrenoFrameWrites:return uint32_t(get(line.made));
        case NativeAdrenoFrameRead:return get(line.seen)>>32;
        case NativeAdrenoFrameReread:return uint32_t(get(line.seen));
        case NativeAdrenoFrameReplaced:return get(line.replaced);
        default:return 0;
        }
    }
};
extern "C" {extern NativeAdrenoFrameLedger native_adreno_frame_ledger;}   /* Adreno830Status.cpp; zero is the empty state */
#endif
