// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The dspqueue port's host tests (step 1 of NPU-NEXT.md): a fake user client and, behind it, a fake DSP that
// answers the queue library's own RPCs and plays the other end of the queue — the FastRPC shell's static
// dspqueue_rpc interface (init_process_state, create_queue, destroy_queue, is_imported, wait_signal,
// cancel_wait_signal, signal) and a worker that reads request packets out of the shared queue block and writes
// response packets back, with its own reading of the packet format (dspqueue_shared.h's layout, written here
// from the header's words rather than the port's code, so each side checks the other).
// Pinned: create (the process state and the queue buffer registered with the DSP by their fds before the shell
// is told, the version probe and the wait-counts header, the URI asked of the library and opened), export,
// write/read/noblock/peek (message and buffer packets, wrap-around, a full queue, the unmapped-buffer refusal,
// the buffer references), the early wakeup packet, the statistics, the wait form of the signal wait, the error
// callback, and close (destroy, unmap, close, and the process's threads joined).
#include "../include/remote.h"
#include "../include/rpcmem.h"
#include "../include/cdsprpc_darwin.h"
#include "../include/AEEStdErr.h"
#include "../include/dspqueue.h"
#include "../include/dspqueue_shared.h"
#include "../src/dspqueue_rpc.h"
#include "../src/transport.h"
#include <chrono>
#include <condition_variable>
#include <errno.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

