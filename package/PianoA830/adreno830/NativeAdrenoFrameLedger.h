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
 * No lock, no allocation. open() and close() are serialized by the caller; everything else is atomic and may run anywhere. Each
 * counter is exact; a line is not a snapshot, its counters can differ by the jobs in progress on other CPUs. */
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
    NativeAdrenoFrameWrites,         /* shared surfaces written, summed over the jobs */
    NativeAdrenoFrameSurfaceCounts,  /* the counts above exist per surface too */
    NativeAdrenoFramePrivateWrites=NativeAdrenoFrameSurfaceCounts,   /* the same for surfaces the render server has not read */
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

/* A surface's part, in its record; all zero is a surface nobody wrote. */
struct NativeAdrenoFrameSurface {
    uint64_t state;     /* the last write's fence, its row (8 bits), the row's serial (16) and the flags below */
    uint32_t line;      /* 1 + its entry in the surface table; 0: none yet, NoLine: the table was full */
    uint32_t id,pages;
};

class NativeAdrenoFrameLedger {
    enum : uint64_t {Written=UINT64_C(1)<<56,Shared=UINT64_C(1)<<57,Read=UINT64_C(1)<<58};
    enum : uint32_t {NoLine=~0u};
    struct Row {
        uint32_t serial;        /* of the process that has the row; 0: free (the first rows: always) */
        int32_t pid;
        uint32_t connections;
        uint32_t closed;        /* the newest fence when the last connection closed */
        uint64_t order;         /* of that close; 0 while a connection is open */
        uint64_t writes;        /* the fences of the last two jobs that wrote a shared surface, the newer one on top */
        uint64_t counts[NativeAdrenoFrameCounts];
        bool render,settled;    /* settled: the meter accounted `closed` */
        char name[20];
    };
    struct Line {
        uint32_t serial;        /* 0: free, Claimed: being filled in */
        uint32_t id,pages,owner;   /* owner: row | serial << 16 of the last writer */
        uint64_t counts[NativeAdrenoFrameSurfaceCounts];
    };
    enum : uint32_t {Claimed=~0u};
    Row rows_[NativeAdrenoFrameRows];
    Line lines_[NativeAdrenoFrameSurfaces];
    uint64_t totals_[NativeAdrenoFrameTotals];
    uint64_t closes_;
    uint32_t serials_,line_serials_;

