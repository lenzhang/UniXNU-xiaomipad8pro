// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// remote_darwin.c: the remote API's Darwin core (the NPU lane's S4 port of qualcomm/fastrpc's
// remote_handle_open/invoke/close; see UPSTREAM). The invoke staging replaces src/fastrpc_apps_user.c's
// ioctl wrapper: an rpcmem pointer travels as a mapped DMA buffer (its handle in the fd field), a
// plain pointer travels inline; the open and the close ride the shell's remotectl service (the well-known
// handle 0) with the wire the IDL stubs build. Every structure and selector is the kernel user client's
// (cdsprpc_darwin.h; the other half in package/PianoFastrpc/PianoFastrpcUserClient.cpp).
#include "remote.h"
#include "cdsprpc_darwin.h"
#include "AEEStdErr.h"
#include "transport.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static int pfTraceEnabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("PIANO_FASTRPC_TRACE");
        cached = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return cached;
}

PfTransport *pf_transport_override = NULL;
static pthread_once_t gOnce = PTHREAD_ONCE_INIT;
static PfTransport *gT = NULL;
static void openReal(void) { gT = pf_darwin_open(); }

PfTransport *pf_port_transport(void) {
    if (pf_transport_override) return pf_transport_override;
    pthread_once(&gOnce, openReal);
    return gT;
}

/* The remotectl service's well-known handle and method ids (upstream inc/remotectl.h's
 * _const_remotectl_handle and src/remotectl_stub.c's _mid values). */
#define PF_RM_HANDLE 0u
#define PF_RMID_OPEN 0u
#define PF_RMID_CLOSE 1u
#define PF_DLERROR_BYTES 255u          /* the reference's dlerrstr[255] (fastrpc_apps_user.c) */

/* The DSP loader's own words for the last open or close it refused, per thread. The code alone does not say what the
 * loader saw: 0x80000406 is every dlopen failure, from a missing file to a damaged ELF header. */
static _Thread_local char gDlerror[PF_DLERROR_BYTES + 1];
const char *pf_remote_dlerror(void) {return gDlerror;}

/* text comes from the DSP: no NUL is guaranteed, and bytes that do not print become '?'. */
static void keepDlerror(const char *what, const char *name, int code, const char text[PF_DLERROR_BYTES]) {
    uint32_t n = 0;
    for (; n < PF_DLERROR_BYTES && text[n]; ++n) gDlerror[n] = text[n] >= 0x20 && text[n] < 0x7f ? text[n] : '?';
    gDlerror[n] = 0;
    fprintf(stderr, "fastrpc-user: %s %s refused by the DSP: 0x%x, dlerror \"%s\"\n", what, name, (unsigned)code, gDlerror);
}

/* The transport's errno as the remote API's callers get it. ECONNRESET is the one with a meaning of its own there: the DSP
 * process has ended, and everything that was opened or mapped in it is gone. */
static int transportError(int rc) {return rc == ECONNRESET ? AEE_ECONNRESET : rc;}

/* The invoke returns the transport status. The output carries the raw DSP status or negated transport errno. */
static int transportInvoke(struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    PfTransport *t = pf_port_transport();
    if (!t || !t->invoke) return PF_AEE_ECONNREFUSED;
    memset(out, 0, sizeof *out);
    const int rc = t->invoke(t, in, out);
    if (rc) {
        out->retval = -rc;
        return transportError(rc);
    }
    return 0;
}

/* The inline-arg staging: pra[i] becomes a PfDspArg — mapped when pv is an rpcmem pointer (the registry's
 * handle rides the fd field; the kernel checks the length against the buffer), inline otherwise. The
 * output bit comes from the sc (args nIn..nIn+nOut-1), exactly what the kernel's wire build marks. */