unsigned dspqueue_host_checks = 0, dspqueue_host_failures = 0;
#define CHECK(x) do { ++dspqueue_host_checks; if (!(x)) { ++dspqueue_host_failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
#define CHECK_EQ(a, b) do { const unsigned long long va_ = (unsigned long long)(a), vb_ = (unsigned long long)(b); \
    ++dspqueue_host_checks; if (va_ != vb_) { ++dspqueue_host_failures; printf("FAIL line %d: %s == %s (%#llx != %#llx)\n", __LINE__, #a, #b, va_, vb_);} } while (0)
#define CHECK_S(a, b) do { const long long va_ = (long long)(a), vb_ = (long long)(b); \
    ++dspqueue_host_checks; if (va_ != vb_) { ++dspqueue_host_failures; printf("FAIL line %d: %s == %s (%lld != %lld)\n", __LINE__, #a, #b, va_, vb_);} } while (0)

// The shell's own codes, DSP-shaped (DSP_AEE_EOFFSET 0x80000400 + the AEE error).
#define DSP_EUNSUPPORTED ((int)0x80000414u)
#define DSP_EUNABLETOLOAD ((int)0x80000406u)
#define DSP_EBADPARM ((int)0x8000040eu)
#define DSP_PD_EXITED ((int)0x8000040du)
static const uint32_t kRpcHandle = 0x2D4710u;      // what the fake shell answers for the queue interface's open

struct FakeBuf {uint8_t *mem; uint64_t bytes; bool used;};
struct FakeQueue {
    bool used, imported, waitCounts, pending, waitHeld;     // waitHeld: the worker's wait count is in this queue's state
    std::vector<struct dspqueue_buffer> pendingBufs;
    std::vector<uint8_t> pendingMsg;
    unsigned id, creates;
    uint8_t *mem;
    const struct dspqueue_header *header;
    uint32_t versions[1], flagWord;
    uint32_t count;
};
struct Fake {
    FakeBuf buf[16];
    std::atomic<unsigned> allocs{0}, frees{0}, maps{0}, unmaps{0}, memMaps{0}, memUnmaps{0}, waitInvokes{0}, badShape{0}, processEnds{0};
    std::atomic<uint32_t> registered{0};           // the process's MEM_MAP registrations, a bit per handle
    std::atomic<unsigned> rpc[16];
    int lastMapFlags;
    uint32_t lastProbe;
    uint64_t lastMapLength, lastWaitTimeoutMs;
    bool hasWaitOp, hasMemOps;
    // knobs
    bool importOnCreate, pauseWorker, earlyWakeup, earlyWakeupMiss, noWaitCounts, echoBufferFlags, dropResponses;
    uint32_t earlyWakeupDelayUs;
    int killWaitStatus;
    unsigned createRefusals;                       // refuse the next version-2 creates (DSP_EUNSUPPORTED)
    bool failInitAfterBind, refuseClose;
    // the DSP's state
    FakeQueue queues[4];
    uint8_t *state;
    uint64_t stateBytes;
    std::thread worker;
    bool workerRun;
    std::mutex mutex;
    std::condition_variable toDsp, toCpu;
    unsigned signalsToDsp, signalsToCpu, cancelLatched:1;   // under mutex
    std::atomic<int> waiters{0};
    std::atomic<unsigned> packets{0}, responses{0}, badPackets{0}, wakeups{0}, wakeupsSent{0};
    char lastUri[96];
};
static Fake g;
static PfTransport gTransport;

static const unsigned kMissWorkMs = 120;          // the fake DSP's work behind a missed early wakeup
static void busyWaitUs(unsigned us) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {}
}
static FakeQueue *queueById(uint64_t id) {
    for (FakeQueue &q : g.queues)
        if (q.used && 0xD5A00000ull + q.id == id) return &q;
    return nullptr;
}

// ---- the DSP worker: reads request packets, writes response packets (its own reading of the format) ----
static uint32_t spaceLeft(uint32_t qsize, uint32_t r, uint32_t w) {
    if (r == w) return qsize - 8;
    return w > r ? qsize - w + r - 8 : r - w - 8;
}
// One response: the request's buffer descriptors (the DSP sets their addresses; the CPU side fills ptr back)
// and a message the test can recognise: every request byte ^ 0x5A, then one byte with the request's length.
static bool writeResponse(FakeQueue &q, const std::vector<struct dspqueue_buffer> &bufs, const std::vector<uint8_t> &msg) {
    const struct dspqueue_packet_queue_header &pq = q.header->resp_queue;
    const uint32_t qsize = pq.queue_length;
    uint8_t *qp = q.mem + pq.queue_offset;
    const auto *rs = reinterpret_cast<const struct dspqueue_packet_queue_state *>(q.mem + pq.read_state_offset);
    auto *ws = reinterpret_cast<struct dspqueue_packet_queue_state *>(q.mem + pq.write_state_offset);
    const uint32_t r = rs->position, w = ws->position;
    const uint32_t mlen = (uint32_t)(msg.size() ? msg.size() + 1 : 0);
    const uint32_t len = 8 + (uint32_t)bufs.size() * 24 + mlen, alen = (len + 7) & ~7u;
    if (spaceLeft(qsize, r, w) < alen) return false;                 // full: the DSP would wait for space
    bool wrap = qsize - w < alen;
    const uint32_t flags = DSPQUEUE_PACKET_FLAG_USER_READY | (bufs.size() ? DSPQUEUE_PACKET_FLAG_BUFFERS : 0) |
                           (mlen ? DSPQUEUE_PACKET_FLAG_MESSAGE : 0);
    const uint64_t hdr = len | (uint64_t)(flags & 0xffff) << 32 | (uint64_t)(bufs.size() & 0xff) << 48 | 0x11ull << 56;
    uint32_t at = w;
    memcpy(q.mem + pq.queue_offset + at, &hdr, 8);
    if (wrap) {memcpy(q.mem + pq.queue_offset, &hdr, 8); at = 0;} else if (at + 8 >= qsize) at = 0; else at += 8;
    if (wrap) at = 8;
    if (!bufs.empty()) {memcpy(qp + at, bufs.data(), bufs.size() * 24); at += (uint32_t)bufs.size() * 24;}
    if (mlen) {memcpy(qp + at, msg.data(), msg.size()); qp[at + msg.size()] = (uint8_t)len; at += mlen;}
    at = (at + 7) & ~7u;
    if (at >= qsize) at = 0;
    ws->position = at;
    ws->packet_count = ws->packet_count + 1;
    return true;
}

// An early wakeup packet from the DSP to the CPU: the delay (microseconds) until the real packet, as the message.
static bool writeWakeup(FakeQueue &q, uint32_t delay) {
    const struct dspqueue_packet_queue_header &pq = q.header->resp_queue;
    const uint32_t qsize = pq.queue_length;
    uint8_t *qp = q.mem + pq.queue_offset;
    const auto *rs = reinterpret_cast<const struct dspqueue_packet_queue_state *>(q.mem + pq.read_state_offset);
    auto *ws = reinterpret_cast<struct dspqueue_packet_queue_state *>(q.mem + pq.write_state_offset);
    if (spaceLeft(qsize, rs->position, ws->position) < 16) return false;
    const uint32_t len = 12, alen = 16;
    const bool wrap = qsize - ws->position < alen;
    const uint64_t hdr = len | (uint64_t)(DSPQUEUE_PACKET_FLAG_USER_READY | DSPQUEUE_PACKET_FLAG_WAKEUP |
                                          DSPQUEUE_PACKET_FLAG_MESSAGE) << 32;
    uint32_t at = ws->position;
    memcpy(qp + at, &hdr, 8);
    if (wrap) {memcpy(qp, &hdr, 8); at = 8;} else at += 8;
    memcpy(qp + at, &delay, 4);
    at = (at + 4 + 7) & ~7u;
    if (at >= qsize) at = 0;
    ws->position = at;
    ws->packet_count = ws->packet_count + 1;
    auto *state = reinterpret_cast<struct dspqueue_process_queue_state *>(g.state);
    state->resp_packet_count[q.id]++;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (rs->wait_count) {++g.signalsToCpu; g.toCpu.notify_all();}
    ++g.wakeupsSent;
    return true;
}

// Every pending request packet of every queue. Returns whether anything was processed.
static bool processAll(std::unique_lock<std::mutex> &lock) {
    bool worked = false;
    for (FakeQueue &q : g.queues) {
        if (!q.used) continue;
        auto *state = reinterpret_cast<struct dspqueue_process_queue_state *>(g.state);
        if (q.pending) {
            // the answer that had no room: sent as soon as the CPU made some
            if (writeResponse(q, q.pendingBufs, q.pendingMsg)) {
                q.pending = false;
                ++g.responses;
                state->resp_packet_count[q.id]++;
                const auto *rr = reinterpret_cast<const struct dspqueue_packet_queue_state *>(
                    q.mem + q.header->resp_queue.read_state_offset);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (!q.waitCounts || rr->wait_count) {++g.signalsToCpu; g.toCpu.notify_all();}
            } else
                continue;
        }
        const struct dspqueue_packet_queue_header &pq = q.header->req_queue;
        const uint32_t qsize = pq.queue_length;
        uint8_t *qp = q.mem + pq.queue_offset;
        auto *rs = reinterpret_cast<struct dspqueue_packet_queue_state *>(q.mem + pq.read_state_offset);
        const auto *ws = reinterpret_cast<const struct dspqueue_packet_queue_state *>(q.mem + pq.write_state_offset);
        for (;;) {
            uint32_t r = rs->position;
            const uint32_t w = ws->position;
            if (r == w) break;
            uint64_t d = 0;
            memcpy(&d, (const void *)(qp + r), 8);
            const uint32_t len = (uint32_t)(d & 0xffffffffu), f = (uint32_t)(d >> 32) & 0xffffu;
            const uint32_t nb = (f & DSPQUEUE_PACKET_FLAG_BUFFERS) ? (uint32_t)(d >> 48) & 0xffu : 0;
            if (!(f & DSPQUEUE_PACKET_FLAG_USER_READY) || len < 8 + nb * 24) {++g.badPackets; break;}
            r = (qsize - r) < len ? 8 : r + 8;                       // the writer's replicated-header rule
            std::vector<struct dspqueue_buffer> bufs(nb);
            if (nb) {memcpy(bufs.data(), (const void *)(qp + r), nb * 24); r += nb * 24;}
            const uint32_t mlen = (f & DSPQUEUE_PACKET_FLAG_MESSAGE) ? len - 8 - nb * 24 : 0;
            std::vector<uint8_t> msg(mlen);
            if (mlen) {memcpy(msg.data(), (const void *)(qp + r), mlen); r += (mlen + 7) & ~7u;}
            if (r >= qsize) r = 0;
            rs->position = r;
            rs->packet_count = rs->packet_count + 1;
            ++g.packets;
            worked = true;
            state->req_space_count[q.id]++;
            std::atomic_thread_fence(std::memory_order_seq_cst);                          // the freed space is published before the writer's wait is read
            if (!q.waitCounts || ws->wait_count) {++g.signalsToCpu; g.toCpu.notify_all();}
            if (f & DSPQUEUE_PACKET_FLAG_WAKEUP) {++g.wakeups; continue;}     // the CPU woke the DSP early
            // the DSP's own buffer lookups: every fd a registered buffer, the span inside it
            for (const struct dspqueue_buffer &b : bufs) {
                if (b.fd <= 0 || b.fd > 16 || !g.buf[b.fd - 1].used ||
                    (b.size && (uint64_t)b.offset + b.size > g.buf[b.fd - 1].bytes)) ++g.badPackets;
            }
            if (g.dropResponses) continue;
            if (g.earlyWakeup) {
                // wake the CPU early, finish the work, then answer
                writeWakeup(q, g.earlyWakeupDelayUs);
                lock.unlock();
                // the DSP's work. A miss is a response that comes long after the reader's 2.5 ms wait is over: long
                // enough that a test thread descheduled for tens of ms on a busy host still finds it missing
                if (g.earlyWakeupMiss) std::this_thread::sleep_for(std::chrono::milliseconds(kMissWorkMs));
                else busyWaitUs(g.earlyWakeupDelayUs / 2);
                lock.lock();
            }
            std::vector<uint8_t> rsp;
            for (uint8_t byte : msg) rsp.push_back((uint8_t)(byte ^ 0x5a));
            std::vector<struct dspqueue_buffer> out = bufs;
            if (!g.echoBufferFlags)
                for (struct dspqueue_buffer &b : out)
                    b.flags = DSPQUEUE_BUFFER_FLAG_FLUSH_SENDER | DSPQUEUE_BUFFER_FLAG_INVALIDATE_RECIPIENT;
            if (!writeResponse(q, out, rsp)) {
                q.pending = true;                   // no room: kept for the next pass
                q.pendingBufs = out;
                q.pendingMsg = rsp;
                break;
            }
            if (true) {
                ++g.responses;
                state->resp_packet_count[q.id]++;
                std::atomic_thread_fence(std::memory_order_seq_cst);
                const auto *rr = reinterpret_cast<const struct dspqueue_packet_queue_state *>(
                    q.mem + q.header->resp_queue.read_state_offset);
                if (!q.waitCounts || rr->wait_count) {++g.signalsToCpu; g.toCpu.notify_all();}
            }
        }
    }
    return worked;
}

static void workerLoop() {
    std::unique_lock<std::mutex> lock(g.mutex);
    while (g.workerRun) {
        if (g.pauseWorker) {g.toDsp.wait_for(lock, std::chrono::milliseconds(5)); continue;}
        if (processAll(lock)) continue;
        // The DSP's own wait protocol: say we may be waiting, look again, sleep until a signal, and take the
        // count back only after waking (a count taken back before the sleep would tell the CPU there is no
        // sleeper to signal, and every packet would wait out the timeout below). waitHeld remembers which
        // queues carry our count, so a queue created or destroyed while we slept is not counted twice or never.
        for (FakeQueue &q : g.queues) {
            if (!q.used || q.waitHeld) continue;
            auto *rs = reinterpret_cast<struct dspqueue_packet_queue_state *>(
                q.mem + q.header->req_queue.read_state_offset);
            rs->wait_count = rs->wait_count + 1;
            q.waitHeld = true;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);                              // our wait is published before we look for a packet again
        const bool worked = processAll(lock);
        if (!worked) g.toDsp.wait_for(lock, std::chrono::milliseconds(100), [] {return g.signalsToDsp > 0;});
        for (FakeQueue &q : g.queues) {
            if (!q.used || !q.waitHeld) continue;
            auto *rs = reinterpret_cast<struct dspqueue_packet_queue_state *>(
                q.mem + q.header->req_queue.read_state_offset);
            rs->wait_count = rs->wait_count - 1;
            q.waitHeld = false;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (g.signalsToDsp) --g.signalsToDsp;        // consumed by this pass
    }
}

// ---- the fake user client: the port's transport ops ----
static int fakeAlloc(PfTransport *, uint32_t bytes, uint32_t flags, int32_t *handle) {
    if (flags) return EINVAL;
    if (!bytes || bytes > 8u * 1024u * 1024u) return EINVAL;
    for (unsigned i = 0; i < 16; ++i)
        if (!g.buf[i].used) {
            void *mem = NULL;
            if (posix_memalign(&mem, 4096, bytes)) return ENOMEM;
            memset(mem, 0, bytes);
            g.buf[i].mem = (uint8_t *)mem;
            g.buf[i].bytes = bytes;
            g.buf[i].used = true;
            *handle = (int32_t)i + 1;
            ++g.allocs;
            return 0;
        }
    return ENOMEM;
}
static int fakeFree(PfTransport *, int32_t handle) {
    if (handle <= 0 || handle > 16 || !g.buf[handle - 1].used) return EINVAL;
    free(g.buf[handle - 1].mem);
    g.buf[handle - 1] = {nullptr, 0, false};
    ++g.frees;
    return 0;
}
static int fakeMap(PfTransport *, int32_t handle, void **addr, uint64_t *bytes) {
    if (handle <= 0 || handle > 16 || !g.buf[handle - 1].used) return EINVAL;
    *addr = g.buf[handle - 1].mem;
    *bytes = g.buf[handle - 1].bytes;
    ++g.maps;
    return 0;
}
static int fakeUnmap(PfTransport *, int32_t handle, void *addr, uint64_t bytes) {
    if (handle <= 0 || handle > 16 || !g.buf[handle - 1].used) return EINVAL;
    if (addr != g.buf[handle - 1].mem || bytes != g.buf[handle - 1].bytes) return EINVAL;
    ++g.unmaps;
    return 0;
}
static int fakeGetInfo(PfTransport *, uint32_t attribute_id, uint32_t *capability) {
    if (attribute_id >= 256) return EINVAL;
    *capability = attribute_id == 130 ? 1 : 0;      // the DSP itself has dspsignal; the driver has not
    return 0;
}
// the kernel's MEM_MAP: the buffer becomes known to the fake DSP under its handle number
static int fakeMemMap(PfTransport *, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length,
                      uint64_t *vaddrout, int32_t *dspStatus) {
    ++g.memMaps;
    if (handle <= 0 || handle > 16 || !g.buf[handle - 1].used) return EINVAL;
    if (!length || offset > g.buf[handle - 1].bytes || length > g.buf[handle - 1].bytes - offset) return EINVAL;
    g.lastMapFlags = (int)flags;
    g.lastMapLength = length;
    *dspStatus = 0;
    *vaddrout = 0x100000000ull + (uint64_t)handle * 0x100000ull;
    g.registered |= 1u << handle;
    return 0;
}
static int fakeMemUnmap(PfTransport *, int32_t handle, uint64_t vaddrout, uint64_t, int32_t *dspStatus) {
    ++g.memUnmaps;
    if (handle <= 0 || handle > 16 || !g.buf[handle - 1].used) return EINVAL;
    if (vaddrout != 0x100000000ull + (uint64_t)handle * 0x100000ull) return EINVAL;
    if (g.state == g.buf[handle - 1].mem) {
        *dspStatus = DSP_EBADPARM;
        return EIO;
    }
    *dspStatus = 0;
    g.registered &= ~(1u << handle);
    return 0;
}

// ---- the fake DSP's dspqueue_rpc (the shell's static interface) and the shell's remotectl ----
static int rpcInvoke(const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    const uint32_t method = REMOTE_SCALARS_METHOD(in->sc);
    const auto arg = [&](unsigned i) -> uint8_t * {return (uint8_t *)(uintptr_t)in->args[i].ptr;};
    if (method < 16) ++g.rpc[method];
    std::lock_guard<std::mutex> lock(g.mutex);
    switch (method) {
    case 2:                                         // init_process_state(in int32 fd): primIn 4 bytes
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 2, 1, 0, 0, 0) || in->args[0].length != 4) {
            ++g.badShape;
            out->retval = DSP_EBADPARM;
            return 0;
        }
        {
            const int32_t fd = *(int32_t *)(uintptr_t)in->args[0].ptr;
            if (fd <= 0 || fd > 16 || !g.buf[fd - 1].used) {out->retval = DSP_EBADPARM; return 0;}
            g.state = g.buf[fd - 1].mem;            // the shell maps the process state by its fd
            g.stateBytes = g.buf[fd - 1].bytes;
            if (g.failInitAfterBind) out->retval = DSP_EBADPARM;
        }
        return 0;
    case 3: {                                       // create_queue(in id, fd, count; rout queue_id)
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 3, 1, 1, 0, 0) || in->args[0].length != 12 || in->args[1].length != 8 ||
            in->args[1].attr != 1) {
            ++g.badShape;
            out->retval = DSP_EBADPARM;
            return 0;
        }
        const uint32_t id = *(const uint32_t *)(uintptr_t)in->args[0].ptr;
        const int32_t fd = *(const int32_t *)((uintptr_t)in->args[0].ptr + 4);
        const uint32_t count = *(const uint32_t *)((uintptr_t)in->args[0].ptr + 8);
        *(uint64_t *)arg(1) = 0;
        if (id >= 4 || fd <= 0 || fd > 16 || !g.buf[fd - 1].used) {out->retval = DSP_EBADPARM; return 0;}
        const auto *header = reinterpret_cast<const struct dspqueue_header *>(g.buf[fd - 1].mem);
        if (header->version == UINT32_MAX) {        // the CPU's probe: this DSP pays attention to the version
            g.lastProbe = header->version;
            if (!g.noWaitCounts) {out->retval = DSP_EUNSUPPORTED; return 0;}
        } else if (g.createRefusals) {              // the knob: refused before anything is remembered
            --g.createRefusals;
            out->retval = DSP_EUNSUPPORTED;
            return 0;
        } else if (header->version != DSPQUEUE_HEADER_CURRENT_VERSION ||
                   (header->flags & ~DSPQUEUE_HEADER_FLAG_WAIT_COUNTS) || !g.state) {
            out->retval = DSP_EUNSUPPORTED;
            return 0;
        }
        FakeQueue fresh{};                          // a slot's state starts over with every queue in it
        fresh.used = true;
        fresh.mem = g.buf[fd - 1].mem;
        fresh.header = header;
        fresh.id = id;
        fresh.imported = g.importOnCreate;
        fresh.count = count;
        fresh.waitCounts = header->version != UINT32_MAX;
        fresh.creates = 1;
        fresh.versions[0] = header->version;
        fresh.flagWord = header->flags;
        g.queues[id] = std::move(fresh);
        *(uint64_t *)arg(1) = 0xD5A00000ull + id;
        return 0;
    }
    case 4: {                                       // destroy_queue(in queue_id): primIn 8 bytes
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 4, 1, 0, 0, 0) || in->args[0].length != 8) {++g.badShape; out->retval = DSP_EBADPARM; return 0;}
        FakeQueue *q = queueById(*(uint64_t *)(uintptr_t)in->args[0].ptr);
        if (!q) {out->retval = DSP_EBADPARM; return 0;}
        q->used = false;
        return 0;
    }
    case 5: {                                       // is_imported(in queue_id; rout int32)
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 5, 1, 1, 0, 0) || in->args[0].length != 8 || in->args[1].length != 4 ||
            in->args[1].attr != 1) {++g.badShape; out->retval = DSP_EBADPARM; return 0;}
        FakeQueue *q = queueById(*(uint64_t *)(uintptr_t)in->args[0].ptr);
        *(int32_t *)arg(1) = q && q->imported;
        return 0;
    }
    default:
        break;
    }
    out->retval = DSP_EUNSUPPORTED;
    return 0;
}