    static uint64_t get(const uint64_t &from) {return __atomic_load_n(&from,__ATOMIC_RELAXED);}
    static uint32_t get(const uint32_t &from) {return __atomic_load_n(&from,__ATOMIC_RELAXED);}
    static void add(uint64_t &to,uint64_t by=1) {if(by)__atomic_fetch_add(&to,by,__ATOMIC_RELAXED);}
    static bool later(uint32_t fence,uint32_t than) {return int32_t(fence-than)>0;}
    static uint32_t rowOf(uint64_t state) {return uint32_t(state>>32)&0xff;}
    static uint32_t serialOf(uint64_t state) {return uint32_t(state>>40)&0xffff;}
    /* The row that wrote; when another process has it by now, the one that took over its counts. */
    Row &writer(uint64_t state)
    {
        Row &row=rows_[rowOf(state)];
        return (get(row.serial)&0xffff)==serialOf(state)?row:rows_[NativeAdrenoFrameGone];
    }
    void count(uint64_t state,const NativeAdrenoFrameSurface &surface,NativeAdrenoFrameCount what)
    {
        add(writer(state).counts[what]);
        const uint32_t line=get(surface.line);
        if(line-1<NativeAdrenoFrameSurfaces)add(lines_[line-1].counts[what]);
    }
    /* This job writes a shared surface. The newest earlier job of the process that did; 0: none. */
    static uint32_t before(Row &row,uint32_t fence)
    {
        uint64_t old=get(row.writes);
        while(uint32_t(old>>32)!=fence) {
            const uint32_t newest=uint32_t(old>>32);
            if(__atomic_compare_exchange_n(&row.writes,&old,uint64_t(fence)<<32|newest,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED))
                return newest;
        }
        return uint32_t(old);
    }
    void takeLine(NativeAdrenoFrameSurface &surface)
    {
        for(uint32_t i=0;i<NativeAdrenoFrameSurfaces;++i) {
            Line &line=lines_[i];
            uint32_t free=0,none=0;
            if(get(line.serial) || !__atomic_compare_exchange_n(&line.serial,&free,uint32_t(Claimed),false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
                continue;
            for(auto &one:line.counts)__atomic_store_n(&one,uint64_t(0),__ATOMIC_RELAXED);
            __atomic_store_n(&line.id,surface.id,__ATOMIC_RELAXED);
            __atomic_store_n(&line.pages,surface.pages,__ATOMIC_RELAXED);
            __atomic_store_n(&line.owner,0u,__ATOMIC_RELAXED);
            uint32_t serial;
            do serial=__atomic_add_fetch(&line_serials_,1u,__ATOMIC_RELAXED); while(!serial || serial==Claimed);
            const bool mine=__atomic_compare_exchange_n(&surface.line,&none,i+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
            __atomic_store_n(&line.serial,mine?serial:0u,__ATOMIC_RELEASE);
            return;
        }
        uint32_t none=0;
        if(__atomic_compare_exchange_n(&surface.line,&none,uint32_t(NoLine),false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))
            add(totals_[NativeAdrenoFrameSurfacesFull]);
    }
    void setOwner(const NativeAdrenoFrameSurface &surface,uint64_t state)
    {
        const uint32_t line=get(surface.line);
        if(line-1<NativeAdrenoFrameSurfaces)
            __atomic_store_n(&lines_[line-1].owner,rowOf(state)|serialOf(state)<<16,__ATOMIC_RELAXED);
    }

public:
    /* A process opened a connection: its row. seen: the newest fence the queue meter accounted. A process has one row from its first
     * open to its last close; a pid that comes back may be another process, so that is a new row. */
    uint32_t open(int pid,const char *name,bool render,uint32_t seen)
    {
        char kept[sizeof Row::name]={};
        for(size_t i=0;name[i] && i+1<sizeof kept;++i)kept[i]=uint8_t(name[i])<' ' || name[i]==127?'?':name[i];
        uint32_t unused=0,oldest=0;
        for(uint32_t i=NativeAdrenoFrameFirst;i<NativeAdrenoFrameRows;++i) {
            Row &row=rows_[i];
            if(!row.serial) {if(!unused)unused=i;continue;}
            if(row.connections) {
                if(row.pid==pid && row.render==render && !memcmp(row.name,kept,sizeof kept)) {
                    __atomic_store_n(&row.connections,row.connections+1,__ATOMIC_RELAXED);
                    return i;
                }
                continue;
            }
            if(!row.settled)row.settled=!later(row.closed,seen);   /* its last jobs are counted */
            if(row.settled && (!oldest || row.order<rows_[oldest].order))oldest=i;
        }
        const uint32_t at=unused?unused:oldest;
        if(!at) {add(totals_[NativeAdrenoFrameRowsFull]);return NativeAdrenoFrameOther;}
        Row &row=rows_[at];
        __atomic_store_n(&row.serial,0u,__ATOMIC_RELEASE);   /* a reader drops what it copied from here on */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for(unsigned i=0;i<NativeAdrenoFrameCounts;++i)
            add(rows_[NativeAdrenoFrameGone].counts[i],__atomic_exchange_n(&row.counts[i],uint64_t(0),__ATOMIC_RELAXED));
        __atomic_store_n(&row.writes,uint64_t(0),__ATOMIC_RELAXED);
        __atomic_store_n(&row.pid,pid,__ATOMIC_RELAXED);
        __atomic_store_n(&row.render,render,__ATOMIC_RELAXED);
        for(size_t i=0;i<sizeof kept;++i)__atomic_store_n(&row.name[i],kept[i],__ATOMIC_RELAXED);
        __atomic_store_n(&row.connections,1u,__ATOMIC_RELAXED);
        row.settled=false;row.order=0;
        do ++serials_; while(!(serials_&0xffff));
        __atomic_store_n(&row.serial,serials_,__ATOMIC_RELEASE);
        return at;
    }
    /* issued: the newest fence of the ring. */
    void close(uint32_t at,uint32_t issued)
    {
        if(at<NativeAdrenoFrameFirst || at>=NativeAdrenoFrameRows)return;
        Row &row=rows_[at];
        if(!row.connections)return;
        __atomic_store_n(&row.connections,row.connections-1,__ATOMIC_RELAXED);
        if(row.connections)return;
        row.closed=issued;row.order=++closes_;
    }

    /* A job of this row with this fence writes the surface. */
    void wrote(NativeAdrenoFrameSurface &surface,uint32_t at,bool render,uint32_t fence)
    {
        Row &row=rows_[at];
        const uint64_t self=uint64_t(at)<<32|uint64_t(get(row.serial)&0xffff)<<40|fence;
        uint64_t old=get(surface.state),next;
        bool begins;
        do {
            const bool shared=old&Shared;
            begins=false;
            if(render)next=(old&Shared)|fence;   /* its own drawing is nobody's picture */
            else {
                next=self|Written|(old&Shared);
                /* Two connections can issue in one order and get here in the other: the newer fence stays. */
                if((old&Written) && later(uint32_t(old),fence))next=(next&~uint64_t(UINT32_MAX))|uint32_t(old);
                if(shared) {
                    const uint32_t between=before(row,fence);
                    begins=!(old&Written) || (old&Read) || ((old^self)>>32&0xffffff) || (between && later(between,uint32_t(old)));
                }
            }
        } while(!__atomic_compare_exchange_n(&surface.state,&old,next,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
        if(!(old&Shared)) {add(row.counts[NativeAdrenoFramePrivateWrites]);return;}
        if((begins || render) && (old&(Written|Read))==Written)count(old,surface,NativeAdrenoFrameReplaced);
        if(begins) {setOwner(surface,next);count(next,surface,NativeAdrenoFramePictures);}
        if(render)add(row.counts[NativeAdrenoFrameWrites]);
        else count(next,surface,NativeAdrenoFrameWrites);
    }
    /* A job of the render server with this fence holds the surface. */
    void read(NativeAdrenoFrameSurface &surface,uint32_t fence)
    {
        uint64_t old=get(surface.state);
        for(;;) {
            if(!(old&Written))return;
            if(!later(fence,uint32_t(old))) {add(totals_[NativeAdrenoFrameLateReads]);return;}
            if(old&Read) {count(old,surface,NativeAdrenoFrameReread);return;}
            if(!(old&Shared) && !get(surface.line))takeLine(surface);
            if(__atomic_compare_exchange_n(&surface.state,&old,old|Shared|Read,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED))break;
        }
        if(!(old&Shared)) {setOwner(surface,old);count(old,surface,NativeAdrenoFramePictures);}
        count(old,surface,NativeAdrenoFrameRead);
    }
    /* The surface's record goes away; no job is noted any more. */
    void freed(NativeAdrenoFrameSurface &surface)
    {
        const uint64_t old=get(surface.state);
        if((old&(Written|Shared|Read))==(Written|Shared))count(old,surface,NativeAdrenoFrameFreed);
        const uint32_t line=get(surface.line);
        if(line-1<NativeAdrenoFrameSurfaces)__atomic_store_n(&lines_[line-1].serial,0u,__ATOMIC_RELEASE);
    }
    void unlisted(uint32_t at) {add(rows_[at].counts[NativeAdrenoFrameUnlisted]);}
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

    uint64_t rowCount(uint32_t at,NativeAdrenoFrameCount what) const {return get(rows_[at].counts[what]);}
    uint64_t totalOf(unsigned which) const {return get(totals_[which]);}

    /* The text: a header, a "p" line per row that counted something or is open, an "s" line per shared surface, and the end line. The
     * name is last on its line, it may have spaces. us(ticks): microseconds. out(text,length): 0, or an error that ends it.
     * line: NativeAdrenoFrameLineBytes. */
    template<class Us,class Out> int print(char *line,uint64_t now_us,uint32_t issued,uint32_t accounted,Us us,Out out) const
    {
        using ull=unsigned long long;
        const size_t size=NativeAdrenoFrameLineBytes;
        const auto t=[this](unsigned which) {return (ull)totalOf(which);};
        const auto send=[&](int length) {return length>0 && size_t(length)<size?out(line,size_t(length)):-1;};
        int error=send(snprintf(line,size,"piano_gpu_frames 1 now_us=%llu fence=%u accounted=%u admitted=%llu/%llu/%llu/%llu mixed_us=%llu "
            "lost=%llu skipped=%llu late=%llu rows_full=%llu surfaces_full=%llu\n",(ull)now_us,issued,accounted,
            t(NativeAdrenoFrameAdmitted),t(NativeAdrenoFrameAdmitted+1),t(NativeAdrenoFrameAdmitted+2),t(NativeAdrenoFrameAdmitted+3),
            (ull)us(totalOf(NativeAdrenoFrameMixedTicks)),t(NativeAdrenoFrameLostJobs),t(NativeAdrenoFrameSkippedJobs),
            t(NativeAdrenoFrameLateReads),t(NativeAdrenoFrameRowsFull),t(NativeAdrenoFrameSurfacesFull)));
        unsigned rows=0,surfaces=0;
        for(uint32_t i=0;i<NativeAdrenoFrameRows && !error;++i) {
            const Row &row=rows_[i];
            const uint32_t serial=__atomic_load_n(&row.serial,__ATOMIC_ACQUIRE);
            if(i>=NativeAdrenoFrameFirst && !serial)continue;
            uint64_t c[NativeAdrenoFrameCounts],any=0;
            for(unsigned n=0;n<NativeAdrenoFrameCounts;++n)any|=c[n]=get(row.counts[n]);
            const uint32_t open=get(row.connections);
            if(!any && !open)continue;
            const char *role=i==NativeAdrenoFrameOther?"other":i==NativeAdrenoFrameDriver?"driver":i==NativeAdrenoFrameGone?"gone":
                __atomic_load_n(&row.render,__ATOMIC_RELAXED)?"ws":"app";
            char name[sizeof row.name];
            for(size_t n=0;n<sizeof name;++n)name[n]=__atomic_load_n(&row.name[n],__ATOMIC_RELAXED);
            const int length=snprintf(line,size,"p row=%u pid=%d role=%s open=%u pictures=%llu read=%llu replaced=%llu freed=%llu reread=%llu "
                "writes=%llu private_writes=%llu unlisted=%llu jobs=%llu untimed=%llu gpu_us=%llu name=%.19s\n",
                serial,__atomic_load_n(&row.pid,__ATOMIC_RELAXED),role,open,(ull)c[NativeAdrenoFramePictures],(ull)c[NativeAdrenoFrameRead],(ull)c[NativeAdrenoFrameReplaced],
                (ull)c[NativeAdrenoFrameFreed],(ull)c[NativeAdrenoFrameReread],(ull)c[NativeAdrenoFrameWrites],
                (ull)c[NativeAdrenoFramePrivateWrites],(ull)c[NativeAdrenoFrameUnlisted],(ull)c[NativeAdrenoFrameJobs],
                (ull)c[NativeAdrenoFrameUntimed],(ull)us(c[NativeAdrenoFrameTicks]),i<NativeAdrenoFrameFirst?role:name);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(get(row.serial)!=serial)continue;   /* given to another process meanwhile */
            ++rows;error=send(length);
        }
        for(uint32_t i=0;i<NativeAdrenoFrameSurfaces && !error;++i) {
            const Line &from=lines_[i];
            const uint32_t serial=__atomic_load_n(&from.serial,__ATOMIC_ACQUIRE);
            if(!serial || serial==Claimed)continue;
            uint64_t c[NativeAdrenoFrameSurfaceCounts];
            for(unsigned n=0;n<NativeAdrenoFrameSurfaceCounts;++n)c[n]=get(from.counts[n]);
            const uint32_t owner=get(from.owner),row=get(rows_[owner&0xff].serial);
            const int length=snprintf(line,size,"s line=%u id=%u row=%u kib=%llu pictures=%llu read=%llu replaced=%llu reread=%llu writes=%llu\n",
                serial,get(from.id),(row&0xffff)==owner>>16?row:0u,(ull)get(from.pages)*4,(ull)c[NativeAdrenoFramePictures],
                (ull)c[NativeAdrenoFrameRead],(ull)c[NativeAdrenoFrameReplaced],(ull)c[NativeAdrenoFrameReread],(ull)c[NativeAdrenoFrameWrites]);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(get(from.serial)!=serial)continue;
            ++surfaces;error=send(length);
        }
        return error?error:send(snprintf(line,size,"end rows=%u surfaces=%u\n",rows,surfaces));
    }
};
extern "C" {extern NativeAdrenoFrameLedger native_adreno_frame_ledger;}   /* Adreno830Status.cpp; zero is the empty state */
#endif