static int stageArgs(uint32_t sc, remote_arg *pra, struct PfDspInvokeIn *in) {
    const uint32_t nIn = REMOTE_SCALARS_INBUFS(sc), nOut = REMOTE_SCALARS_OUTBUFS(sc);
    const uint32_t n = nIn + nOut;
    if (REMOTE_SCALARS_INHANDLES(sc) || REMOTE_SCALARS_OUTHANDLES(sc)) return AEE_EUNSUPPORTED;
    if (n > PF_UC_MAX_ARGS) return AEE_EBADPARM;
    for (uint32_t i = 0; i < n; ++i) {
        const remote_buf *b = &pra[i].buf;
        struct PfDspArg *a = &in->args[i];
        memset(a, 0, sizeof *a);
        a->length = (uint64_t)b->nLen;
        a->attr = (i >= nIn && i < nIn + nOut) ? 1u : 0u;
        int32_t fd = 0;
        uint64_t bytes = 0;
        if (b->pv && pf_rpcmem_lookup(b->pv, &fd, &bytes) == 0) {
            a->fd = fd;                       /* mapped: the kernel takes the buffer's own DSP address */
            if ((uint64_t)b->nLen > bytes) return AEE_EBADPARM;
        } else {
            a->ptr = (uint64_t)(uintptr_t)b->pv;
            a->fd = 0;
        }
    }
    in->n = n;
    return 0;
}

static int invokeCommon(remote_handle h, uint32_t sc, remote_arg *pra) {
    if (!pra) return AEE_EBADPARM;
    struct PfDspInvokeIn in;
    memset(&in, 0, sizeof in);
    in.handle = (uint32_t)h;
    in.sc = sc;
    int rc = stageArgs(sc, pra, &in);
    if (rc) return rc;
    struct PfDspInvokeOut out;
    rc = transportInvoke(&in, &out);
    if (rc) return rc;                    /* a transport errno (positive); the retval carried it negated */
    return out.retval;                    /* the DSP's raw status */
}

int remote_handle_invoke(remote_handle h, uint32_t dwScalars, remote_arg *pra) {
    return invokeCommon(h, dwScalars, pra);
}

int remote_handle64_invoke(remote_handle64 h, uint32_t dwScalars, remote_arg *pra) {
    return invokeCommon((remote_handle)h, dwScalars, pra);
}

/* ---- the DSP process ----
 * This client has one of its own, as with the reference library. The driver makes it at the first call that needs it. It ends
 * as domain_deinit ends it there: with the last remote_handle64_close while no 32-bit handle is open, and when an open or a
 * close finds it dead with nothing open in it. Its end is also what lets the DSP sleep: a module's power votes live as long
 * as the process. The next open or fastrpc_mmap gets a new one. */
static remote_handle *gOpen;
static uint32_t gOpenCount, gOpenRoom, gOpening;     /* gOpening: opens on their way, each with its room in the list */
static pthread_mutex_t gOpenLock = PTHREAD_MUTEX_INITIALIZER;   /* held while the process ends: an open waits for that */
static void forgetMaps(void);

static void endProcessLocked(void) {
    PfTransport *t = pf_port_transport();
    const int rc = t && t->end_process ? t->end_process(t) : ENOTTY;
    if (rc) fprintf(stderr, "fastrpc-user: the DSP process could not be ended: errno %d\n", rc);
    forgetMaps();
}
/* rc is what an open or a close got. */
static void replaceDeadLocked(int rc) {
    if ((rc == AEE_ECONNRESET || rc == PF_DSP_PROCESS_EXITING) && !gOpenCount && !gOpening) endProcessLocked();
}

/* The dynamic open (upstream's remotectl_open): primIn {namelen (NUL-inclusive), dlerrorLen}, the name,
 * primROut {handle, nErr}, the dlerror text. sc = REMOTE_SCALARS_MAKEX(0, 0, 2, 2, 0, 0). */