// The signal RPCs run without the DSP lock held across the wait: wait_signal blocks the caller (the queue's
// receive thread) until the DSP signals it or cancels the wait. A signal that arrives with nobody waiting is
// counted, and a cancel is latched, so neither is lost between two waits.
static int fakeInvoke(PfTransport *, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    memset(out, 0, sizeof *out);
    const uint32_t method = REMOTE_SCALARS_METHOD(in->sc);
    if (in->handle == 0 && method == 0 && REMOTE_SCALARS_INBUFS(in->sc) == 2 && REMOTE_SCALARS_OUTBUFS(in->sc) == 2) {
        // remotectl open
        char name[96] = {};
        const uint32_t namelen = *(const uint32_t *)(uintptr_t)in->args[0].ptr;
        if (namelen != in->args[1].length || namelen > sizeof name) {out->retval = DSP_EBADPARM; return 0;}
        memcpy(name, (const void *)(uintptr_t)in->args[1].ptr, namelen);
        snprintf(g.lastUri, sizeof g.lastUri, "%s", name);
        uint32_t primROut[2] = {0, 0};
        if (!strcmp(name, dspqueue_rpc_URI)) primROut[0] = kRpcHandle;
        else primROut[1] = (uint32_t)DSP_EUNABLETOLOAD;
        memcpy((void *)(uintptr_t)in->args[2].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle == 0 && method == 1 && REMOTE_SCALARS_INBUFS(in->sc) == 1 && REMOTE_SCALARS_OUTBUFS(in->sc) == 2) {
        // The process-state registration stays in use until the shell closes its queue interface.
        std::lock_guard<std::mutex> lock(g.mutex);
        uint32_t primROut[1] = {g.refuseClose ? (uint32_t)DSP_EBADPARM : 0};
        if (!g.refuseClose) g.state = nullptr;
        memcpy((void *)(uintptr_t)in->args[1].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle != kRpcHandle) {out->retval = DSP_EUNSUPPORTED; return 0;}
    if (method == 6) {                              // wait_signal(rout int32): sc (0, 6, 0, 1)
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 6, 0, 1, 0, 0) || in->args[0].length != 4 || in->args[0].attr != 1) {
            ++g.badShape; out->retval = DSP_EBADPARM; return 0;
        }
        ++g.waiters;
        std::unique_lock<std::mutex> lock(g.mutex);
        bool ok = true;
        if (!g.signalsToCpu && !g.cancelLatched && !g.killWaitStatus)
            ok = g.toCpu.wait_for(lock, std::chrono::seconds(10), [] {return g.signalsToCpu || g.cancelLatched || g.killWaitStatus;});
        int32_t signal = 0;
        if (g.killWaitStatus) {out->retval = g.killWaitStatus; g.killWaitStatus = 0;}
        else if (!ok) out->retval = -ETIMEDOUT;    // the kernel ended the wait: the transport's errno, negated as the port carries it
        else if (g.cancelLatched) {g.cancelLatched = false; signal = -1;}
        else --g.signalsToCpu;
        lock.unlock();
        --g.waiters;
        *(int32_t *)(uintptr_t)in->args[0].ptr = signal;
        return ok || g.killWaitStatus ? 0 : ETIMEDOUT;
    }
    if (method == 7) {                              // cancel_wait_signal(): no args
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 7, 0, 0, 0, 0) || in->n != 0) {++g.badShape; out->retval = DSP_EBADPARM; return 0;}
        ++g.rpc[7];
        std::lock_guard<std::mutex> lock(g.mutex);
        g.cancelLatched = true;
        g.toCpu.notify_all();
        return 0;
    }
    if (method == 8) {                              // signal(): no args
        if (in->sc != REMOTE_SCALARS_MAKEX(0, 8, 0, 0, 0, 0) || in->n != 0) {++g.badShape; out->retval = DSP_EBADPARM; return 0;}
        ++g.rpc[8];
        std::lock_guard<std::mutex> lock(g.mutex);
        ++g.signalsToDsp;
        g.toDsp.notify_all();
        return 0;
    }
    return rpcInvoke(in, out);
}
static int fakeWaitInvoke(PfTransport *t, const struct PfDspInvokeIn *in, uint32_t timeout_ms, struct PfDspInvokeOut *out) {
    ++g.waitInvokes;
    g.lastWaitTimeoutMs = timeout_ms;
    return fakeInvoke(t, in, out);
}
// The kernel's END_PROCESS: the queues, the process state and every registration go with the process.
static int fakeEndProcess(PfTransport *) {
    std::lock_guard<std::mutex> lock(g.mutex);
    ++g.processEnds;
    g.state = nullptr;
    for (FakeQueue &q : g.queues) q.used = false;
    g.registered = 0;
    g.signalsToCpu = 0;                             // the signal word is the process's: a late cancel ends with it
    g.cancelLatched = false;
    return 0;
}
static void fakeClose(PfTransport *) {}

