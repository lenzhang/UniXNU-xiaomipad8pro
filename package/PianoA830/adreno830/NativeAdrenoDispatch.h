/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPATCH_H
#define NATIVE_ADRENO_DISPATCH_H

#include "A830CpTiming.h"

struct NativeAdrenoDispatchHistogram {
    static constexpr unsigned Bins=12;
    uint32_t bins[Bins]{},count=0,max=0;
    uint64_t total=0;

    static constexpr uint32_t ceiling(unsigned bin) {return 32u<<bin;}
    void add(uint32_t us)
    {
        unsigned bin=0;
        while(bin+1<Bins && us>ceiling(bin))++bin;
        ++bins[bin];
        ++count;
        total+=us;
        if(us>max)max=us;
    }
    uint32_t percentile(unsigned pct) const
    {
        if(!count)return 0;
        const uint64_t rank=(uint64_t(count)*pct+99)/100;
        uint64_t seen=0;
        for(unsigned bin=0;bin+1<Bins;++bin) {
            seen+=bins[bin];
            if(seen>=rank)return ceiling(bin)<max?ceiling(bin):max;
        }
        return max;
    }
};

struct NativeAdrenoDispatchStats {
    uint32_t display=0,ordinary=0,overtakes=0,fair=0,throttled=0,slots=0;
    uint32_t refresh_us=0,budget_us=0,depth=0,depths[8]{};
    uint64_t ordinary_us=0,estimated_us=0,actual_us=0;
    uint32_t measured=0,untimed=0,display_start_missed=0;
    NativeAdrenoDispatchHistogram throttle_wait,under,over,display_publish,display_start;
};

#ifdef ADRENO830_MACOS
bool native_adreno_dispatch_stats(NativeAdrenoDispatchStats &out);
void native_adreno_dispatch_refresh();
#endif

/* Serialized by the submit shell. A queued request lives on its calling
 * thread. The ledger is in hardware fence order, independent of software
 * selection order. A parked request has no BO references or fence.
 *
 * Ordinary work shares the GPU by time, not by count (start-time fair queuing). The unit is the process: all its connections keep
 * one clock, so a second queue brings no second share. A publication advances the clock by the job's estimate, its completion
 * replaces that by the measured time, and the lowest clock goes next; equal clocks take turns. A process that asks again after a
 * pause joins at the clock of the job served last, so it neither hoards idle time nor owes more than its own last job. A new
 * process joins one estimate behind that, so a stream of new processes cannot keep passing one that waits.
 * With no display owner nothing is held back: requests go to the ring as they come. */
template<unsigned JobSlots>
class NativeAdrenoDispatch {
    struct RecentMaximum {
        // Keep one CP timing slot window of valid completions, even across idle gaps.
        static constexpr unsigned Samples=a830cptiming::Slots;
        uint32_t samples[Samples]{},max=0;
        unsigned next=0;

        void add(uint32_t sample)
        {
            const uint32_t replaced=samples[next];
            samples[next]=sample;
            next=(next+1)%Samples;
            if(sample>=max)max=sample;
            else if(replaced==max) {
                max=sample;
                for(uint32_t previous:samples)if(previous>max)max=previous;
            }
        }
        void clear()
        {
            for(uint32_t &sample:samples)sample=0;
            max=0;
            next=0;
        }
    };

public:
    struct Connection {
        const void *task=nullptr;
        uint64_t last_ordinary=0;
        RecentMaximum service{};
        uint64_t clock_us=0;          /* the process' GPU time: the same in every connection of the task */
        Connection *next=nullptr;     /* the dispatcher's list, from the first request until detach() */
        bool joined=false;
    };
    struct Request {
        Connection *connection;
        Request *next=nullptr;
        uint64_t arrived_us=0;
        uint32_t budget_park_us=0;
        bool linked=false,ordinary_ahead=false,budget_parked=false;
    };
    struct Timing {
        uint32_t service_us=UINT32_MAX,queue_us=UINT32_MAX,framing_us=UINT32_MAX;
    };
    enum Turn {Wait, WaitBudget, WaitLedger, Publish};
    static constexpr unsigned DisplayBurst=4;
    // A faster mode can take effect while the FIFO still contains old work.
    static constexpr uint32_t FastestPeriodUs=1000000/144;

    constexpr NativeAdrenoDispatch()=default;
    NativeAdrenoDispatch(const NativeAdrenoDispatch &)=delete;
    NativeAdrenoDispatch &operator=(const NativeAdrenoDispatch &)=delete;