static int openModule(const char *name, remote_handle *ph) {
    const uint32_t namelen = (uint32_t)strlen(name) + 1;
    uint32_t primIn[2] = {namelen, PF_DLERROR_BYTES};
    uint32_t primROut[2] = {0, 0};
    char dlerr[PF_DLERROR_BYTES] = {0};
    struct PfDspInvokeIn in;
    memset(&in, 0, sizeof in);
    in.handle = PF_RM_HANDLE;
    in.sc = REMOTE_SCALARS_MAKEX(0, PF_RMID_OPEN, 2, 2, 0, 0);
    in.n = 4;
    in.args[0].ptr = (uint64_t)(uintptr_t)primIn;
    in.args[0].length = sizeof primIn;
    in.args[1].ptr = (uint64_t)(uintptr_t)name;
    in.args[1].length = namelen;
    in.args[2].ptr = (uint64_t)(uintptr_t)primROut;
    in.args[2].length = sizeof primROut;
    in.args[2].attr = 1;
    in.args[3].ptr = (uint64_t)(uintptr_t)dlerr;
    in.args[3].length = PF_DLERROR_BYTES;
    in.args[3].attr = 1;
    struct PfDspInvokeOut out;
    gDlerror[0] = 0;
    int rc = transportInvoke(&in, &out);
    if (rc) return rc;
    if (out.retval) return out.retval;          /* the remotectl invoke itself failed on the DSP */
    if (primROut[1]) {                          /* the DSP's load error (dlerror's code) */
        keepDlerror("open", name, (int)primROut[1], dlerr);
        return (int)primROut[1];
    }
    *ph = primROut[0];
    return 0;
}

int remote_handle_open(const char *name, remote_handle *ph) {
    if (!name || !ph) return AEE_EBADPARM;
    if (name[0] && strchr(ITRANSPORT_PREFIX, name[0])) return AEE_EUNSUPPORTED;   /* the PD-lifecycle names */
    pthread_mutex_lock(&gOpenLock);
    if (gOpenCount + gOpening == gOpenRoom) {
        remote_handle *more = realloc(gOpen, (gOpenRoom + 16) * sizeof *gOpen);
        if (more) {gOpen = more; gOpenRoom += 16;}
    }
    const int room = gOpenCount + gOpening < gOpenRoom;
    gOpening += (uint32_t)room;
    pthread_mutex_unlock(&gOpenLock);
    if (!room) return AEE_ENOMEMORY;
    const int rc = openModule(name, ph);
    pthread_mutex_lock(&gOpenLock);
    --gOpening;
    if (!rc) gOpen[gOpenCount++] = *ph;
    replaceDeadLocked(rc);
    pthread_mutex_unlock(&gOpenLock);
    return rc;
}

int remote_handle64_open(const char *name, remote_handle64 *ph) {
    if (!name || !ph) return AEE_EBADPARM;
    remote_handle h = INVALID_HANDLE;
    const int rc = remote_handle_open(name, &h);
    if (!rc) *ph = (remote_handle64)h;
    return rc;
}

/* The close (upstream's remotectl_close): primIn {handle, dlerrorLen}, primROut {nErr}, the dlerror text.
 * sc = REMOTE_SCALARS_MAKEX(0, 1, 1, 2, 0, 0). */
static int closeModule(remote_handle h) {
    uint32_t primIn[2] = {(uint32_t)h, PF_DLERROR_BYTES};
    uint32_t primROut[1] = {0};
    char dlerr[PF_DLERROR_BYTES] = {0};
    struct PfDspInvokeIn in;
    memset(&in, 0, sizeof in);
    in.handle = PF_RM_HANDLE;
    in.sc = REMOTE_SCALARS_MAKEX(0, PF_RMID_CLOSE, 1, 2, 0, 0);
    in.n = 3;
    in.args[0].ptr = (uint64_t)(uintptr_t)primIn;
    in.args[0].length = sizeof primIn;
    in.args[1].ptr = (uint64_t)(uintptr_t)primROut;
    in.args[1].length = sizeof primROut;
    in.args[1].attr = 1;
    in.args[2].ptr = (uint64_t)(uintptr_t)dlerr;
    in.args[2].length = PF_DLERROR_BYTES;
    in.args[2].attr = 1;
    struct PfDspInvokeOut out;
    const int rc = transportInvoke(&in, &out);
    if (rc) return rc;
    if (out.retval) return out.retval;
    if (primROut[0]) {
        char handle[16];
        snprintf(handle, sizeof handle, "handle %u", (unsigned)h);
        keepDlerror("close", handle, (int)primROut[0], dlerr);
    }
    return (int)primROut[0];              /* the DSP's close error, or 0 */
}

/* last_ends: the end of the process takes the place of the last handle's close. A handle that is not in the list is the DSP's
 * to refuse, and ends nothing. */