static void stopFake() {
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.workerRun = false;
        g.toDsp.notify_all();
        g.toCpu.notify_all();
    }
    if (g.worker.joinable()) g.worker.join();
    pf_transport_override = nullptr;
}
static bool gMade = false;
static PfTransport makeFake() {
    if (gMade) stopFake();                          // the last test's worker joined, its buffers gone below
    g.~Fake();                                      // a fresh state: the default member initialisers
    new (&g) Fake();
    gMade = true;
    gTransport = {};
    gTransport.invoke = fakeInvoke;
    gTransport.alloc = fakeAlloc;
    gTransport.free = fakeFree;
    gTransport.map = fakeMap;
    gTransport.unmap = fakeUnmap;
    gTransport.get_info = fakeGetInfo;
    gTransport.close = fakeClose;
    gTransport.mem_map = fakeMemMap;
    gTransport.mem_unmap = fakeMemUnmap;
    gTransport.invoke_wait = fakeWaitInvoke;
    gTransport.end_process = fakeEndProcess;
    pf_transport_override = &gTransport;
    g.workerRun = true;
    g.worker = std::thread(workerLoop);
    return gTransport;
}

// ---- the tests ----
static const uint32_t kTimeoutUs = 2000000;      // a signalling bug must show as a timeout, never as a hang

static void setKnob(const auto &change) {std::lock_guard<std::mutex> lock(g.mutex); change();}
static bool waitFor(const auto &condition, unsigned ms = 3000) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}
// One write and one read of a message of len bytes; the fake DSP answers each byte ^ 0x5A and one length byte.
static bool roundTrip(dspqueue_t q, uint32_t len, uint8_t seed) {
    std::vector<uint8_t> msg(len), rsp(len + 1);
    for (uint32_t i = 0; i < len; ++i) msg[i] = (uint8_t)(seed + i);
    if (dspqueue_write(q, 0, 0, nullptr, len, msg.data(), kTimeoutUs) != 0) return false;
    uint32_t flags = 0, nb = 7, mlen = 0;
    if (dspqueue_read(q, &flags, 0, &nb, nullptr, (uint32_t)rsp.size(), &mlen, rsp.data(), kTimeoutUs) != 0) return false;
    if (mlen != len + 1 || nb != 0 || !(flags & DSPQUEUE_PACKET_FLAG_MESSAGE) || (flags & DSPQUEUE_PACKET_FLAG_BUFFERS)) return false;
    for (uint32_t i = 0; i < len; ++i)
        if (rsp[i] != (uint8_t)(msg[i] ^ 0x5a)) return false;
    return rsp[len] == (uint8_t)(9 + len);        // the packet's own length: 8 + the message's (len + 1)
}

