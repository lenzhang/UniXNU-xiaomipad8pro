// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The DSP for host tests: the parts of the DSP's shell npu_skel.c calls (threads, semaphores, the vector and matrix
// units' locks, the VTCM, power votes) and, on the other side, the FastRPC calls the helper's child makes
// (tooling/native/fastrpc/include/{remote,rpcmem}.h), which here reach npu_skel.c in the same process.
// NPU_MODEL=WHAT[,WHAT...] makes it fail as a tablet could: nofile (the library is not there), nodriver, novtcm, nohmx,
// version (another skeleton), wrong[@N] (from the Nth graph on every result is 5 % off), fail[@N], abort[@N] (the DSP
// process dies: every call from then on answers connection reset), hang[@N], slow (each graph takes 0.2 s).
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "AEEStdErr.h"
#include "remote.h"
#include "rpcmem.h"

#include "../../npu_skel_abi.h"

typedef struct { void *pv; uint32_t nLen; } DspBuf;
typedef union { DspBuf buf; uint64_t h64; } DspArg;
int x1e_npu_skel_handle_invoke(uint64_t handle, uint32_t sc, DspArg *pra);
extern const char x1e_npu_skel_handle_invoke_uri[];

static _Atomic int g_graphs, g_dead;
static int asked(const char *what)
{
    const char *all = getenv("NPU_MODEL"), *at = all ? strstr(all, what) : NULL;
    if (!at) return 0;
    at += strlen(what);
    return *at != '@' || g_graphs >= atoi(at + 1);
}

// ---- the shell: threads, semaphores, locks
enum { kThreads = 64, kSems = 4096 };
static pthread_t g_thread[kThreads];
static _Atomic uint32_t g_threads;
int npu_model_thread_create(uint32_t *id, const void *attr, void *(*start)(void *), void *arg)
{
    (void)attr;
    const uint32_t n = g_threads++;
    assert(n < kThreads);
    *id = n + 1;
    return pthread_create(&g_thread[n], NULL, start, arg);
}
int npu_model_thread_join(uint32_t id, void **result) { const int rc = pthread_join(g_thread[id - 1], result); if (id == g_threads) g_threads--; return rc; }

static struct { pthread_mutex_t lock; pthread_cond_t up; uint32_t count; } g_sem[kSems];
static _Atomic uint32_t g_sems;
void qurt_sem_init_val(uint32_t *sem, uint16_t value)
{
    const uint32_t n = g_sems++;
    assert(n < kSems);
    pthread_mutex_init(&g_sem[n].lock, NULL); pthread_cond_init(&g_sem[n].up, NULL);
    g_sem[n].count = value;
    *sem = n;
}
int qurt_sem_down(uint32_t *sem)
{
    pthread_mutex_lock(&g_sem[*sem].lock);
    while (!g_sem[*sem].count) pthread_cond_wait(&g_sem[*sem].up, &g_sem[*sem].lock);
    g_sem[*sem].count--;
    return pthread_mutex_unlock(&g_sem[*sem].lock);
}
int qurt_sem_add(uint32_t *sem, uint32_t n)
{
    pthread_mutex_lock(&g_sem[*sem].lock);
    g_sem[*sem].count += n;
    pthread_cond_broadcast(&g_sem[*sem].up);
    return pthread_mutex_unlock(&g_sem[*sem].lock);
}
static _Thread_local int t_hvx;
static _Atomic int g_hvx, g_hmx, g_votes;
int qurt_hvx_lock(int mode) { assert(mode == 1 && !t_hvx); t_hvx = 1; g_hvx++; return 0; }
int qurt_hvx_unlock(void) { assert(t_hvx); t_hvx = 0; g_hvx--; return 0; }
int qurt_hvx_get_units(void) { return 4; }
int qurt_hvx_reserve(unsigned n) { (void)n; return 4; }
uint64_t HAP_perf_get_time_us(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }
// Votes for the vector (2) and matrix (13) units: what is raised must be lowered before the session closes.
int HAP_power_set(void *context, void *request)
{
    const uint8_t *r = request;
    uint32_t type;
    assert(context);
    memcpy(&type, r, 4);
    if (type == 2 || type == 13) g_votes += r[8] ? 1 : -1;
    return 0;
}

