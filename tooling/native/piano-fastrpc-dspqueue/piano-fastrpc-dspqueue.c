// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-fastrpc-dspqueue: the dspqueue step's gate on the pad (IMPL-dspqueue-1219.md's command list), one
// run of the NPU-NEXT.md step-1 chain over libcdsprpc, each link named with its answer:
//   1. the calculator round trip (the S3/S4 gate, read first: nothing below means anything without it);
//   2. the rpcmem leg pad2's D2 r2 stopped at: an allocation, its registration with the DSP (fastrpc_mmap,
//      the kernel's new MEM_MAP selector), the mapping written and read back, the release;
//   3. the queue alone: create, export, the CPU's half of the traffic (a message packet and a buffer packet
//      accepted, a buffer that was never registered refused by the queue itself), the statistics, close. The
//      packets are not ANSWERED here: only a DSP-side module that imports the queue answers (step 4's library does,
//      once it runs graph ops); --echo adds the round trips for a DSP that has such a peer;
//   4. ggml-hexagon's session init as its own source runs it (ggml-hexagon.cpp's allocate()): the session
//      controls, the module open, hwinfo, dspqueue_create, dspqueue_export, a pinned buffer and a delayed
//      one registered, htp_iface_start, then stop, close.
// Usage: piano-fastrpc-dspqueue [--no-htp] [--echo] [--hold S] [--uri URI] [--nhvx N] [--vtcm BYTES] [--vmem BYTES]
//        [--power N] [--loops N]   (PIANO_FASTRPC_TRACE=1 and DSPQUEUE_TRACE=1 add the port's and the queue's logs;
//        PIANO_FASTRPC_MMAP=skip is the diagnostic that never asks the kernel to register a buffer)
// Exit: 0 every link answered 0; 1 a link failed (the first one is named); 2 the driver is absent.
#include "hello_module.h"
#include <remote.h>
#include <rpcmem.h>
#include <AEEStdErr.h>
#include <dspqueue.h>
#include "htp_iface.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
/* unistd.h's link() would clash with this file's link(): the two calls the hold needs */
extern unsigned int sleep(unsigned int);
extern pid_t getpid(void);

#define HTP_POWER_MODE_BURST 7                 /* htp-ops.h's htp_power_mode_t */
#define HTP_OP_MAX_VMEM_DEFAULT 3355443200u    /* htp-ops.h's: the va space ggml-hexagon asks for */
#define DEFAULT_HTP_URI "file:///libggml-htp-v79.so?htp_iface_skel_handle_invoke&_modver=1.0"

static int gFailures;
static const char *code(int rc) {
    static char text[4][32];
    static unsigned next;
    char *out = text[next++ & 3];
    snprintf(out, sizeof text[0], "%d (0x%x)", rc, (unsigned)rc);
    return out;
}
/* One link: its name and answer; a nonzero answer counts and is named on the final line. */
static int link(const char *name, int rc) {
    printf("%s = %s%s\n", name, code(rc), rc ? "  <-- FAILED" : "");
    if (rc) ++gFailures;
    return rc;
}
static int expect(const char *what, int ok) {
    if (!ok) {
        ++gFailures;
        printf("%s: FAILED\n", what);
    } else
        printf("%s: ok\n", what);
    return ok;
}

static int calculator(void) {
    char module[32], uri[96];
    if (pf_hello_module(NULL, module, sizeof module) || pf_hello_uri(module, uri, sizeof uri)) return 1;
    remote_handle h = INVALID_HANDLE;
    const int rc = remote_handle_open(uri, &h);
    if (rc == AEE_ECONNREFUSED) {
        fprintf(stderr, "piano-fastrpc-dspqueue: the PianoFastrpc driver is absent (no CDSP user client)\n");
        return 2;
    }
    printf("calculator: opened %s as handle %u (expected: more than 20, a dynamic handle)\n", module, (unsigned)h);
    if (link("remote_handle_open(calculator)", rc)) return 1;
    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
    pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
    pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
    const int added = remote_handle_invoke(h, REMOTE_SCALARS_MAKE(PF_HELLO_ADD_METHOD, 2, 1), pra);
    printf("calculator_add(2, 3) = %d (expected: 5)\n", c);
    expect("the calculator round trip is green", added == 0 && c == 5);
    return link("remote_handle_close(calculator)", remote_handle_close(h)) || added || c != 5;
}

/* One rpcmem buffer through its whole life: allocate, register with the DSP, write and read the mapping,
   release the registration, free. D2's sizes M (2.49 MiB inline then; rpcmem now) and the small one. */
