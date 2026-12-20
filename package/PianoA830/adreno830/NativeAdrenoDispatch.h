/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPATCH_H
#define NATIVE_ADRENO_DISPATCH_H

#include <stdint.h>

struct NativeAdrenoDispatchStats {
    uint32_t display=0,ordinary=0,overtakes=0,fair=0,throttled=0;
};

#ifdef ADRENO830_MACOS
bool native_adreno_dispatch_stats(NativeAdrenoDispatchStats &out);
#endif

/* The macOS submit shell serializes this state. Requests live on the calling
 * threads' stacks, with their connections pinned. Only the chosen thread
 * may attempt publication. A parked request has no BO references or fence. */
class NativeAdrenoDispatch {
public:
    struct Request {
        const void *task;
        const void *connection=nullptr;
        Request *next=nullptr;
        bool linked=false;
    };
    enum Turn {Wait, WaitFence, Publish};
    static constexpr unsigned DisplayBurst=4;
    constexpr NativeAdrenoDispatch()=default;
    NativeAdrenoDispatch(const NativeAdrenoDispatch &)=delete;
    NativeAdrenoDispatch &operator=(const NativeAdrenoDispatch &)=delete;

    const void *owner() const {return owner_;}
    bool pending() const {return head_!=nullptr;}
    uint64_t generation() const {return generation_;}
    Request *next() const {return active_?nullptr:choose().request;}
    template<class Wake>
    void changed(Wake wake)
    {
        ++generation_;
        if(auto *request=next())wake(request);
    }
    template<class Wake>
    void wakeConnection(const void *connection,Wake wake) const
    {
        for(Request *p=head_;p;p=p->next)if(p->connection==connection)wake(p);
    }
    void setOwner(const void *owner)
    {
        if(owner_!=owner) {owner_=owner;display_run_=0;}
    }
    void append(Request &request)
    {
        *tail_=&request;
        tail_=&request.next;
        request.linked=true;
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
        if(!head_)display_run_=0;
        return true;
    }

    Turn select(Request &request,uint32_t completed,uint32_t &fence,bool reserve=true)
    {
        if(active_)return Wait;
        if(ordinary_fence_ && int32_t(completed-ordinary_fence_)>=0)ordinary_fence_=0;
        const Selection selected=choose();
        if(&request!=selected.request)return Wait;
        if(selected.display && !selected.contended)display_run_=0;
        // Retain at most one published ordinary job once the display has
        // an owner. A display job can still enter immediately behind it.
        if(!selected.display && owner_ && ordinary_fence_) {
            fence=ordinary_fence_;
            ++stats_.throttled;
            return WaitFence;
        }
        if(!reserve)return Publish;
        active_=&request;
        active_owner_=owner_;
        active_display_=selected.display;
        active_contended_=selected.contended;
        active_overtake_=selected.display && head_!=selected.request;
        return Publish;
    }
    void finish(uint32_t fence,bool retry)
    {
        if(fence) {
            if(active_display_) {
                ++stats_.display;
                if(active_overtake_)++stats_.overtakes;
                if(active_contended_ && active_owner_==owner_)++display_run_;
            } else {
                ordinary_fence_=fence;
                ++stats_.ordinary;
                if(active_contended_)++stats_.fair;
                display_run_=0;
            }
        }
        if(!retry)remove(*active_);
        active_=nullptr;
    }

    NativeAdrenoDispatchStats stats() const {return stats_;}

private:
    struct Selection {
        Request *request;
        bool display,contended;
    };
    Selection choose() const
    {
        if(!owner_)return {head_,false,false};
        Request *display=nullptr,*ordinary=nullptr;
        for(Request *p=head_;p;p=p->next) {
            if(p->task==owner_) {
                if(!display)display=p;
            } else if(!ordinary)ordinary=p;
            if(ordinary && display)break;
        }
        const bool contended=display && ordinary;
        const bool prefer_display=display && (!ordinary || display_run_<DisplayBurst);
        return {prefer_display?display:ordinary,prefer_display,contended};
    }
    Request *head_=nullptr,**tail_=&head_,*active_=nullptr;
    const void *owner_=nullptr,*active_owner_=nullptr;
    uint64_t generation_=0;
    uint32_t ordinary_fence_=0;
    unsigned display_run_=0;
    bool active_display_=false,active_contended_=false,active_overtake_=false;
    NativeAdrenoDispatchStats stats_{};
};
#endif
