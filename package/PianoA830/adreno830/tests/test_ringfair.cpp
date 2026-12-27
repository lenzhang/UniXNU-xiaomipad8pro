/* SPDX-License-Identifier: MIT */
/* The ring shared by time (NativeAdrenoDispatch.h): programs that keep the GPU busy get equal GPU time whatever the length of their
 * jobs, however many queues they open and however wrong their first estimate is; an idle program hoards nothing; a stream of new
 * programs passes nobody who waits; the wait of a ready queue is bounded; the display is not charged. The simulated CP runs the
 * jobs in ring order, one at a time, and stamps their real times. */
#include "NativeAdrenoDispatch.h"
#include "NativeAdrenoFenceSeq.h"
#include <cassert>
#include <cstdio>
#include <deque>
#include <vector>

using Dispatch=NativeAdrenoDispatch<76>;
constexpr uint32_t framing=100;

/* One queue of a program: a thread that submits its next job as soon as the last one is published. */
struct Queue {
    Dispatch::Connection connection;
    Dispatch::Request request{&connection};
    uint32_t job_us;
    uint64_t gpu_us=0,ready=0,longest_wait=0;
    unsigned jobs=0;
    Queue(const void *task,uint32_t us) : connection{task},job_us(us) {}
};

struct Ring {
    struct Job {Queue *queue;uint32_t fence,us;};
    Dispatch dispatch;
    std::deque<Job> jobs;
    int display=0;
    uint32_t issued=0;
    uint64_t now=1000;

    Ring() {dispatch.setOwner(&display);dispatch.setPeriod(1000000/120);}
    void ready(Queue &queue)
    {
        queue.ready=now;
        dispatch.append(queue.request,now,[](auto *) {});
    }
    /* Publishes everything that may go now. */
    void publish(std::vector<Queue *> &queues,bool again=true)
    {
        for(bool any=true;any;) {
            any=false;
            for(Queue *queue:queues) {
                if(!queue->request.linked || dispatch.select(queue->request)!=Dispatch::Publish)continue;
                issued=NativeAdrenoNextFence(issued);
                dispatch.finish(issued,false,now);
                jobs.push_back({queue,issued,queue->job_us});
                if(now-queue->ready>queue->longest_wait)queue->longest_wait=now-queue->ready;
                if(again)ready(*queue);
                any=true;
                break;
            }
        }
    }
    /* The CP ends its oldest job. */
    Queue *step(bool stamped=true)
    {
        assert(!jobs.empty());
        const Job job=jobs.front();
        jobs.pop_front();
        now+=job.us+framing;
        job.queue->gpu_us+=job.us+framing;
        ++job.queue->jobs;
        assert(dispatch.retire(job.fence,[&](uint32_t seq,bool) {
            assert(seq==job.fence);
            return stamped?Dispatch::Timing{job.us,UINT32_MAX,framing}:Dispatch::Timing{};
        }));
        return job.queue;
    }
    void run(std::vector<Queue *> queues,uint64_t us,bool stamped=true)
    {
        for(Queue *queue:queues)if(!queue->request.linked)ready(*queue);
        for(const uint64_t until=now+us;now<until;) {publish(queues);step(stamped);}
        for(Queue *queue:queues)dispatch.remove(queue->request);
        while(!jobs.empty())step(stamped);
    }
};
static bool near(uint64_t a,uint64_t b,uint64_t slack) {return (a>b?a-b:b-a)<=slack;}
static int tasks[128];