    const void *owner() const {return owner_;}
    uint64_t generation() const {return generation_;}
    uint32_t depth() const {return ordinary_depth_;}
    uint64_t outstandingUs() const {return ordinary_us_;}
    uint32_t budgetUs() const
    {
        const uint32_t period=period_us_<FastestPeriodUs?period_us_:FastestPeriodUs;
        // Split the usable frame equally until the display has a valid measurement.
        const uint32_t usable=framing_.max<period?period-framing_.max:0;
        const uint32_t display=display_service_.max?display_service_.max:usable/2;
        return display<usable?usable-display:0;
    }
    uint32_t estimateUs(const Connection &connection) const
    {
        if(connection.service.max)return padded(connection.service.max);
        // A new connection must reserve all the slack until it has a sample.
        const uint32_t budget=budgetUs();
        return budget?budget:1;
    }
    bool pending() const {return head_!=nullptr;}
    Request *next() const {return blocked()?nullptr:choose().request;}
    template<class Wake>
    void changed(Wake wake)
    {
        ++generation_;
        if(auto *request=next())wake(request);
    }
    template<class Wake>
    void wakeAll(Wake wake) const
    {
        for(Request *p=head_;p;p=p->next)wake(p);
    }
    template<class Wake>
    void wakeConnection(const Connection &connection,Wake wake) const
    {
        for(Request *p=head_;p;p=p->next)if(p->connection==&connection)wake(p);
    }
    bool setPeriod(uint32_t us)
    {
        const uint32_t period=us?us:FastestPeriodUs;
        if(period==period_us_)return false;
        period_us_=period;
        return true;
    }
    void setOwner(const void *owner)
    {
        if(owner_==owner)return;
        const void *previous=owner_;
        owner_=owner;
        ++owner_epoch_;
        display_run_=0;
        display_service_.clear();
        recount();
        for(Request *p=head_;p;p=p->next) {
            p->ordinary_ahead=isDisplay(p->connection) && ordinary_depth_;
            // Display work was not charged. What of it still waits competes from here on.
            if(previous && p->connection->task==previous)catchUp(*p->connection);
        }
    }
    template<class Wake>
    void append(Request &request,uint64_t now,Wake wake)
    {
        join(*request.connection);
        // A new connection joins the current round. Later arrivals cannot
        // continually take the turn of a connection already waiting.
        if(!request.connection->last_ordinary)request.connection->last_ordinary=ordinary_turn_;
        request.arrived_us=now;
        request.budget_park_us=0;
        request.budget_parked=false;
        request.ordinary_ahead=isDisplay(request.connection) && ordinary_depth_;
        *tail_=&request;
        tail_=&request.next;
        request.linked=true;
        changed(wake);
    }
    bool remove(Request &request)
    {
        if(!request.linked)return false;
        Request **link=&head_;
        while(*link!=&request)link=&(*link)->next;
        *link=request.next;
        if(!*link)tail_=link;
        request.next=nullptr;
        request.linked=false;
        if(request.budget_parked)stats_.throttle_wait.add(request.budget_park_us);
        if(!head_)display_run_=0;
        return true;
    }
    // Called when the object's last submit wrapper is gone. Its jobs
    // remain charged until their fences pass, with no reference to the object.
    void detach(Connection &connection)
    {
        for(unsigned i=0;i<count_;++i)if(job(i).connection==&connection)job(i).connection=nullptr;
        recount();
        for(Connection **link=&connections_;*link;link=&(*link)->next)if(*link==&connection) {
            *link=connection.next;
            connection.next=nullptr;
            connection.joined=false;
            break;
        }
    }
    void pause()
    {
        paused_=true;
        ++recovery_epoch_;
    }
    // The hardware keeps the surviving jobs' seqnos and their FIFO order.
    // The completed fence after restart drops the skipped prefix and any
    // replays already complete. Spanning a reset invalidates timing samples.
    void resume(uint32_t completed)
    {
        paused_=false;
        retire(completed,[](uint32_t,bool) {return Timing{};});
    }
    template<class Sample>
    bool retire(uint32_t completed,Sample sample)
    {
        if(paused_)return false;
        bool advanced=false;
        while(count_ && int32_t(completed-job(0).fence)>=0) {
            const Job &done=job(0);
            if(!isDisplay(done.connection)) {
                ordinary_us_-=done.charge_us;
                --ordinary_depth_;
            }
            oldest_=(oldest_+1)%Capacity;
            --count_;
            advanced=true;
            const Timing timing=done.recovery_epoch==recovery_epoch_?sample(done.fence,done.display_wait):Timing{};
            account(done,timing);
        }
        return advanced;
    }
    Turn select(Request &request,bool reserve=true)
    {
        if(active_ || paused_)return Wait;
        const Selection selected=choose();
        if(&request!=selected.request)return Wait;
        if(count_==Capacity)return WaitLedger;
        if(!selected.display && !fits(request))return WaitBudget;
        if(!reserve)return Publish;
        active_=&request;
        active_owner_epoch_=owner_epoch_;
        active_recovery_epoch_=recovery_epoch_;
        active_display_=selected.display;
        active_contended_=selected.contended;
        active_overtake_=selected.display && head_!=selected.request;
        active_charge_=estimateUs(*request.connection);
        return Publish;
    }
    void finish(uint32_t fence,bool retry,uint64_t published_us)
    {
        if(fence) {
            auto &request=*active_;
            const bool still_display=isDisplay(request.connection);
            const bool display_wait=active_display_ && still_display && active_owner_epoch_==owner_epoch_ &&
                (request.ordinary_ahead || ordinary_depth_);
            const uint32_t current_estimate=padded(request.connection->service.max);
            const uint32_t charge=current_estimate>active_charge_?current_estimate:active_charge_;
            // All previously tracked jobs were collected before reserve.
            // One new publication may race a retirement, including across reset.
            job(count_++)={request.connection,fence,charge,active_charge_,active_owner_epoch_,active_recovery_epoch_,
                          display_wait?duration(request.arrived_us,published_us):0,still_display?0:active_charge_,
                          active_display_,display_wait};
            if(!still_display) {
                if(request.connection->clock_us>fair_us_)fair_us_=request.connection->clock_us;
                setClock(*request.connection,request.connection->clock_us+active_charge_);
                ordinary_us_+=charge;
                ++ordinary_depth_;
                for(Request *p=head_;p;p=p->next)if(isDisplay(p->connection))p->ordinary_ahead=true;
                const unsigned bin=ordinary_depth_>=8?7:ordinary_depth_-1;
                ++stats_.depths[bin];
            }
            if(display_wait)stats_.display_publish.add(job(count_-1).publish_wait_us);
            if(active_display_) {
                ++stats_.display;
                if(active_overtake_)++stats_.overtakes;
                if(active_owner_epoch_==owner_epoch_) {
                    if(!active_contended_)display_run_=0;
                    else if(display_run_<DisplayBurst)++display_run_;
                }
            } else {
                request.connection->last_ordinary=++ordinary_turn_;
                ++stats_.ordinary;
                if(active_contended_)++stats_.fair;
                display_run_=0;
            }
        }
        if(!retry)remove(*active_);
        active_=nullptr;
    }
    void recordBudgetPark(Request &request,uint64_t start,uint64_t end)
    {
        if(!request.budget_parked) {
            ++stats_.throttled;
            request.budget_parked=true;
        }
        request.budget_park_us=duration(0,uint64_t(request.budget_park_us)+duration(start,end));
    }
    void snapshot(NativeAdrenoDispatchStats &out) const
    {
        out=stats_;
        out.depth=ordinary_depth_;
        out.ordinary_us=ordinary_us_;
        out.refresh_us=period_us_;
        out.budget_us=budgetUs();
    }

private:
    // Replay can free the slots of cancelled jobs before their replacement
    // NOP fences pass. Leave room for both sets and a publisher's receipt.
    // Reserve still checks capacity in case another reset overlaps them.
    static constexpr unsigned Capacity=2*JobSlots+1;
    struct Job {
        Connection *connection;
        uint32_t fence,charge_us,estimate_us,owner_epoch,recovery_epoch,publish_wait_us;
        uint32_t fair_us;             /* what the process' clock was advanced by; 0 for display work */
        bool display,display_wait;
    };
    struct Selection {
        Request *request;
        bool display,contended;
    };
    Job &job(unsigned index) {return jobs_[(oldest_+index)%Capacity];}
    const Job &job(unsigned index) const {return jobs_[(oldest_+index)%Capacity];}
    bool blocked() const {return active_ || paused_ || count_==Capacity;}
    bool isDisplay(const Connection *connection) const {return owner_ && connection && connection->task==owner_;}
    bool fits(const Request &request) const
    {
        // A non-preemptible job can use the empty ordinary ledger by itself.
        return !owner_ || !ordinary_depth_ || ordinary_us_+estimateUs(*request.connection)<=budgetUs();
    }
    static bool before(const Connection &a,const Connection &b)
    {
        return a.clock_us!=b.clock_us?a.clock_us<b.clock_us:a.last_ordinary<b.last_ordinary;
    }
    static bool together(const Connection &a,const Connection &b) {return &a==&b || (a.task && a.task==b.task);}
    void setClock(const Connection &connection,uint64_t us)
    {
        for(Connection *p=connections_;p;p=p->next)if(together(*p,connection))p->clock_us=us;
    }
    void catchUp(const Connection &connection)
    {
        if(connection.clock_us<fair_us_)setClock(connection,fair_us_);
    }
    void join(Connection &connection)
    {
        if(!connection.joined) {
            connection.clock_us=fair_us_+estimateUs(connection);
            for(const Connection *p=connections_;p;p=p->next)if(together(*p,connection)) {connection.clock_us=p->clock_us;break;}
            connection.next=connections_;
            connections_=&connection;
            connection.joined=true;
        }
        // One that already waits keeps what it is behind; it was not idle.
        for(const Request *p=head_;p;p=p->next)if(together(*p->connection,connection))return;
        catchUp(connection);
    }
    Selection choose() const
    {
        if(!owner_)return {head_,false,false};
        Request *display=nullptr,*ordinary=nullptr;
        for(Request *p=head_;p;p=p->next) {
            if(isDisplay(p->connection)) {
                if(!display)display=p;
            } else if(!ordinary || before(*p->connection,*ordinary->connection))ordinary=p;
        }
        const bool contended=display && ordinary;
        // Keep the earned ordinary turn across further display publications
        // while the ledger drains. Any display publication past the burst
        // is still behind an ordinary fence. Once it passes, the turn runs.
        const bool prefer_display=display && (!ordinary || display_run_<DisplayBurst || !fits(*ordinary));
        return {prefer_display?display:ordinary,prefer_display,contended};
    }
    void recount()
    {
        ordinary_depth_=0;
        ordinary_us_=0;
        for(unsigned i=0;i<count_;++i)if(!isDisplay(job(i).connection)) {
            ordinary_us_+=job(i).charge_us;
            ++ordinary_depth_;
        }
    }
    static uint32_t duration(uint64_t start,uint64_t end)
    {
        const uint64_t us=end>start?end-start:0;
        return us>UINT32_MAX?UINT32_MAX:uint32_t(us);
    }
    uint32_t padded(uint32_t service) const
    {
        return duration(0,uint64_t(service)+framing_.max);
    }
    void account(const Job &done,Timing timing)
    {
        if(done.display_wait) {
            if(timing.queue_us==UINT32_MAX)++stats_.display_start_missed;
            else stats_.display_start.add(duration(0,uint64_t(done.publish_wait_us)+timing.queue_us));
        }
        if(timing.service_us==UINT32_MAX) {
            ++stats_.untimed;
            return;
        }
        const uint32_t previous_framing=framing_.max;
        if(timing.framing_us!=UINT32_MAX)framing_.add(timing.framing_us);
        const uint32_t service=timing.service_us?timing.service_us:1;
        const uint32_t actual=padded(service);
        // The estimate stands for a job without a stamp, so unmeasured work still takes turns.
        if(done.fair_us && done.connection)
            setClock(*done.connection,done.connection->clock_us-done.fair_us+
                service+(timing.framing_us==UINT32_MAX?0:timing.framing_us));
        ++stats_.measured;
        stats_.estimated_us+=done.estimate_us;
        stats_.actual_us+=actual;
        if(actual>done.estimate_us)stats_.under.add(actual-done.estimate_us);
        else stats_.over.add(done.estimate_us-actual);
        if(done.display && done.owner_epoch==owner_epoch_)display_service_.add(service);
        const uint32_t previous_service=done.connection?done.connection->service.max:0;
        if(done.connection)done.connection->service.add(service);
        const bool framing_rose=framing_.max>previous_framing;
        if(!framing_rose && (!done.connection || service<=previous_service))return;
        for(unsigned i=0;i<count_;++i) {
            Job &pending=job(i);
            if(!pending.connection || (!framing_rose && pending.connection!=done.connection))continue;
            const uint32_t charge=padded(pending.connection->service.max);
            if(charge<=pending.charge_us)continue;
            if(!isDisplay(pending.connection))ordinary_us_+=charge-pending.charge_us;
            pending.charge_us=charge;
        }
    }

    Request *head_=nullptr,**tail_=&head_,*active_=nullptr;
    Connection *connections_=nullptr;
    const void *owner_=nullptr;
    uint64_t generation_=0,ordinary_turn_=1,ordinary_us_=0,fair_us_=0;
    uint32_t period_us_=FastestPeriodUs,owner_epoch_=0,recovery_epoch_=0;
    uint32_t active_charge_=0,active_owner_epoch_=0,active_recovery_epoch_=0;
    unsigned display_run_=0,ordinary_depth_=0,oldest_=0,count_=0;
    bool active_display_=false,active_contended_=false,active_overtake_=false,paused_=false;
    RecentMaximum display_service_,framing_;
    Job jobs_[Capacity]{};
    NativeAdrenoDispatchStats stats_{};
};
#endif