static int closeHandle(remote_handle h, int last_ends) {
    if (h == INVALID_HANDLE) return PF_AEE_EINVHANDLE;
    pthread_mutex_lock(&gOpenLock);
    uint32_t i = 0;
    while (i < gOpenCount && gOpen[i] != h) ++i;
    const int known = i < gOpenCount;
    if (known) gOpen[i] = gOpen[--gOpenCount];
    const int last = known && last_ends && !gOpenCount && !gOpening;
    if (last) endProcessLocked();
    pthread_mutex_unlock(&gOpenLock);
    gDlerror[0] = 0;
    if (last) return 0;
    const int rc = closeModule(h);
    pthread_mutex_lock(&gOpenLock);
    replaceDeadLocked(rc);
    pthread_mutex_unlock(&gOpenLock);
    return rc;
}
int remote_handle_close(remote_handle h) {return closeHandle(h, 0);}
int remote_handle64_close(remote_handle64 h) {return closeHandle((remote_handle)h, 1);}

int remote_handle_control(uint32_t req, void *data, uint32_t datalen) {
    if (req != DSPRPC_GET_DSP_INFO) return AEE_EUNSUPPORTED;
    if (!data || datalen < sizeof(fastrpc_capability)) return AEE_EBADPARM;
    fastrpc_capability query;
    memcpy(&query, data, sizeof query);
    const int rc = fastrpc_get_cap(query.domain, query.attribute_ID, &query.capability);
    memcpy(data, &query, sizeof query);
    return rc;
}
int remote_handle64_control(remote_handle64 h, uint32_t req, void *data, uint32_t datalen) {
    (void)h; (void)req; (void)data; (void)datalen;
    return AEE_EUNSUPPORTED;
}
/* ---- the session controls ggml-hexagon's session init makes before it opens anything ----
 * There is one domain (the CDSP), and a client has one session in it (0): its unsigned DSP process. The requests the backend's
 * session init needs are answered for that one, the way the reference library answers them (fastrpc_apps_user.c's
 * remote_session_control); everything else, among it the PD status notifications, is AEE_EUNSUPPORTED (dspqueue only warns
 * about those). */
static int queueDomain(int domain) {return domain == -1 || domain == CDSP_DOMAIN_ID;}

static int sessionControl(uint32_t req, void *data, uint32_t datalen) {
    switch (req) {
    case DSPRPC_CONTROL_UNSIGNED_MODULE: {
        struct remote_rpc_control_unsigned_module *u = (struct remote_rpc_control_unsigned_module *)data;
        if (datalen != sizeof *u || !u || !queueDomain(u->domain)) return AEE_EBADPARM;
        return 0;                                   /* every process the driver makes is an unsigned shell's */
    }
    case FASTRPC_GET_EFFECTIVE_DOMAIN_ID: {
        remote_rpc_effective_domain_id_t *eff = (remote_rpc_effective_domain_id_t *)data;
        if (datalen != sizeof *eff || !eff || !eff->domain_name) return AEE_EBADPARM;
        if (strcmp(eff->domain_name, CDSP_DOMAIN_NAME)) return AEE_EBADPARM;   /* the one DSP there is */
        if (eff->session_id != 0) return AEE_ENOSESSION;      /* no second session on this driver */
        eff->effective_domain_id = CDSP_DOMAIN_ID;
        return 0;
    }
    case FASTRPC_GET_URI: {
        remote_rpc_get_uri_t *u = (remote_rpc_get_uri_t *)data;
        if (datalen != sizeof *u || !u || !u->domain_name) return AEE_EBADPARM;
        if (strcmp(u->domain_name, CDSP_DOMAIN_NAME)) return AEE_EBADPARM;    /* the one DSP there is */
        if (!u->module_uri || !u->module_uri_len) return AEE_EBADPARM;
        if (u->session_id != 0) return AEE_ENOSESSION;
        if (!u->uri) return AEE_EBADPARM;
        /* The reference appends the domain and the session to the module URI and strips them again before the
         * open. Here they name the one session there is, so the URI collapses to the module's own. The size rule is
         * the reference's: the caller's room must hold the URI and its NUL, or the answer is AEE_EBADSIZE. */
        const size_t room = strlen(u->module_uri) + 1;
        if (u->uri_len < room) return AEE_EBADSIZE;
        memcpy(u->uri, u->module_uri, room);
        return 0;
    }
    default:
        return AEE_EUNSUPPORTED;
    }
}