static int rpcmem_leg(size_t bytes) {
    unsigned char *p = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, bytes);
    printf("rpcmem_alloc2(%zu) = %s", bytes, p ? "a mapping" : "NULL  <-- FAILED");
    if (!p) {
        ++gFailures;
        printf("\n");
        return 1;
    }
    const int fd = rpcmem_to_fd(p);
    printf(", fd %d (expected: a positive handle)\n", fd);
    if (link("fastrpc_mmap(MAP_FD)", fastrpc_mmap(CDSP_DOMAIN_ID, fd, p, 0, bytes, FASTRPC_MAP_FD))) {
        rpcmem_free(p);
        return 1;
    }
    unsigned long long sum = 0;
    for (size_t i = 0; i < bytes; ++i) p[i] = (unsigned char)(i * 7 + 3);
    for (size_t i = 0; i < bytes; ++i) sum += p[i];
    expect("the mapping reads back what was written", (bytes & 255) == 0 && sum == (bytes / 256) * 32640);
    if (link("fastrpc_munmap", fastrpc_munmap(CDSP_DOMAIN_ID, fd, p, bytes))) return 1;
    rpcmem_free(p);
    printf("rpcmem_free: ok\n");
    return 0;
}

/* The queue alone, and with it a buffer packet: ggml-hexagon's shape is one buffer descriptor (a registered
   buffer, an offset and a size inside it) plus a small message, and the DSP answers with the same descriptor. */
static int one_packet(dspqueue_t q, unsigned char *base, uint32_t offset, uint32_t size, unsigned char seed) {
    unsigned char msg[64], rsp[sizeof msg * 2];
    struct dspqueue_buffer dbuf = {};
    dbuf.fd = (uint32_t)rpcmem_to_fd(base);
    dbuf.offset = offset;
    dbuf.size = size;
    dbuf.flags = DSPQUEUE_BUFFER_FLAG_FLUSH_SENDER | DSPQUEUE_BUFFER_FLAG_INVALIDATE_RECIPIENT;
    for (unsigned i = 0; i < sizeof msg; ++i) msg[i] = (unsigned char)(seed + i);
    if (dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, 1000000)) return 1;
    uint32_t flags = 0, nb = 0, mlen = 0;
    if (dspqueue_read(q, &flags, 1, &nb, &dbuf, sizeof rsp, &mlen, rsp, 1000000)) return 1;
    /* the CPU side answers the descriptor's address itself: the mapped buffer, plus the offset */
    return !(nb == 1 && dbuf.ptr == base + offset && dbuf.fd == (uint32_t)rpcmem_to_fd(base));
}

static int queue_leg(unsigned loops, int echo, unsigned hold) {
    dspqueue_t q = NULL;
    if (link("dspqueue_create", dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, NULL, NULL, NULL, &q)) || !q) return 1;
    uint64_t id = 0;
    if (link("dspqueue_export", dspqueue_export(q, &id))) return 1;
    printf("the DSP's queue id: %#llx\n", (unsigned long long)id);
    unsigned char *buf = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 65536);
    if (!buf || fastrpc_mmap(CDSP_DOMAIN_ID, rpcmem_to_fd(buf), buf, 0, 65536, FASTRPC_MAP_FD)) {
        printf("the queue leg's buffer: FAILED to register\n");
        ++gFailures;
        return 1;
    }
    if (hold) {
        /* the owner-death check (Step 78 review P1): the queue's receive thread now sits in the kernel's wait form
           and a buffer is registered; the runner kills this process here and times its exit */
        printf("HOLD pid %d: queue %#llx open, a registered 64 KiB buffer, sleeping %u s\n", (int)getpid(),
               (unsigned long long)id, hold);
        fflush(stdout);
        sleep(hold);
    }
    unsigned done = 0;
    if (echo) {
        for (; done < loops; ++done)
            if (one_packet(q, buf, 4096, 8192, (unsigned char)done)) break;
        printf("queue round trips (a buffer packet and a 64-byte message each way): %u of %u\n", done, loops);
        expect("every queue packet came back", done == loops);
    } else {
        /* no DSP-side module has imported this queue, so nothing answers: the CPU's half is what is checked */
        unsigned char msg[64];
        for (unsigned i = 0; i < sizeof msg; ++i) msg[i] = (unsigned char)(0x40 + i);
        struct dspqueue_buffer dbuf = {};
        dbuf.fd = (uint32_t)rpcmem_to_fd(buf);
        dbuf.offset = 4096;
        dbuf.size = 8192;
        dbuf.flags = DSPQUEUE_BUFFER_FLAG_FLUSH_SENDER | DSPQUEUE_BUFFER_FLAG_INVALIDATE_RECIPIENT;
        link("dspqueue_write(message packet)", dspqueue_write(q, 0, 0, NULL, sizeof msg, msg, 1000000));
        link("dspqueue_write(buffer packet, registered buffer)", dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, 1000000));
        struct dspqueue_buffer bad = dbuf;
        bad.fd = 0x7ff0;                           /* a number no buffer was registered under */
        const int refused = dspqueue_write(q, 0, 1, &bad, sizeof msg, msg, 1000000);
        printf("dspqueue_write(buffer packet, unregistered fd) = %s (expected: %d AEE_ENOSUCHMAP)\n", code(refused),
               AEE_ENOSUCHMAP);
        expect("a buffer that was never registered is refused by the queue", refused == AEE_ENOSUCHMAP);
    }
    uint64_t perf = 0;
    link("dspqueue_get_stat(SIGNALING_PERF)", dspqueue_get_stat(q, DSPQUEUE_STAT_SIGNALING_PERF, &perf));
    printf("signalling perf: %llu (expected: 100 = wait counts over FastRPC signals; 0 = a first-cut DSP)\n",
           (unsigned long long)perf);
    if (link("dspqueue_close", dspqueue_close(q))) return 1;
    fastrpc_munmap(CDSP_DOMAIN_ID, rpcmem_to_fd(buf), buf, 65536);
    rpcmem_free(buf);
    return echo && done != loops;
}

