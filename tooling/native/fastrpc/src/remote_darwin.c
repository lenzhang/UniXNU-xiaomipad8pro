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
#include <string.h>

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
#define PF_DLERROR_BYTES 64u

/* The one invoke through the transport: builds the message, runs it, answers 0 with *retval set (the
 * DSP's retval, errnos negated when the transport failed) — the pf_uc_invoke_result contract's user side. */
static int transportInvoke(struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    PfTransport *t = pf_port_transport();
    if (!t || !t->invoke) return PF_AEE_ECONNREFUSED;
    memset(out, 0, sizeof *out);
    const int rc = t->invoke(t, in, out);
    if (rc) {
        out->retval = -rc;
        return rc;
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
    return out.retval;                    /* 0, or the DSP's retval (negative AEE / 0x8000xxxx) */
}

int remote_handle_invoke(remote_handle h, uint32_t dwScalars, remote_arg *pra) {
    return invokeCommon(h, dwScalars, pra);
}

int remote_handle64_invoke(remote_handle64 h, uint32_t dwScalars, remote_arg *pra) {
    return invokeCommon((remote_handle)h, dwScalars, pra);
}

/* The dynamic open (upstream's remotectl_open): primIn {namelen (NUL-inclusive), dlerrorLen}, the name,
 * primROut {handle, nErr}, the dlerror text. sc = REMOTE_SCALARS_MAKEX(0, 0, 2, 2, 0, 0). */
int remote_handle_open(const char *name, remote_handle *ph) {
    if (!name || !ph) return AEE_EBADPARM;
    if (name[0] && strchr(ITRANSPORT_PREFIX, name[0])) return AEE_EUNSUPPORTED;   /* the PD-lifecycle names */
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
    int rc = transportInvoke(&in, &out);
    if (rc) return rc;
    if (out.retval) return out.retval;          /* the remotectl invoke itself failed on the DSP */
    if (primROut[1]) return (int)primROut[1];   /* the DSP's load error (dlerror's code) */
    *ph = primROut[0];
    return 0;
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
int remote_handle_close(remote_handle h) {
    if (h == INVALID_HANDLE) return PF_AEE_EINVHANDLE;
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
    return (int)primROut[0];              /* the DSP's close error, or 0 */
}

int remote_handle64_close(remote_handle64 h) {return remote_handle_close((remote_handle)h);}

int remote_handle_control(uint32_t req, void *data, uint32_t datalen) {
    (void)req; (void)data; (void)datalen;
    return AEE_EUNSUPPORTED;
}
int remote_handle64_control(remote_handle64 h, uint32_t req, void *data, uint32_t datalen) {
    (void)h; (void)req; (void)data; (void)datalen;
    return AEE_EUNSUPPORTED;
}
int remote_session_control(uint32_t req, void *data, uint32_t datalen) {
    (void)req; (void)data; (void)datalen;
    return AEE_EUNSUPPORTED;
}

void remote_register_buf(void *buf, int size, int fd) {(void)buf; (void)size; (void)fd;}
void remote_register_buf_attr(void *buf, int size, int fd, int attr) {(void)buf; (void)size; (void)fd; (void)attr;}

/* The SDK's fastrpc_mmap pair (upstream maps a dma-buf fd into the DSP's remote heap; ggml-hexagon resolves
 * them and requires both). On this port a DMA buffer is DSP-reachable from the moment rpcmem maps it —
 * every invoke arg carries the buffer's DSP address — so the pair are 0-answering no-ops. The fd is the
 * user client's buffer handle (rpcmem_to_fd's value); the kernel's MMAP/MUNMAP selectors stay for the
 * remote-heap flow (S3's INIT_MMAP path). */
int fastrpc_mmap(int domain, int fd, void *addr, int offset, size_t length, enum fastrpc_map_flags flags) {
    (void)domain; (void)fd; (void)addr; (void)offset; (void)length; (void)flags;
    return 0;
}
int fastrpc_munmap(int domain, int fd, void *addr, size_t length) {
    (void)domain; (void)fd; (void)addr; (void)length;
    return 0;
}