// create: what reaches the kernel and the shell, in which order; export; close and everything given back
static void create_and_close(void) {
    makeFake();
    dspqueue_t q = (dspqueue_t)(uintptr_t)1;
    CHECK_S(dspqueue_create(ADSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), AEE_EBADPARM);
    CHECK(q == nullptr);
    CHECK_EQ(g.memMaps.load(), 0u);                 // nothing reached the kernel for another DSP
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), 0);
    CHECK(q != nullptr);
    // the static interface's URI, the one the library's GET_URI hands out, opened on the shell
    CHECK(!strcmp(g.lastUri, dspqueue_rpc_URI));
    CHECK_EQ(g.rpc[2].load(), 1u);                  // init_process_state, once
    // the process state and the queue block: two rpcmem buffers, each registered with the DSP under its own fd
    // (the kernel's MEM_MAP) before the shell is told, the block with the reference's default layout
    CHECK_EQ(g.allocs.load(), 2u);
    CHECK_EQ(g.memMaps.load(), 2u);
    CHECK_EQ(g.lastMapFlags, 2);
    CHECK_EQ(g.lastMapLength, 256u + 4u * 256u + 65536u + 16384u);
    CHECK(g.state != nullptr);
    CHECK_EQ(g.stateBytes, 1024u);                  // sizeof(struct dspqueue_process_queue_state)
    // the version probe, then the wait-counts header
    CHECK_EQ(g.queues[0].used, 1);
    CHECK_EQ(g.queues[0].creates, 1u);              // the probe is refused, so it is no create
    CHECK_EQ(g.lastProbe, UINT32_MAX);
    CHECK_EQ(g.queues[0].versions[0], 2u);
    CHECK_EQ(g.queues[0].flagWord, 1u);
    const struct dspqueue_header *h = g.queues[0].header;
    CHECK_EQ(h->version, 2u);
    CHECK_EQ(h->flags, 1u);
    CHECK_EQ(h->req_queue.queue_offset, 256u);
    CHECK_EQ(h->req_queue.queue_length, 65536u);
    CHECK_EQ(h->req_queue.read_state_offset, 256u + 65536u);
    CHECK_EQ(h->req_queue.write_state_offset, 256u + 65536u + 256u);
    CHECK_EQ(h->resp_queue.queue_offset, 256u + 65536u + 512u);
    CHECK_EQ(h->resp_queue.queue_length, 16384u);
    CHECK_EQ(h->resp_queue.read_state_offset, 256u + 65536u + 512u + 16384u);
    CHECK_EQ(h->resp_queue.write_state_offset, 256u + 65536u + 512u + 16384u + 256u);
    CHECK(h->queue_count >= 1);
    uint64_t id = 0;
    CHECK_S(dspqueue_export(q, &id), 0);
    CHECK_EQ(id, 0xD5A00000ull);
    CHECK_EQ(g.badShape.load(), 0u);
    CHECK_S(dspqueue_close(q), 0);
    CHECK_EQ(g.queues[0].used, 0);
    CHECK_EQ(g.rpc[4].load(), 1u);                  // destroy_queue
    CHECK_EQ(g.rpc[5].load(), 1u);                  // is_imported
    CHECK_EQ(g.memUnmaps.load(), 1u);               // the queue block; the process state goes with the process
    CHECK_EQ(g.processEnds.load(), 1u);             // the queue interface was its last handle
    CHECK_EQ(g.registered.load(), 0u);
    CHECK_EQ(g.unmaps.load(), 2u);
    CHECK_EQ(g.frees.load(), 2u);                   // nothing left in the kernel's pool
    CHECK_EQ(g.rpc[7].load(), 1u);                  // cancel_wait_signal: the receive thread's exit
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.badShape.load(), 0u);
}

// write, read, peek: message packets of many sizes cycling both queues round, the refusals, the statistics
static void traffic(void) {
    makeFake();
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    CHECK_EQ(g.lastMapLength, 256u + 4u * 256u + 8192u);
    uint32_t flags = 0, nb = 0, mlen = 0;
    uint8_t rsp[1024] = {};
    // empty: the non-blocking calls say so, and a blocking one gives up at its timeout
    CHECK_S(dspqueue_read_noblock(q, &flags, 0, &nb, nullptr, sizeof rsp, &mlen, rsp), AEE_EWOULDBLOCK);
    CHECK_S(dspqueue_peek_noblock(q, &flags, &nb, &mlen), AEE_EWOULDBLOCK);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_S(dspqueue_read(q, &flags, 0, &nb, nullptr, sizeof rsp, &mlen, rsp, 30000), AEE_EEXPIRED);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(25));
    CHECK_S(dspqueue_peek(q, &flags, &nb, &mlen, 30000), AEE_EEXPIRED);
    // the receive thread's wait rode the transport's wait form, with no limit of its own
    CHECK(g.waitInvokes.load() > 0);
    CHECK_EQ(g.lastWaitTimeoutMs, 0u);
    // round trips: every size from 1 to 600 bytes; both 4 KiB queues wrap round many times
    uint32_t ok = 0;
    for (uint32_t i = 0; i < 300 && ok == i; ++i) ok += roundTrip(q, 1 + (i * 37) % 600, (uint8_t)i) ? 1 : 0;
    CHECK_EQ(ok, 300u);
    CHECK_EQ(g.packets.load(), 300u);
    CHECK_EQ(g.responses.load(), 300u);
    CHECK_EQ(g.badPackets.load(), 0u);
    uint64_t v = 99;
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_WRITE_QUEUE_PACKETS, &v), 0);
    CHECK_EQ(v, 0u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_READ_QUEUE_PACKETS, &v), 0);
    CHECK_EQ(v, 0u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_WRITE_QUEUE_BYTES, &v), 0);
    CHECK_EQ(v, 0u);                                // nothing waiting in the write queue
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_READ_QUEUE_BYTES, &v), 0);
    CHECK_EQ(v, 0u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_SIGNALING_PERF, &v), 0);
    CHECK_EQ(v, DSPQUEUE_SIGNALING_PERF_REDUCED_SIGNALING);
    CHECK_S(dspqueue_get_stat(q, (enum dspqueue_stat)99, &v), AEE_EBADPARM);
    // the refusals before anything is written
    std::vector<uint8_t> big(4090, 1);
    CHECK_S(dspqueue_write_noblock(q, 0, 0, nullptr, (uint32_t)big.size(), big.data()), AEE_EBADPARM);
    CHECK_S(dspqueue_write_noblock(q, 0, 64 + 1, nullptr, 0, nullptr), AEE_EBADPARM);
    CHECK_S(dspqueue_write_noblock(q, 0, DSPQUEUE_MAX_MESSAGE_SIZE + 1, nullptr, 0, nullptr), AEE_EBADPARM);
    CHECK_S(dspqueue_write_noblock(q, 0, 1, nullptr, 0, nullptr), AEE_EBADPARM);     // buffers NULL with a count
    CHECK_S(dspqueue_write_noblock(q, 0, 0, nullptr, 4, nullptr), AEE_EBADPARM);     // message NULL with a length
    // zero for the timeout is "give up at once": the wait's own answer, AEE_EEXPIRED (ggml-hexagon reads
    // both this and AEE_EWOULDBLOCK as "nothing yet")
    CHECK_S(dspqueue_peek(q, nullptr, nullptr, nullptr, 0), AEE_EEXPIRED);
    CHECK_S(dspqueue_read(q, nullptr, 0, nullptr, nullptr, 0, nullptr, nullptr, 0), AEE_EEXPIRED);
    // create's limits
    dspqueue_t q2 = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 1, 0, 0, nullptr, nullptr, nullptr, &q2), AEE_EBADPARM);
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, DSPQUEUE_MAX_QUEUE_SIZE + 1, 0, nullptr, nullptr, nullptr, &q2), AEE_EBADPARM);
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, DSPQUEUE_MAX_QUEUE_SIZE + 1, nullptr, nullptr, nullptr, &q2), AEE_EBADPARM);
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, nullptr), AEE_EBADPARM);
    CHECK_S(dspqueue_close(nullptr), AEE_EBADPARM);
    CHECK_EQ(g.allocs.load(), 2u);
    // two queues at once: the second takes the next slot and both carry traffic
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q2), 0);
    CHECK_EQ(g.queues[1].used, 1);
    CHECK(roundTrip(q, 100, 1));
    CHECK(roundTrip(q2, 100, 2));
    CHECK(roundTrip(q, 300, 3));
    CHECK(roundTrip(q2, 7, 4));
    CHECK_S(dspqueue_close(q2), 0);
    CHECK_EQ(g.queues[1].used, 0);
    CHECK_EQ(g.rpc[7].load(), 0u);                  // one queue left: the process keeps its threads
    CHECK(roundTrip(q, 50, 5));
    CHECK_S(dspqueue_close(q), 0);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);
    CHECK_EQ(g.badShape.load(), 0u);
}