/* ggml-hexagon's session init, link by link as ggml-hexagon.cpp's allocate() runs it. The DSP-side library
   is the owner's own (never shipped): the kernel's file service fetches it by this URI's name. */
static int htp_leg(const char *uri, uint32_t nhvx, uint64_t vtcm, uint64_t vmem, uint32_t power) {
    struct remote_rpc_effective_domain_id eff = {};
    eff.domain_name = (char *)CDSP_DOMAIN_NAME;
    eff.domain_name_len = (uint32_t)strlen(CDSP_DOMAIN_NAME);
    link("remote_session_control(GET_EFFECTIVE_DOMAIN_ID)", remote_session_control(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof eff));
    printf("the session's domain id: %u (expected: %u, the CDSP)\n", eff.effective_domain_id, CDSP_DOMAIN_ID);
    struct remote_rpc_control_unsigned_module um = {CDSP_DOMAIN_ID, 1};
    if (link("remote_session_control(CONTROL_UNSIGNED_MODULE)",
             remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof um)))
        return 1;                                  /* the backend gives up here too */
    remote_rpc_get_uri_t u = {};
    char sessionUri[256];
    u.domain_name = (char *)CDSP_DOMAIN_NAME;
    u.domain_name_len = (uint32_t)strlen(CDSP_DOMAIN_NAME);
    u.module_uri = (char *)uri;
    u.module_uri_len = (uint32_t)strlen(uri);
    u.uri = sessionUri;
    u.uri_len = sizeof sessionUri;
    link("remote_session_control(GET_URI)", remote_session_control(FASTRPC_GET_URI, &u, sizeof u));
    printf("the session URI: %s\n", sessionUri);
    remote_handle64 handle = 0;
    if (link("remote_handle64_open(htp)", remote_handle64_open(sessionUri, &handle))) return 1;
    printf("the htp handle: %#llx (expected: more than 20, a dynamic handle)\n", (unsigned long long)handle);
    uint32_t threads = 0, hvx = 0, hmx = 0;
    uint64_t hwVtcm = 0;
    link("htp_iface_hwinfo", htp_iface_hwinfo(handle, &threads, &hvx, &hmx, &hwVtcm));
    printf("hwinfo: threads %u, hvx %u, hmx %u, vtcm %llu MB\n", threads, hvx, hmx, (unsigned long long)(hwVtcm >> 20));
    if (hvx && nhvx > hvx) nhvx = hvx;
    if (!vtcm) vtcm = hwVtcm ? hwVtcm : 8u << 20;
    /* the backend's queue sizes: (sizeof(opbatch request) * 2 * 8 + 1024) each way, small; a page more here */
    dspqueue_t queue = NULL;
    if (link("dspqueue_create", dspqueue_create(CDSP_DOMAIN_ID, 0, 8192, 8192, NULL, NULL, NULL, &queue)) || !queue)
        return 1;
    uint64_t queueId = 0;
    if (link("dspqueue_export", dspqueue_export(queue, &queueId))) return 1;
    /* the op queue's shared block: a pinned buffer (registered now), like ggml-hexagon's shm buffer */
    const size_t shmBytes = 256u * 1024u;
    unsigned char *shm = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, shmBytes);
    if (!shm || link("fastrpc_mmap(shm buffer, MAP_FD)",
                     fastrpc_mmap(CDSP_DOMAIN_ID, rpcmem_to_fd(shm), shm, 0, shmBytes, FASTRPC_MAP_FD)))
        return 1;
    /* the fence buffer: the delayed form (the DSP maps it when it first needs it) */
    const size_t fenceBytes = 64u * 1024u + 4096u;
    unsigned char *fence = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, fenceBytes);
    const int fenceMapped = fence ? fastrpc_mmap(CDSP_DOMAIN_ID, rpcmem_to_fd(fence), fence, 0, fenceBytes,
                                                 FASTRPC_MAP_FD_DELAYED) : AEE_ENOMEMORY;
    link("fastrpc_mmap(fence buffer, MAP_FD_DELAYED)", fenceMapped);
    const uint64_t maxVmem = vmem > shmBytes ? vmem - shmBytes : vmem;
    printf("htp_iface_start(session 0, queue %#llx, %u hvx, 0 hmx, vtcm %llu, vmem %llu, power %u)\n",
           (unsigned long long)queueId, nhvx, (unsigned long long)vtcm, (unsigned long long)maxVmem, power);
    const int started = htp_iface_start(handle, 0, queueId, nhvx, 0, vtcm, maxVmem, power);
    link("htp_iface_start", started);
    if (!started) link("htp_iface_stop", htp_iface_stop(handle));
    if (!fenceMapped) {
        htp_iface_munmap(handle, (uint32_t)rpcmem_to_fd(fence));
        fastrpc_munmap(CDSP_DOMAIN_ID, rpcmem_to_fd(fence), fence, fenceBytes);
    }
    if (fence) rpcmem_free(fence);
    fastrpc_munmap(CDSP_DOMAIN_ID, rpcmem_to_fd(shm), shm, shmBytes);
    rpcmem_free(shm);
    link("dspqueue_close", dspqueue_close(queue));
    link("htp_iface_close", htp_iface_close(handle));
    return started;
}