int remote_session_control(uint32_t req, void *data, uint32_t datalen) {
    return sessionControl(req, data, datalen);
}

void remote_register_buf(void *buf, int size, int fd) {(void)buf; (void)size; (void)fd;}
void remote_register_buf_attr(void *buf, int size, int fd, int attr) {(void)buf; (void)size; (void)fd; (void)attr;}

/* ---- fastrpc_mmap: the buffer registrations the queue library needs ----
 * The SDK's fastrpc_mmap (upstream fastrpc_mem.c's) maps a DMA buffer's fd into the DSP process and tags the
 * mapping with that fd: DSP code then finds the buffer by the number (dspqueue's process state and queue buffer,
 * and every buffer a queue packet refers to; fastrpc_buffer_ref answers the packet paths' lookups). Here the fd is
 * the user client's buffer handle: the kernel's MEM_MAP selector registers the buffer with the shell under that
 * number, and MEM_UNMAP ends it. The first port answered 0 and did nothing, which left the shell without the
 * table entry dspqueue's create_queue resolves: dspqueue_create then could not work.
 * One registration per fd (a second map is AEE_EALREADY, as upstream's list answers), held by the caller's
 * references: dspqueue packets add (REF) and drop (DEREF) them, and the munmap refuses while one is outstanding.
 * A registration also ends with the DSP process, whatever references are left (upstream's fastrpc_mem_close). */
#define PF_MAP_SLOTS 128u
struct PfMapRec {
    int32_t fd;
    uint32_t refs;
    uint64_t length, vaddr;
    void *va;
    int kernel;                                      /* 1: the kernel's MEM_MAP registered it (0: the diagnostic below) */
};
static struct PfMapRec gMaps[PF_MAP_SLOTS];
static pthread_mutex_t gMapLock = PTHREAD_MUTEX_INITIALIZER;

static struct PfMapRec *mapOf(int fd) {
    if (fd <= 0) return NULL;                        /* a free slot is fd 0: it is never a registration (handles start at 1) */
    for (unsigned i = 0; i < PF_MAP_SLOTS; ++i)
        if (gMaps[i].fd == fd) return &gMaps[i];
    return NULL;
}
static struct PfMapRec *mapSlot(void) {
    for (unsigned i = 0; i < PF_MAP_SLOTS; ++i)
        if (gMaps[i].fd == 0) return &gMaps[i];
    return NULL;
}
/* Not those that are being registered: their caller still has the slot. */
static void forgetMaps(void) {
    pthread_mutex_lock(&gMapLock);
    for (unsigned i = 0; i < PF_MAP_SLOTS; ++i)
        if (gMaps[i].refs) gMaps[i] = (struct PfMapRec){0, 0, 0, 0, NULL, 0};
    pthread_mutex_unlock(&gMapLock);
}
/* PIANO_FASTRPC_MMAP=skip: a DIAGNOSTIC for the one open point of the dspqueue analysis (is the kernel's MEM_MAP
 * needed on the bypass bank, or does the shell's create_queue resolve the fd without it?). The registration then
 * lives in the port's own table only and the kernel is never asked; dspqueue_create's create_queue answers what
 * the shell makes of an fd it was never told about. Never a default; read at every call so a test can flip it. */
static int mmapSkipKernel(void) {
    const char *e = getenv("PIANO_FASTRPC_MMAP");
    return e && !strcmp(e, "skip");
}
static int mapFlagsOk(uint32_t flags) {
    /* upstream: 0 <= flags < FASTRPC_MAP_MAX (FASTRPC_MAP_FD_NOMAP + 1) and not the reserved one; plus the SDK's
     * extended form of the delayed map, the one flag above that range ggml-hexagon asks for. */
    return (flags < 17u && flags != 1u) || flags == (uint32_t)FASTRPC_MAP_FD_DELAYED_EXTENDED;
}