// a full queue: the non-blocking write says so, a blocking one waits for the space signal and gives up at its
// timeout, and goes through once the DSP made room
static void full_queue(void) {
    makeFake();
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    setKnob([&] {g.pauseWorker = true;});           // the DSP stops reading
    std::vector<uint8_t> msg(500, 7);
    unsigned written = 0;
    for (; written < 40; ++written)
        if (dspqueue_write_noblock(q, 0, 0, nullptr, 500, msg.data()) != 0) break;
    CHECK_EQ(written, 7u);                          // packets of 512 bytes: seven, the ring's 8 spare bytes short of eight
    CHECK_EQ(g.packets.load(), 0u);
    CHECK_S(dspqueue_write_noblock(q, 0, 0, nullptr, 500, msg.data()), AEE_EWOULDBLOCK);
    AEEResult result = 1;
    const auto t0 = std::chrono::steady_clock::now();
    std::thread timed([&] {result = dspqueue_write(q, 0, 0, nullptr, 500, msg.data(), 30000);});
    timed.join();
    CHECK_S(result, AEE_EEXPIRED);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(25));
    uint64_t v = 99;
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_WRITE_QUEUE_PACKETS, &v), 0);
    CHECK_EQ(v, 7u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_WRITE_QUEUE_BYTES, &v), 0);
    CHECK_EQ(v, 7u * 512u);                         // the bytes the write queue holds
    // a writer waiting without a limit, then the DSP reads: the space signal wakes it
    result = 1;
    std::thread writer([&] {result = dspqueue_write(q, 0, 0, nullptr, 500, msg.data(), DSPQUEUE_TIMEOUT_NONE);});
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    setKnob([&] {g.pauseWorker = false; g.toDsp.notify_all();});
    writer.join();
    CHECK_S(result, 0);
    CHECK(waitFor([] {return g.packets.load() == 8;}));
    CHECK_EQ(g.badPackets.load(), 0u);
    uint8_t drain[600] = {};
    uint32_t flags = 0, nb = 0, mlen = 0, drained = 0;
    while (drained < 9 && dspqueue_read(q, &flags, 0, &nb, nullptr, sizeof drain, &mlen, drain, kTimeoutUs) == 0) {
        CHECK_EQ(mlen, 501u);
        ++drained;
    }
    CHECK_EQ(drained, 8u);                         // one answer per packet
    CHECK_EQ(g.responses.load(), 8u);
    CHECK(roundTrip(q, 64, 9));
    CHECK_S(dspqueue_close(q), 0);
}

// buffer packets: the lookups by fd on both paths, the address the read hands back, and the references
static void buffer_packets(void) {
    makeFake();
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    uint8_t *base = (uint8_t *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 8192);
    const int fd = rpcmem_to_fd(base);
    CHECK(base && fd > 0);
    const uint32_t cacheOps = DSPQUEUE_BUFFER_FLAG_FLUSH_SENDER | DSPQUEUE_BUFFER_FLAG_INVALIDATE_RECIPIENT;
    struct dspqueue_buffer dbuf = {};
    dbuf.fd = (uint32_t)fd;
    dbuf.offset = 256;
    dbuf.size = 1024;
    dbuf.flags = cacheOps;
    dbuf.ptr = base + 256;
    uint8_t msg[16] = {};
    uint8_t rsp[64] = {};
    uint32_t flags = 0, nb = 0, mlen = 0;
    // a buffer never registered with fastrpc_mmap: the packet is refused and nothing is written
    CHECK_S(dspqueue_write_noblock(q, 0, 1, &dbuf, sizeof msg, msg), AEE_ENOSUCHMAP);
    CHECK_S(dspqueue_read_noblock(q, &flags, 0, &nb, nullptr, 0, &mlen, nullptr), AEE_EWOULDBLOCK);
    CHECK_EQ(g.packets.load(), 0u);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, base, 0, 8192, FASTRPC_MAP_FD), 0);
    // a span outside the buffer, or an offset with no size
    dbuf.size = 8192;
    CHECK_S(dspqueue_write_noblock(q, 0, 1, &dbuf, sizeof msg, msg), AEE_EBADPARM);
    dbuf.size = 0;
    CHECK_S(dspqueue_write_noblock(q, 0, 1, &dbuf, sizeof msg, msg), AEE_EBADPARM);
    CHECK_EQ(g.packets.load(), 0u);
    // the packet, and the read's refusals when the caller's arrays are too small (the packet is not consumed)
    dbuf.size = 1024;
    CHECK_S(dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, kTimeoutUs), 0);
    struct dspqueue_buffer rb[2] = {};
    CHECK_S(dspqueue_read(q, &flags, 0, &nb, rb, sizeof rsp, &mlen, rsp, kTimeoutUs), AEE_EBADPARM);
    CHECK_S(dspqueue_read(q, &flags, 2, &nb, rb, 4, &mlen, rsp, kTimeoutUs), AEE_EBADPARM);
    CHECK_S(dspqueue_peek(q, &flags, &nb, &mlen, kTimeoutUs), 0);
    CHECK_EQ(nb, 1u);
    CHECK_EQ(mlen, sizeof(msg) + 1);
    CHECK_S(dspqueue_read(q, &flags, 2, &nb, rb, sizeof rsp, &mlen, rsp, kTimeoutUs), 0);
    CHECK_EQ(nb, 1u);
    CHECK_EQ(mlen, sizeof(msg) + 1);
    CHECK((flags & (DSPQUEUE_PACKET_FLAG_BUFFERS | DSPQUEUE_PACKET_FLAG_MESSAGE | DSPQUEUE_PACKET_FLAG_USER_READY)) ==
          (DSPQUEUE_PACKET_FLAG_BUFFERS | DSPQUEUE_PACKET_FLAG_MESSAGE | DSPQUEUE_PACKET_FLAG_USER_READY));
    CHECK_EQ(rb[0].fd, (unsigned)fd);
    CHECK_EQ(rb[0].size, 1024u);
    CHECK_EQ(rb[0].offset, 256u);
    CHECK(rb[0].ptr == base + 256);                 // the address as mapped, plus the offset
    // no size in the packet: the whole buffer
    dbuf.offset = 0;
    dbuf.size = 0;
    dbuf.ptr = nullptr;
    CHECK_S(dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, kTimeoutUs), 0);
    memset(rb, 0, sizeof rb);
    CHECK_S(dspqueue_read(q, &flags, 2, &nb, rb, sizeof rsp, &mlen, rsp, kTimeoutUs), 0);
    CHECK_EQ(nb, 1u);
    CHECK(rb[0].ptr == base);
    CHECK_EQ(rb[0].size, 8192u);
    CHECK_EQ(rb[0].offset, 0u);
    CHECK_EQ(g.badPackets.load(), 0u);
    // the references: REF adds one and DEREF drops it; the mmap's own reference is not a packet's to drop, and
    // the munmap waits for the packets' references to come back
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, base, 8192), 0);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, base, 0, 8192, FASTRPC_MAP_FD), 0);
    dbuf.flags = cacheOps | DSPQUEUE_BUFFER_FLAG_DEREF;
    CHECK_S(dspqueue_write_noblock(q, 0, 1, &dbuf, sizeof msg, msg), AEE_EBADPARM);
    dbuf.flags = cacheOps | DSPQUEUE_BUFFER_FLAG_REF | DSPQUEUE_BUFFER_FLAG_DEREF;
    CHECK_S(dspqueue_write_noblock(q, 0, 1, &dbuf, sizeof msg, msg), AEE_EBADPARM);
    dbuf.flags = cacheOps | DSPQUEUE_BUFFER_FLAG_REF;
    CHECK_S(dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, kTimeoutUs), 0);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, base, 8192), AEE_EBADPARM);
    dbuf.flags = cacheOps | DSPQUEUE_BUFFER_FLAG_DEREF;
    CHECK_S(dspqueue_write(q, 0, 1, &dbuf, sizeof msg, msg, kTimeoutUs), 0);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, base, 8192), 0);
    // the two packets come back with the DSP's flags (as ggml-hexagon's DSP side writes them), and a packet
    // naming a buffer that is no longer registered is refused, as the write path refuses it
    CHECK_S(dspqueue_read(q, &flags, 2, &nb, rb, sizeof rsp, &mlen, rsp, kTimeoutUs), AEE_ENOSUCHMAP);
    // (that read consumed its packet: the reference advances the read pointer before the buffer lookups)
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, base, 0, 8192, FASTRPC_MAP_FD), 0);
    CHECK_S(dspqueue_read(q, &flags, 2, &nb, rb, sizeof rsp, &mlen, rsp, kTimeoutUs), 0);
    CHECK_EQ(rb[0].flags, cacheOps);
    CHECK(rb[0].ptr == base);
    CHECK_S(dspqueue_peek_noblock(q, &flags, &nb, &mlen), AEE_EWOULDBLOCK);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, base, 8192), 0);
    CHECK_EQ(g.badPackets.load(), 0u);
    rpcmem_free(base);
    CHECK_S(dspqueue_close(q), 0);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);
}