int main(int argc, char **argv) {
    const char *uri = DEFAULT_HTP_URI;
    int noHtp = 0, echo = 0;
    uint32_t nhvx = 4, power = HTP_POWER_MODE_BURST;
    uint64_t vtcm = 0, vmem = HTP_OP_MAX_VMEM_DEFAULT;
    unsigned loops = 16, hold = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--no-htp")) noHtp = 1;
        else if (!strcmp(argv[i], "--echo")) echo = 1;
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--uri") && i + 1 < argc) uri = argv[++i];
        else if (!strcmp(argv[i], "--nhvx") && i + 1 < argc) nhvx = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--vtcm") && i + 1 < argc) vtcm = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--vmem") && i + 1 < argc) vmem = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--power") && i + 1 < argc) power = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--loops") && i + 1 < argc) loops = (unsigned)atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: piano-fastrpc-dspqueue [--no-htp] [--echo] [--hold S] [--uri URI] [--nhvx N] [--vtcm BYTES] [--vmem BYTES] "
                            "[--power N] [--loops N]\n");
            return 64;
        }
    }
    printf("piano-fastrpc-dspqueue: step 1, the calculator round trip\n");
    const int calc = calculator();
    if (calc == 2) return 2;
    if (calc) {
        printf("dspqueue-probe: FAIL (the calculator round trip)\n");
        return 1;
    }
    printf("piano-fastrpc-dspqueue: step 2, the rpcmem leg (8 KiB, then D2's 2.49 MiB)\n");
    rpcmem_leg(8192);
    rpcmem_leg((size_t)2490368);
    printf("piano-fastrpc-dspqueue: step 3, the queue%s\n", echo ? " (with round trips: a DSP peer is assumed)" : " (the CPU's half: no DSP module answers it yet)");
    queue_leg(loops, echo, hold);
    if (!noHtp) {
        printf("piano-fastrpc-dspqueue: step 4, the htp session init (%s)\n", uri);
        htp_leg(uri, nhvx, vtcm, vmem, power);
    }
    printf("dspqueue-probe: %s (%d failed link%s)\n", gFailures ? "FAIL" : "PASS", gFailures, gFailures == 1 ? "" : "s");
    return gFailures ? 1 : 0;
}