/* 4 ms jobs against 0.2 ms jobs. By turns the first would get 13 times the GPU time of the second. */
static void timeNotTurns()
{
    Ring ring;
    Queue heavy(&tasks[0],4000),light(&tasks[1],200);
    ring.run({&heavy,&light},2000000);
    assert(near(heavy.gpu_us,light.gpu_us,20000) && light.jobs>10*heavy.jobs);
    std::printf("two busy queues over 2 s: 4 ms jobs %llu us, 0.2 ms jobs %llu us\n",
                (unsigned long long)heavy.gpu_us,(unsigned long long)light.gpu_us);
}
/* Four queues of one program against one of another: half each, and the four take turns. */
static void queuesOfOneProgram()
{
    Ring ring;
    Queue a0(&tasks[0],900),a1(&tasks[0],900),a2(&tasks[0],900),a3(&tasks[0],900),b(&tasks[1],900);
    ring.run({&a0,&a1,&a2,&a3,&b},4000000);
    assert(near(a0.gpu_us+a1.gpu_us+a2.gpu_us+a3.gpu_us,b.gpu_us,20000));
    for(const Queue *queue:{&a1,&a2,&a3})assert(near(queue->jobs,a0.jobs,2));
}
/* Each asks again only when its last job ended, as a synchronous client does. */
static void synchronous()
{
    Ring ring;
    Queue heavy(&tasks[0],4000),light(&tasks[1],200),busy(&tasks[2],1000);
    std::vector<Queue *> queues{&heavy,&light,&busy};
    for(Queue *queue:queues)ring.ready(*queue);
    while(ring.now<4000000) {
        ring.publish(queues,false);
        ring.ready(*ring.step());
    }
    /* The heavy one takes no more than the others together leave it, and the light one never waits for two heavy jobs. */
    assert(heavy.gpu_us<=busy.gpu_us+20000 && light.longest_wait<2*(4000+framing)+1000+framing);
}
static void idleHoardsNothing()
{
    Ring ring;
    Queue a(&tasks[0],1000),b(&tasks[1],1000);
    ring.run({&a,&b},100000);
    ring.run({&a},3000000);
    const uint64_t a0=a.gpu_us,b0=b.gpu_us;
    b.longest_wait=a.longest_wait=0;
    ring.run({&a,&b},1000000);
    assert(near(a.gpu_us-a0,b.gpu_us-b0,20000) && a.longest_wait<20000);
}
static void newProgramsPassNobody()
{
    Ring ring;
    Queue heavy(&tasks[0],4000);
    std::vector<Queue *> queues{&heavy};
    ring.ready(heavy);
    std::deque<Queue> born;
    for(unsigned i=1;i<100;++i) {   /* a new program for each job that ends */
        born.emplace_back(&tasks[i],4000);
        queues.push_back(&born.back());
        ring.ready(born.back());
        ring.publish(queues,false);
        Queue *ended=ring.step();
        if(ended==&heavy)ring.ready(heavy);
    }
    assert(heavy.jobs>=10);
    for(Queue *queue:queues)ring.dispatch.remove(queue->request);
}
/* Without stamps the estimates count: turns, as before. A recovery's jobs have none either. */
static void unmeasured()
{
    Ring ring;
    Queue a(&tasks[0],1000),b(&tasks[1],3000);
    ring.run({&a,&b},1000000,false);
    assert(near(a.jobs,b.jobs,2));
}
static void displayIsNotCharged()
{
    Ring ring;
    Queue screen(&ring.display,500),a(&tasks[0],1000);
    ring.run({&screen},100000);
    ring.run({&screen,&a},100000);
    /* It only ever joins at the clock of the job served last; a's own clock is at least one job past that. */
    assert(screen.jobs>50 && screen.connection.clock_us<a.connection.clock_us);
    /* It becomes an ordinary program: it starts level with the others, with no debt and no credit from its display time. */
    Queue b(&tasks[1],1000);
    ring.run({&a,&b},1000000);
    ring.ready(screen);
    ring.dispatch.setOwner(&tasks[2]);
    const uint64_t a0=a.gpu_us,s0=screen.gpu_us;
    ring.run({&screen,&a},500000);
    assert(near(screen.gpu_us-s0,a.gpu_us-a0,20000));
}
/* A queue closes with work in flight: its siblings and the others go on, its late completion touches no freed connection, and the
 * program does not start afresh with its next queue. */
static void closeInFlight()
{
    Ring ring;
    Queue other(&tasks[1],1000),sibling(&tasks[0],1000);
    ring.run({&other,&sibling},100000);
    std::vector<Queue *> both;
    {
        Queue closing(&tasks[0],1000);
        ring.ready(closing);
        assert(closing.connection.clock_us==sibling.connection.clock_us);
        both={&closing};
        ring.publish(both,false);
        assert(ring.jobs.size()==1 && !closing.request.linked);
        ring.dispatch.detach(closing.connection);
        assert(!closing.connection.joined && !closing.connection.next);
    }
    const uint32_t fence=ring.jobs.front().fence;
    ring.jobs.clear();
    assert(ring.dispatch.retire(fence,[](uint32_t,bool) {return Dispatch::Timing{1000,UINT32_MAX,framing};}));
    Queue next(&tasks[0],1000);
    ring.ready(next);
    assert(next.connection.clock_us==sibling.connection.clock_us);
    ring.run({&other,&next},1000000);
}

int main()
{
    timeNotTurns();
    queuesOfOneProgram();
    synchronous();
    idleHoardsNothing();
    newProgramsPassNobody();
    unmeasured();
    displayIsNotCharged();
    closeInFlight();
    std::puts("PASS: ring shared by GPU time: 8 cases (long and short jobs, several queues of one program, synchronous clients, idle "
              "time, new programs, unmeasured jobs, the display, a queue closed in flight)");
}