// the early wakeup: the DSP wakes the reader before the response is ready (the reader waits up to the delay,
// and gives up with AEE_EWOULDBLOCK when the response misses it), and the CPU's own wakeup packets to the DSP
static void early_wakeup(void) {
    makeFake();
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    setKnob([&] {g.earlyWakeup = true; g.earlyWakeupDelayUs = 2000;});
    CHECK(roundTrip(q, 64, 1));
    CHECK_EQ(g.wakeupsSent.load(), 1u);
    uint64_t v = 0;
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_EARLY_WAKEUP_WAIT_TIME, &v), 0);
    // The CPU can see both packets after a scheduling delay. That costs zero busy-wait time.
    CHECK(v < 100000);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_READ_QUEUE_PACKETS, &v), 0);
    CHECK_EQ(v, 0u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_EARLY_WAKEUP_MISSES, &v), 0);
    CHECK_EQ(v, 0u);
    CHECK(roundTrip(q, 64, 2));
    // the response misses the wait (the wakeup says 9 ms and the response comes much later still, more than the
    // 2.5 ms a reader waits at most): the reader consumes the wakeup, waits, gives up on it (AEE_EWOULDBLOCK from
    // the one read, a miss counted), and a blocking read then goes on waiting for the response, which arrives
    // kMissWorkMs after the wakeup
    setKnob([&] {g.earlyWakeupDelayUs = 9000; g.earlyWakeupMiss = true;});
    std::vector<uint8_t> msg(40, 3);
    CHECK_S(dspqueue_write(q, 0, 0, nullptr, 40, msg.data(), kTimeoutUs), 0);
    uint32_t flags = 0, nb = 0, mlen = 0;
    uint8_t rsp[64] = {};
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(waitFor([] {return g.wakeupsSent.load() == 3;}));
    if (getenv("DSPQ_DEBUG")) fprintf(stderr, "dbg: wakeup seen after %lld us\n", (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    CHECK_S(dspqueue_read_noblock(q, &flags, 0, &nb, nullptr, sizeof rsp, &mlen, rsp), AEE_EWOULDBLOCK);
    if (getenv("DSPQ_DEBUG")) fprintf(stderr, "dbg: read back after %lld us\n", (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(60));   // 2.5 ms of busy waiting, at most
    CHECK(waitFor([] {return g.responses.load() == 3;}));
    CHECK_S(dspqueue_read(q, &flags, 0, &nb, nullptr, sizeof rsp, &mlen, rsp, kTimeoutUs), 0);
    CHECK_EQ(mlen, 41u);
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_EARLY_WAKEUP_MISSES, &v), 0);
    CHECK_EQ(v, 1u);
    // the CPU's wakeup packets to the DSP: carried like any packet, with the delay as the message
    setKnob([&] {g.earlyWakeup = false;});
    const unsigned packets = g.packets.load(), wakeups = g.wakeups.load();
    CHECK_S(dspqueue_write_early_wakeup_noblock(q, 100, 0), 0);
    CHECK_S(dspqueue_write_early_wakeup_noblock(q, 0, 0), 0);
    CHECK(waitFor([&] {return g.packets.load() == packets + 2 && g.wakeups.load() == wakeups + 2;}));
    CHECK_EQ(g.responses.load(), 3u);               // a wakeup is not answered
    CHECK(roundTrip(q, 8, 3));
    CHECK_S(dspqueue_close(q), 0);
}

// the packet callback: the queue's own thread reads what arrives (blocking reads are not for this mode)
static std::atomic<unsigned> gCallbackCalls{0}, gCallbackPackets{0};
static void packetCallback(dspqueue_t q, AEEResult error, void *context) {
    CHECK_S(error, 0);
    CHECK(context == (void *)&gCallbackCalls);
    ++gCallbackCalls;
    uint32_t flags = 0, nb = 0, mlen = 0;
    uint8_t rsp[64] = {};
    while (dspqueue_read_noblock(q, &flags, 0, &nb, nullptr, sizeof rsp, &mlen, rsp) == 0) {
        ++gCallbackPackets;
        CHECK_EQ(mlen, 9u);
    }
}
static void callback_mode(void) {
    makeFake();
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, packetCallback, nullptr, &gCallbackCalls, &q), 0);
    gCallbackCalls = 0;
    gCallbackPackets = 0;
    std::vector<uint8_t> msg(8, 1);
    for (unsigned i = 0; i < 5; ++i)
        CHECK_S(dspqueue_write(q, 0, 0, nullptr, 8, msg.data(), kTimeoutUs), 0);
    CHECK(waitFor([] {return gCallbackPackets.load() == 5;}));
    CHECK(gCallbackCalls.load() >= 1);
    // the callback saw everything: nothing is left, and the queue closes with its thread joined
    uint32_t flags = 0, nb = 0, mlen = 0;
    CHECK_S(dspqueue_peek_noblock(q, &flags, &nb, &mlen), AEE_EWOULDBLOCK);
    CHECK_S(dspqueue_close(q), 0);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);
}