int fastrpc_mmap(int domain, int fd, void *addr, int offset, size_t length, enum fastrpc_map_flags flags) {
    if (!queueDomain(domain)) return AEE_EBADPARM;
    /* fd is the user client's buffer handle on this port (they start at 1); the reference's other rules follow */
    if (fd <= 0 || offset != 0 || !length) return AEE_EBADPARM;
    if (!mapFlagsOk((uint32_t)flags)) return AEE_EBADPARM;
    PfTransport *t = pf_port_transport();
    if (!t || !t->invoke) return AEE_ECONNREFUSED;
    const int skip = mmapSkipKernel();
    if (!t->mem_map && !skip) return AEE_EUNSUPPORTED;   /* a kernel without the MEM_MAP selector */
    /* The slot is taken under the lock before the kernel is asked (with no reference yet: a lookup during the
     * registration answers AEE_ERPC), so two maps of one fd cannot both reach the kernel. */
    pthread_mutex_lock(&gMapLock);
    int nErr = 0;
    struct PfMapRec *slot = mapOf(fd);
    if (slot) nErr = AEE_EALREADY;
    else {
        slot = mapSlot();
        if (slot) *slot = (struct PfMapRec){fd, 0, 0, 0, NULL, 0};
        else nErr = AEE_ENOMEMORY;
    }
    pthread_mutex_unlock(&gMapLock);
    if (nErr) return nErr;
    uint64_t vaddr = 0;
    int32_t dspStatus = 0;
    const int rc = skip ? 0 : t->mem_map(t, fd, (uint32_t)flags, 0, length, &vaddr, &dspStatus);
    if (rc) {
        if (pfTraceEnabled())
            fprintf(stderr, "fastrpc-user: fastrpc_mmap(fd %d, flags %#x, %zu bytes) -> transport=%d dsp=0x%x\n",
                    fd, (unsigned)flags, length, rc, (unsigned)dspStatus);
        pthread_mutex_lock(&gMapLock);
        if (mapOf(fd) == slot) *slot = (struct PfMapRec){0, 0, 0, 0, NULL, 0};
        pthread_mutex_unlock(&gMapLock);
        if (rc == ENOTTY || dspStatus == (int32_t)(DSP_AEE_EOFFSET + AEE_EUNSUPPORTED)) return AEE_EUNSUPPORTED;
        if (rc == EINVAL) return AEE_EBADPARM;
        if (rc == ECONNRESET) return AEE_ECONNRESET;
        return AEE_EFAILED;
    }
    pthread_mutex_lock(&gMapLock);
    *slot = (struct PfMapRec){fd, 1, length, vaddr, addr, !skip};
    pthread_mutex_unlock(&gMapLock);
    return 0;
}

int fastrpc_munmap(int domain, int fd, void *addr, size_t length) {
    (void)addr; (void)length;                       /* the reference finds the registration by the fd alone */
    if (!queueDomain(domain)) return AEE_EBADPARM;
    if (fd < 0) return AEE_EBADPARM;
    PfTransport *t = pf_port_transport();
    if (!t) return AEE_ECONNREFUSED;
    pthread_mutex_lock(&gMapLock);
    struct PfMapRec *m = mapOf(fd);
    int nErr = m ? 0 : AEE_ENOSUCHMAP;
    if (m && m->refs > 1) nErr = AEE_EBADPARM;      /* references taken by queue packets are still outstanding */
    pthread_mutex_unlock(&gMapLock);
    if (nErr) return nErr;
    if (!m->kernel) {                               /* PIANO_FASTRPC_MMAP=skip: the kernel never heard of it */
        pthread_mutex_lock(&gMapLock);
        if (mapOf(fd) == m) *m = (struct PfMapRec){0, 0, 0, 0, NULL, 0};
        pthread_mutex_unlock(&gMapLock);
        return 0;
    }
    if (!t->mem_unmap) return AEE_EUNSUPPORTED;
    int32_t dspStatus = 0;
    const int rc = t->mem_unmap(t, fd, m->vaddr, m->length, &dspStatus);
    if (rc) return rc == ENOTTY ? AEE_EUNSUPPORTED : rc == EINVAL ? AEE_EBADPARM : rc == ECONNRESET ? AEE_ECONNRESET : AEE_EFAILED;
    pthread_mutex_lock(&gMapLock);
    if (mapOf(fd) == m) *m = (struct PfMapRec){0, 0, 0, 0, NULL, 0};
    pthread_mutex_unlock(&gMapLock);
    return 0;
}

