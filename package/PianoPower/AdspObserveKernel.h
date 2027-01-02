/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* Included in PianoAdsp's owner namespace, after all state declarations. */
struct ObserveCopy {QcomGlink glink; uint8_t bytes[kGlinkFifo];};
bool observeSpan(const volatile void *p, uint32_t bytes) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(gSmemW.va), at = reinterpret_cast<uintptr_t>(p);
    return base && at >= base && bytes <= kSmemSize && at - base <= kSmemSize - bytes;
}
bool observeFifo(const QcomGlinkFifo &f) {
    return f.length && f.length <= kGlinkFifo && !(f.length & 7) &&
           !(reinterpret_cast<uintptr_t>(f.head) & 3) && !(reinterpret_cast<uintptr_t>(f.tail) & 3) &&
           observeSpan(f.head, 4) && observeSpan(f.tail, 4) && observeSpan(f.data, f.length);
}
void observeGlink(pianoobserve::Text &t, bool fifo) {
    ObserveCopy *copy = static_cast<ObserveCopy *>(IOMallocZeroData(sizeof(ObserveCopy)));
    if (!copy) {t.add("status=no-memory\n"); return;}
    bool consistent = false;
    uint32_t epoch=0, th=0, tt=0, rh=0, rt=0, pending=0;
    for (unsigned attempt=0;attempt<3;++attempt) {
        epoch=__atomic_load_n(&gObserveEpoch,__ATOMIC_ACQUIRE);
        if (epoch&1) continue;
        /* Pointer fields are never dereferenced until checked against the permanent SMEM mapping. */
        const volatile uint8_t *src=reinterpret_cast<const volatile uint8_t *>(&gGlink);
        uint8_t *dst=reinterpret_cast<uint8_t *>(&copy->glink);
        for(unsigned i=0;i<sizeof(QcomGlink);++i)dst[i]=src[i];
        const auto &g=copy->glink;
        if (!observeFifo(g.tx) || !observeFifo(g.rx)) break;
        th=*g.tx.head;tt=*g.tx.tail;rh=*g.rx.head;rt=*g.rx.tail;
        if (th>=g.tx.length || tt>=g.tx.length || rh>=g.rx.length || rt>=g.rx.length || ((th|tt|rh|rt)&7)) break;
        __asm__ volatile("dmb oshld" ::: "memory"); // snapshot loads only; transport ordering is unchanged
        pending=atrDistance(tt,th,g.tx.length);
        if (fifo) for(unsigned i=0;i<pending;++i)copy->bytes[i]=g.tx.data[(tt+i)%g.tx.length];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        consistent=epoch==__atomic_load_n(&gObserveEpoch,__ATOMIC_ACQUIRE) &&
                   th==*g.tx.head && tt==*g.tx.tail && rh==*g.rx.head && rt==*g.rx.tail;
        if(consistent)break;
    }
    t.add("owner_consistent=%u epoch=%u glink_bytes=%u channel_bytes=%u fifo_bytes=%u channels=%u local_max=%u remote_max=%u\n",
          consistent,epoch,unsigned(sizeof(QcomGlink)),unsigned(sizeof(QcomGlinkChannel)),unsigned(sizeof(QcomGlinkFifo)),
          QCOM_GLINK_MAX_CHANNELS,QCOM_GLINK_MAX_LOCAL_INTENTS,QCOM_GLINK_MAX_REMOTE_INTENTS);
    if(consistent) {
        const auto &g=copy->glink;
        t.add("fifo status=ok tx_length=%u rx_length=%u th=%u tt=%u rh=%u rt=%u pending=%u\n",g.tx.length,g.rx.length,th,tt,rh,rt,pending);
        t.add("sens-trace3 requests=%u granted=%u refused=%u acks=%u ack_granted=%u ack_refused=%u grant_mode=%u dynamic_bytes=%u\n",
              g.intents.requests,g.intents.granted,g.intents.refused,g.intents.acks,g.intents.ack_granted,g.intents.ack_refused,
              g.dynamic_intents,g.dynamic_bytes);
        if(fifo)adspobserve::frames(t,g,copy->bytes,pending,tt,g.tx.length);
        else adspobserve::owner(t,g);
    } else t.add("status=unavailable-or-concurrent no_decode=1\n");
    IOFreeData(copy,sizeof(ObserveCopy));
}
void observeAdsp(pianoobserve::Text &t, int selector) {
    const uint64_t start=nowMs();
    t.add("sens-trace2 version=1 export=%d start_ms=%llu stage=%d mapped=%u\n",selector,(unsigned long long)start,gStage,gSmemW.va!=nullptr);
    if(selector==0 || selector==3)observeGlink(t,selector==0);
    if(selector==1 || selector==2) {
        if(!gSmemW.va) t.add("status=unmapped\n");
        else {
            auto read=[](uint32_t at){return rd(gSmemW,at);};
            if(selector==1) {
                const auto in=adspobserve::findItem(read,kSmemSize,0,kRemotePid,kItemIn);
                const auto out=adspobserve::findItem(read,kSmemSize,0,kRemotePid,kItemOut);
                adspobserve::smp(t,read,in,kItemIn);adspobserve::smp(t,read,out,kItemOut);
                t.add("cached slave=%d negotiated=%u ssr_ack_enabled=%u ssr_acked=%u fatal_reports=%u link_generation=%u cache_consistency=best-effort independent_wdog=unknown\n",
                      gSlaveBits,gP2p.negotiated,gP2p.ssr_ack_enabled,gP2p.ssr_acked,gRestarts,gLinkGeneration);
            } else {
                const auto crash=adspobserve::findItem(read,kSmemSize,QCOM_SMEM_HOST_GLOBAL,QCOM_SMEM_HOST_GLOBAL,kItemCrash);
                uint8_t text[80]={};unsigned n=0;bool terminated=false;
                if(!crash.status)for(;n<crash.size && n<sizeof text;++n) {
                    const uint32_t at=crash.offset+n;
                    const uint8_t byte=uint8_t(read(at&~3u)>>(8*(at&3)));
                    if(!byte){terminated=true;break;}text[n]=byte;
                }
                t.add("smem item=423 status=%s rc=%d item_bytes=%u copied=%u terminated=%u capped=%u raw_hex=",
                      crash.status==-7?"absent":crash.status?"read-error":!n?"empty":"present",crash.status,crash.size,n,terminated,!terminated && n==80);
                t.hex(text,n);t.add("\n");
            }
        }
    }
    if(selector==3) {
        t.add("ipcc config_status=%s",gIpcc.va?"ok":"unmapped");
        if(gIpcc.va)t.add(" config=%#x",rd(gIpcc,0x08));
        t.add(" poll_calls=%u recv_reads=%u recv_nonempty=%u last_recv=%#x clear_calls=%u last_clear=%#x send_calls=%u last_send=%#x recv_ms=%llu send_ms=%llu enable_requested=%#x apps_mask=unknown remote_mask=unknown remote_pending=unknown remote_ack=unknown\n",
              gObservePolls,gObserveReads,gObserveRecv,gObserveLastRecv,gObserveClears,gObserveLastClear,gObserveSends,gObserveLastSend,
              (unsigned long long)gObserveRecvMs,(unsigned long long)gObserveSendMs,gObserveEnabled);
    }
    t.add("end_ms=%llu truncated=%u\n",(unsigned long long)nowMs(),t.truncated);
}
int sysctlObserve(struct sysctl_oid *, void *, int selector, struct sysctl_req *req) {
    return pianoobserve::readOnly(req,[selector](pianoobserve::Text &t){observeAdsp(t,selector);});
}
/* machdep.piano_rpmh_subsys (root, read only): the subsystems' SMEM sleep statistics; registered on every boot. */
int sysctlSleepStats(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return pianoobserve::readOnly(req,[](pianoobserve::Text &t){
        uint64_t now=0;
        __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(now));
        t.add("rpmh-subsys version=1 mapped=%u now=%llu\n",gSmemW.va!=nullptr,(unsigned long long)now);
        if(!gSmemW.va){t.add("status=unmapped\n");return;}
        auto read=[](uint32_t at){return rd(gSmemW,at);};
        adspobserve::sleepStats(t,read,kSmemSize,now);
        t.add("end truncated=%u\n",t.truncated);
    });
}
void registerSleepStats() {
    static struct sysctl_oid oid;
    pianoobserve::registerReadOnly(oid,"piano_rpmh_subsys",0,sysctlSleepStats);
}