// ---- the VTCM and the matrix unit's lock
enum { kVtcm = 8 << 20 };
static uint8_t *g_vtcm;
void npu_model_vtcm(uint8_t **base, uint32_t *bytes, int *locked) { *base = g_vtcm; *bytes = kVtcm; *locked = g_hmx > 0; }
int compute_resource_query_VTCM(uint32_t app, uint32_t *total, void *l0, uint32_t *avail, void *l1) { (void)app; (void)l0; (void)l1; *total = *avail = kVtcm; return 0; }
int compute_resource_attr_init(void *attr) { memset(attr, 0, 128); return 0; }
int compute_resource_attr_set_serialize(void *attr, uint8_t b) { (void)attr; (void)b; return 0; }
int compute_resource_attr_set_cache_mode(void *attr, uint8_t m) { (void)attr; (void)m; return 0; }
int compute_resource_attr_set_vtcm_param_v2(void *attr, uint32_t total, uint32_t least, uint32_t page) { (void)attr; (void)page; assert(total <= kVtcm && least <= total); return 0; }
int compute_resource_attr_set_vtcm_param(void *attr, uint32_t size, uint8_t single) { (void)attr; (void)size; (void)single; return 0; }
int compute_resource_attr_set_hmx_param(void *attr, uint8_t b) { (void)attr; (void)b; return 0; }
uint32_t compute_resource_acquire(void *attr, uint32_t timeout_us)
{
    (void)attr; (void)timeout_us;
    if (asked("novtcm")) return 0;
    assert(!g_vtcm);
    if (posix_memalign((void **)&g_vtcm, kVtcm, kVtcm)) return 0;
    memset(g_vtcm, 0x7e, kVtcm);                    // not a number: what nobody wrote shows
    return 7;
}
int compute_resource_attr_get_vtcm_ptr_v2(void *attr, void **ptr, uint32_t *size) { (void)attr; *ptr = g_vtcm; *size = kVtcm; return 0; }
void *compute_resource_attr_get_vtcm_ptr(void *attr) { (void)attr; return g_vtcm; }
int compute_resource_hmx_lock2(uint32_t context, uint32_t mode) { (void)mode; assert(context == 7); if (asked("nohmx")) return -1; g_hmx++; return 0; }
int compute_resource_hmx_lock(uint32_t context) { return compute_resource_hmx_lock2(context, 1); }
int compute_resource_hmx_unlock2(uint32_t context, uint32_t mode) { (void)mode; assert(context == 7 && g_hmx > 0); g_hmx--; return 0; }
int compute_resource_hmx_unlock(uint32_t context) { return compute_resource_hmx_unlock2(context, 1); }
int compute_resource_release(uint32_t context) { assert(context == 7); free(g_vtcm); g_vtcm = NULL; return 0; }
int compute_resource_acquire_cached(uint32_t context, uint32_t timeout_us) { (void)context; (void)timeout_us; return 0; }
int compute_resource_release_cached(uint32_t context) { (void)context; return 0; }

// ---- FastRPC: the port's rules (remote_darwin.c): a pointer rpcmem returned travels as that buffer, any other is copied
enum { kBuffers = 128 };
static struct { void *base; size_t bytes; } g_buffer[kBuffers];
void *rpcmem_alloc2(int heap, uint32_t flags, size_t size)
{
    (void)heap; (void)flags;
    if (!size || size > UINT32_MAX || asked("nomemory")) return NULL;
    for (int i = 0; i < kBuffers; i++) if (!g_buffer[i].base) {
        const size_t bytes = (size + 4095) & ~(size_t)4095;
        if (posix_memalign(&g_buffer[i].base, 4096, bytes)) return g_buffer[i].base = NULL;
        g_buffer[i].bytes = size;
        memset(g_buffer[i].base, 0x7e, bytes);
        return g_buffer[i].base;
    }
    return NULL;
}
void *rpcmem_alloc(int heap, uint32_t flags, int size) { return size > 0 ? rpcmem_alloc2(heap, flags, (size_t)size) : NULL; }
void rpcmem_free(void *p) { for (int i = 0; p && i < kBuffers; i++) if (g_buffer[i].base == p) { free(p); g_buffer[i].base = NULL; } }
void rpcmem_init(void) {}
void rpcmem_deinit(void) {}
const char *pf_remote_dlerror(void) { return asked("nofile") ? "cannot open libpiano_npu_skel.so" : ""; }
int remote_session_control(uint32_t request, void *data, uint32_t bytes) { return asked("nodriver") || request != DSPRPC_CONTROL_UNSIGNED_MODULE || !data || !bytes ? AEE_EUNSUPPORTED : 0; }