/* The queue packet paths' lookup (upstream fastrpc_mem.c's fastrpc_buffer_ref): the buffer mapped under fd, its
 * address as mapped and its mapped length; a packet's REF/DEREF flags move the reference count, which the mmap
 * itself holds once. An fd that was never mapped is AEE_ENOSUCHMAP: dspqueue_write then refuses the packet. */
int fastrpc_buffer_ref(int domain, int fd, int ref, void **va, size_t *size) {
    if (!queueDomain(domain)) return AEE_EBADPARM;
    pthread_mutex_lock(&gMapLock);
    struct PfMapRec *m = fd >= 0 ? mapOf(fd) : NULL;
    int nErr = m ? 0 : AEE_ENOSUCHMAP;
    if (m && !m->refs) nErr = AEE_ERPC;
    if (!nErr) {
        if (va) *va = m->va;
        if (size) *size = (size_t)m->length;
        if (ref == 1) m->refs++;
        else if (ref == -1) {
            if (m->refs == 1) nErr = AEE_EBADPARM;  /* the mmap's own reference: not a packet's to drop */
            else m->refs--;
        } else if (ref != 0) nErr = AEE_ERPC;
    }
    pthread_mutex_unlock(&gMapLock);
    return nErr;
}

/* fastrpc_get_cap (upstream fastrpc_cap.c's): a DSP attribute through the transport's capability query, except
 * the one the driver itself answers: DSPSIGNAL_DRIVER_SUPPORT (259) is the CPU driver's dspsignal support, and
 * this driver has none, so dspqueue takes its FastRPC-signal path (the queue's send and receive threads). */
int fastrpc_get_cap(uint32_t domain, uint32_t attributeID, uint32_t *capability) {
    if (!queueDomain((int)domain) || !capability || attributeID >= 260u) return AEE_EBADPARM;
    *capability = 0;
    if (attributeID == 259u) return 0;              /* DSPSIGNAL_DRIVER_SUPPORT: not this driver */
    PfTransport *t = pf_port_transport();
    if (!t || !t->get_info) return AEE_ECONNREFUSED;
    return t->get_info(t, attributeID, capability);
}

/* The queue library's signal wait: an invoke that may block as long as the queue lives. */
int pf_invoke_wait(remote_handle64 h, uint32_t sc, remote_arg *pra, uint32_t timeout_ms) {
    const uint32_t n = REMOTE_SCALARS_INBUFS(sc) + REMOTE_SCALARS_OUTBUFS(sc);
    if (!pra && n) return AEE_EBADPARM;
    struct PfDspInvokeIn in;
    memset(&in, 0, sizeof in);
    in.handle = (uint32_t)h;
    in.sc = sc;
    static const remote_arg none = {{0}};
    const int rc = stageArgs(sc, pra ? pra : (remote_arg *)&none, &in);
    if (rc) return rc;
    PfTransport *t = pf_port_transport();
    struct PfDspInvokeOut out;
    memset(&out, 0, sizeof out);
    int trc;
    if (t && t->invoke_wait) trc = transportError(t->invoke_wait(t, &in, timeout_ms, &out));
    else trc = transportInvoke(&in, &out);
    if (trc) return trc;                            /* a transport errno (positive) */
    return out.retval;                              /* the DSP's raw status */
}

/* The port's own structures against the kernel user client's (PianoFastrpcUserClient.cpp's static_asserts). */
_Static_assert(offsetof(struct PfDspInvokeIn, args) == 16 && sizeof(struct PfDspArg) == 24 &&
                   sizeof(struct PfDspInvokeIn) == 784 && sizeof(struct PfDspInvokeOpt) == 8 &&
                   sizeof(struct PfDspMemMapIn) == 24 && sizeof(struct PfDspMemMapOut) == 16 &&
                   sizeof(struct PfDspMemUnmapIn) == 24,
               "the user client's structures: the kernel side's sizes");