// ---- who holds CX up in a system sleep (CxHolders.h; docs/power.md section 3.8) ----
// machdep.piano_cx_monitor (root; 0, the default: off): with 1 the AOP writes down, for each system sleep, who held CX. It wakes once a
// second for that, so a sleep whose battery use is measured has it off. machdep.piano_cx_holders (root, read only) has the last one.
int gCxMonitor;
struct CxSleep {
    Window ram;
    uint32_t words[cxholders::kBytes / 4];
    uint64_t at;                 // the counter when they were read, just after the wake
    uint32_t sleeps;             // sleeps read
    int sent;                    // the last message: 0, or why it did not reach the AOP
    bool on;                     // the monitor runs (PianoPower's thread)
    volatile bool due;           // a sleep began with it on
} gCxSleep;
int cxSend(const char *text) {
    if (!gAoss.va || !gIpcc.va || !gKnobs.qmp) return -6;
    PianoAossMailboxGuard mailbox;
    if (!mailbox.take(10)) return -16;
    QcomQmp qmp;                 // the link the DSP's start opened is taken as it is
    qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    unsigned ms = 0;
    while (qcom_qmp_step(&qmp) != QcomQmpOpen && qmp.state > 0 && ms++ < 100) IOSleep(1);
    if (qmp.state != QcomQmpOpen) return qmp.state < 0 ? qmp.state : -60;
    if (const int rc = qcom_qmp_send(&qmp, text); rc != QcomQmpSending) return rc;
    for (ms = 0; qcom_qmp_step(&qmp) != QcomQmpOpen; IOSleep(1))
        if (ms++ == 100) {qcom_qmp_abandon(&qmp); return -60;}
    return 0;
}
void cxRead(uint32_t (&words)[cxholders::kBytes / 4]) {
    for (uint32_t i = 0; i < cxholders::kBytes / 4; ++i) words[i] = rd(gCxSleep.ram, 4 * i);
}
void cxTell(pianoobserve::Text &t, const char *what, const uint32_t (&words)[cxholders::kBytes / 4]) {
    cxholders::Seen seen;
    const bool valid = cxholders::decode(words, seen);
    t.add("%s status=%s lines=%u cx_off=%u head=%08x/%08x first=%llu last=%llu\n", what, valid ? "ok" : "no-log", seen.lines, seen.off,
          seen.head[0], seen.head[1], (unsigned long long)seen.first, (unsigned long long)seen.last);
    for (unsigned i = 0; i < cxholders::kCount; ++i)
        if (seen.held[i]) t.add("  client=%s lines=%u low=%u high=%u\n", cxholders::kClients[i], seen.held[i], seen.low[i], seen.high[i]);
    for (unsigned i = 0; valid && i < 2 + seen.lines * cxholders::kLineWords; ++i) t.add("%s%08x", i % 8 == 2 || !i ? "\n  " : " ", words[i]);
    t.add("\n");
}
int sysctlCxHolders(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return pianoobserve::readOnly(req,[](pianoobserve::Text &t){
        uint64_t now=0;
        __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(now));
        t.add("cx-holders version=1 monitor=%d running=%u sent=%d sleeps=%u read_at=%llu now=%llu\n", __atomic_load_n(&gCxMonitor,__ATOMIC_ACQUIRE),
              gCxSleep.on, gCxSleep.sent, gCxSleep.sleeps, (unsigned long long)gCxSleep.at, (unsigned long long)now);
        if (gCxSleep.sleeps) cxTell(t, "last-sleep", gCxSleep.words);
        if (!gCxSleep.ram.va) return;
        static uint32_t words[cxholders::kBytes / 4];   // readers of a root-only diagnostic may mix two pictures of one log
        cxRead(words);
        cxTell(t, "live", words);
    });
}
int sysctlCxMonitor(struct sysctl_oid *oid, void *, int, struct sysctl_req *req) {
    int v = __atomic_load_n(&gCxMonitor, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oid, &v, 0, req);
    if (error || !req->newptr) return error;
    if (v != 0 && v != 1) return EINVAL;
    __atomic_store_n(&gCxMonitor, v, __ATOMIC_RELEASE);
    return 0;
}
void registerCxHolders() {
    static struct sysctl_oid holders, monitor;
    pianoobserve::registerReadOnly(holders, "piano_cx_holders", 0, sysctlCxHolders);
    monitor.oid_parent = &sysctl__machdep_children;
    monitor.oid_number = OID_AUTO;
    monitor.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    monitor.oid_name = "piano_cx_monitor";
    monitor.oid_handler = sysctlCxMonitor;
    monitor.oid_fmt = "I";
    monitor.oid_descr = "PianoPower: the AOP records who holds CX up in each system sleep (root; 1 = on, from the next sleep)";
    monitor.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&monitor);
}
// ---- the gears of the DRAM and everyone's votes (DdrStats.h; docs/drivers/ddr-gears.md) ----
// machdep.piano_ddr_gears (root, read only). Nothing is mapped or sent before someone reads it; a reading takes a fifth of a second.
int sysctlDdrGears(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return pianoobserve::readOnly(req,[](pianoobserve::Text &t){
        static Window ram;
        static uint32_t before[ddrstats::kWords], now[ddrstats::kWords], votes[ddrstats::kWords];   // off the small kernel stack
        static uint32_t busy;
        uint32_t free = 0;
        if (!__atomic_compare_exchange_n(&busy, &free, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {t.add("status=busy\n"); return;}
        auto look = [](const char *message, uint32_t (&words)[ddrstats::kWords]) {
            const int sent = cxSend(message);
            for (uint32_t i = 0; i < ddrstats::kWords; ++i) words[i] = rd(ram, ddrstats::kTable + 4 * i);
            return sent;
        };
        if (!mapWindow(ram, ddrstats::kBase, ddrstats::kBytes)) t.add("status=unmapped\n");
        else {
            const int first = look(ddrstats::kSync, before);
            IOSleep(200);
            const int second = look(ddrstats::kSync, now), third = look(ddrstats::kVotes, votes);
            t.add("ddr-gears version=1 sent=%d/%d/%d\n", first, second, third);
            if (!ddrstats::gears(t, before, now)) t.add("  no table\n");
            if (!third) ddrstats::votes(t, votes);
        }
        __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    });
}
void registerDdrGears() {
    static struct sysctl_oid oid;
    pianoobserve::registerReadOnly(oid, "piano_ddr_gears", 0, sysctlDdrGears);
}
void registerObserve() {
    static struct sysctl_oid oid[4];
    static const char *const names[]={"piano_glink_fifo","piano_smem_state","piano_smem_crash","piano_glink_owner"};
    for(unsigned i=0;i<4;++i)pianoobserve::registerReadOnly(oid[i],names[i],int(i),sysctlObserve);
    say("[sens-trace2] root-only passive exports v1 (no extra RECV_ID/SEND/ACK)");
}