// the DSP's refusals and losses, and older kernels and transports
static std::atomic<int> gErrorSeen{0};
static std::atomic<unsigned> gErrorCalls{0};
static void errorCallback(dspqueue_t, AEEResult error, void *) {
    gErrorSeen = error;
    ++gErrorCalls;
}
static void errors_and_fallbacks(void) {
    // the shell refuses the queue (the version-2 create): the answer is the DSP's own, and everything is given back
    makeFake();
    g.createRefusals = 1;
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), (int)0x80000414u);
    CHECK(q == nullptr);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.memMaps.load(), 2u);
    CHECK_EQ(g.memUnmaps.load(), 1u);               // the queue's block; the process took the state's with it
    CHECK_EQ(g.registered.load(), 0u);
    CHECK_EQ(g.processEnds.load(), 1u);
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);
    CHECK_EQ(g.rpc[7].load(), 1u);                  // the last queue failed: the process's threads went too
    q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), 0);   // and a next one works
    CHECK(roundTrip(q, 16, 1));
    CHECK_S(dspqueue_close(q), 0);

    // a DSP that does not look at the version (the first-cut code): no wait counts, every packet signalled
    makeFake();
    g.noWaitCounts = true;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    CHECK_EQ(g.lastProbe, UINT32_MAX);
    CHECK_EQ(g.queues[0].creates, 1u);              // the first-cut DSP took the probe itself
    CHECK_EQ(g.queues[0].versions[0], UINT32_MAX);
    uint64_t v = 99;
    CHECK_S(dspqueue_get_stat(q, DSPQUEUE_STAT_SIGNALING_PERF, &v), 0);
    CHECK_EQ(v, 0u);
    const unsigned signals = g.rpc[8].load();
    CHECK(roundTrip(q, 100, 2));
    // a signal for every packet, both ways: the write's and the read's "space freed". The send thread keeps its
    // request as a mask, so the two merge into one RPC when the first is still waiting: one or two, never none.
    // That thread makes the RPC a moment after the request, and this DSP also finds a packet without it (its wait
    // has a limit), so the answer can come first: the first RPC is waited for, and the count is read once the
    // close has joined the thread.
    CHECK(waitFor([&] {return g.rpc[8].load() - signals >= 1u;}));
    CHECK_S(dspqueue_close(q), 0);
    CHECK(g.rpc[8].load() - signals <= 2u);

    // the queue is still imported on the DSP: close refuses until it is not
    makeFake();
    g.importOnCreate = true;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    CHECK_S(dspqueue_close(q), AEE_EBADPARM);
    CHECK(g.queues[0].used);
    setKnob([&] {g.queues[0].imported = false;});   // the DSP module lets go
    CHECK_S(dspqueue_close(q), 0);

    // the DSP process dies under the queue: the receive thread's wait fails, every queue's error callback
    // runs with the connection-reset code, and close still works
    makeFake();
    gErrorSeen = 0;
    gErrorCalls = 0;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, errorCallback, nullptr, &q), 0);
    CHECK(waitFor([] {return g.waiters.load() == 1;}));
    { std::lock_guard<std::mutex> lock(g.mutex); g.killWaitStatus = DSP_PD_EXITED; g.toCpu.notify_all(); }
    CHECK(waitFor([] {return gErrorCalls.load() == 1;}));
    CHECK_EQ(gErrorSeen.load(), AEE_ECONNRESET);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_S(dspqueue_close(q), 0);
    // its last handle's close ended it: the next queue is a new process's, with its own state and waiter
    CHECK_EQ(g.processEnds.load(), 1u);
    CHECK_EQ(g.registered.load(), 0u);
    setKnob([] {g.killWaitStatus = 0;});
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, errorCallback, nullptr, &q), 0);
    CHECK(roundTrip(q, 64, 4));
    CHECK_EQ(gErrorCalls.load(), 1u);
    CHECK_S(dspqueue_close(q), 0);
    CHECK_EQ(g.processEnds.load(), 2u);

    // an older transport without the wait form: the plain invoke carries the wait
    makeFake();
    gTransport.invoke_wait = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    CHECK(roundTrip(q, 64, 3));
    CHECK_EQ(g.waitInvokes.load(), 0u);
    CHECK_S(dspqueue_close(q), 0);

    // the S3 kernel: no MEM_MAP selector. The queue cannot register its buffers, and says so before the shell
    // is told anything; nothing is allocated
    makeFake();
    gTransport.mem_map = nullptr;
    gTransport.mem_unmap = nullptr;
    q = (dspqueue_t)(uintptr_t)2;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), AEE_EUNSUPPORTED);
    CHECK(q == nullptr);
    CHECK(waitFor([] {return g.waiters.load() == 0;}));
    CHECK_EQ(g.rpc[2].load(), 0u);
    CHECK_EQ(g.rpc[3].load(), 0u);
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);

    // a shell without the interface: the open's load error comes back as unsupported
    makeFake();
    gTransport.invoke = [](PfTransport *, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) -> int {
        if (in->handle == 0 && REMOTE_SCALARS_METHOD(in->sc) == 0) {
            uint32_t primROut[2] = {0, (uint32_t)0x80000406u};
            memcpy((void *)(uintptr_t)in->args[2].ptr, primROut, sizeof primROut);
            out->retval = 0;
            return 0;
        }
        out->retval = DSP_EUNSUPPORTED;
        return 0;
    };
    gTransport.invoke_wait = nullptr;
    q = (dspqueue_t)(uintptr_t)2;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 0, 0, nullptr, nullptr, nullptr, &q), AEE_EUNSUPPORTED);
    CHECK(q == nullptr);
    CHECK_EQ(g.allocs.load(), 0u);
    // what the port does not serve: the DSP's import and the multi-domain request
    CHECK_S(dspqueue_import(0xD5A00000ull, nullptr, nullptr, nullptr, &q), AEE_EUNSUPPORTED);
    dspqueue_request_payload req = {};
    req.id = DSPQUEUE_CREATE;
    CHECK_S(dspqueue_request(&req), AEE_EUNSUPPORTED);
}

static void failed_process_init()
{
    makeFake();
    // Another handle keeps the process, so the queue interface's close is a call of its own, which the shell refuses.
    remote_handle64 other = 0;
    CHECK_S(remote_handle64_open(dspqueue_rpc_URI, &other), 0);
    g.failInitAfterBind = true;
    g.refuseClose = true;
    dspqueue_t q = nullptr;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), DSP_EBADPARM);
    CHECK(q == nullptr);
    CHECK_EQ(g.memUnmaps.load(), 0u);
    CHECK_EQ(g.frees.load(), 0u);
    auto *state = g.state;
    CHECK(state != nullptr);
    // The end of the process ends the retained registration.
    g.refuseClose = false;
    CHECK(g.registered != 0 && !g.processEnds);
    CHECK_S(remote_handle64_close(other), 0);
    CHECK_EQ(g.processEnds.load(), 1u);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, rpcmem_to_fd(state), state, 1024), AEE_ENOSUCHMAP);
    rpcmem_free(state);

    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), DSP_EBADPARM);
    CHECK(q == nullptr);
    CHECK(g.state == nullptr);
    CHECK_EQ(g.registered.load(), 0u);
    CHECK_EQ(g.allocs.load(), g.frees.load());
    g.failInitAfterBind = false;
    CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
    if (q) CHECK_S(dspqueue_close(q), 0);
}

void dspqueue_host_tests() {
    create_and_close();
    traffic();
    full_queue();
    buffer_packets();
    early_wakeup();
    callback_mode();
    errors_and_fallbacks();
    failed_process_init();
    // twenty queues one after another: every buffer given back, no thread and no registration left
    makeFake();
    for (unsigned i = 0; i < 20; ++i) {
        dspqueue_t q = nullptr;
        CHECK_S(dspqueue_create(CDSP_DOMAIN_ID, 0, 4096, 4096, nullptr, nullptr, nullptr, &q), 0);
        CHECK(roundTrip(q, (uint32_t)i * 13 % 500 + 1, (uint8_t)i));       // at least one byte: an empty message is no message
        CHECK_S(dspqueue_close(q), 0);
        CHECK(waitFor([] {return g.waiters.load() == 0;}));
    }
    CHECK_EQ(g.allocs.load() - g.frees.load(), 0u);
    CHECK_EQ(g.registered.load(), 0u);
    CHECK_EQ(g.processEnds.load(), 20u);
    CHECK_EQ(g.badPackets.load(), 0u);
    CHECK_EQ(g.badShape.load(), 0u);
    stopFake();
    printf("dspqueue host tests: %u checks, %u failures\n", dspqueue_host_checks, dspqueue_host_failures);
}