static int g_open;
int remote_handle64_open(const char *name, remote_handle64 *handle)
{
    DspArg a[3] = {{{0}}};
    if (asked("nodriver")) return AEE_ECONNREFUSED;
    if (asked("nofile")) return (int)0x80000406;
    if (strcmp(name, x1e_npu_skel_handle_invoke_uri)) return AEE_EBADPARM;
    const int rc = x1e_npu_skel_handle_invoke(0, REMOTE_SCALARS_MAKEX(0, 0, 2, 0, 0, 1), a);
    if (!rc) { *handle = a[2].h64; g_open = 1; }
    return rc;
}
int remote_handle64_close(remote_handle64 handle)
{
    DspArg a[1] = {{.h64 = handle}};
    if (g_dead) return AEE_ECONNRESET;
    assert(g_open);
    g_open = 0;
    const int rc = x1e_npu_skel_handle_invoke(handle, REMOTE_SCALARS_MAKEX(0, 1, 0, 0, 1, 0), a);
    assert(!g_votes && !g_hvx && !g_hmx && !g_vtcm);          // the session leaves no vote, lock or memory behind
    return rc;
}
int remote_handle64_invoke(remote_handle64 handle, uint32_t sc, remote_arg *pra)
{
    const uint32_t n_in = REMOTE_SCALARS_INBUFS(sc), n = n_in + REMOTE_SCALARS_OUTBUFS(sc), method = REMOTE_SCALARS_METHOD(sc);
    DspArg a[32];
    void *copy[32] = {0};
    if (n > 32) return AEE_EBADPARM;
    if (g_dead) return AEE_ECONNRESET;
    assert(g_open);
    if (method == X1E_NPU_SKEL_METHOD_EXEC_GRAPH) {
        g_graphs++;
        if (asked("abort")) { g_dead = 1; return AEE_ECONNRESET; }
        if (asked("fail")) return -4;
        if (asked("hang")) for (;;) pause();
        if (asked("slow")) usleep(200000);
    }
    for (uint32_t i = 0; i < n; i++) {
        size_t have = 0;
        for (int b = 0; b < kBuffers; b++) if (g_buffer[b].base && g_buffer[b].base == pra[i].buf.pv) have = g_buffer[b].bytes;
        if (have && pra[i].buf.nLen > have) return AEE_EBADPARM;
        if (!have && pra[i].buf.nLen) { copy[i] = malloc(pra[i].buf.nLen); memcpy(copy[i], pra[i].buf.pv, pra[i].buf.nLen); }
        a[i].buf = (DspBuf){copy[i] ? copy[i] : pra[i].buf.pv, (uint32_t)pra[i].buf.nLen};
    }
    const int rc = x1e_npu_skel_handle_invoke(handle, sc, a);
    if (!rc && method == X1E_NPU_SKEL_METHOD_SYS_INFO && asked("version")) ((uint32_t *)a[0].buf.pv)[8]++;
    if (!rc && method == X1E_NPU_SKEL_METHOD_EXEC_GRAPH && asked("wrong")) {
        _Float16 *v = a[n - 1].buf.pv;                         // the last argument holds the outputs
        for (uint32_t i = 0; i < a[n - 1].buf.nLen / 2; i++) v[i] *= 1.05f;
    }
    for (uint32_t i = 0; i < n; i++) if (copy[i]) { if (i >= n_in) memcpy(pra[i].buf.pv, copy[i], pra[i].buf.nLen); free(copy[i]); }
    return rc;
}
