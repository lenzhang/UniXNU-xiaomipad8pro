/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * piano-goodix-tee-macos.c
 * macOS IOKit transport implementing piano-goodix-tee.h over
 * PianoFingerprintUserClient (kPianoFpSelTee*).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <qcbor/qcbor_encode.h>
#include "piano-goodix-tee.h"
#include "PianoFingerprintABI.h"

enum object_kind { OBJ_ROOT, OBJ_REMOTE, OBJ_MEMORY };

struct tee_context;

struct tee_object {
    atomic_uint references;
    struct tee_context *context;
    enum object_kind kind;
    uint32_t qtee_id;        /* QTEE object id (remote id, or SHM local id) */
    uint32_t shm_handle;     /* kPianoFpSelTeeAllocShm handle (1..63) */
    void *address;           /* mapped userland VA for OBJ_MEMORY */
    size_t bytes;
    struct tee_object *next;
};

struct callback_entry {
    uint32_t id;             /* >= PIANO_FP_OBJ_USER_BASE */
    struct tee_context *owner;
    Object object;
    struct callback_entry *next;
};

struct tee_context {
    atomic_uint references;
    atomic_int failed;
    io_connect_t conn;
    pthread_mutex_t mutex;
    struct tee_object *memories;
};

/* Process-wide callback registry: storage->root registers GPFS/FILE listeners
 * while client->root executes Goodix TA commands on the same QTEE SMCInvoke
 * session, so callbacks for storage listeners arrive during client invokes.
 */
static pthread_mutex_t g_cb_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_next_cb_id = PIANO_FP_OBJ_USER_BASE;
static struct callback_entry *g_callbacks = NULL;

static int32_t object_invoke(ObjectCxt, ObjectOp, ObjectArg *, ObjectCounts);
static void context_put(struct tee_context *ctx);

static void context_get(struct tee_context *ctx)
{
    atomic_fetch_add(&ctx->references, 1);
}

static void context_destroy(struct tee_context *ctx)
{
    if (ctx->conn != IO_OBJECT_NULL) {
        /* Do NOT call kPianoFpSelTeeClose here: another tee_context in this
         * process (e.g. storage listeners while client closes) may still own
         * live SHM handles in the shared kernel TeeWork; each OBJ_MEMORY
         * explicitly releases its own handle via kPianoFpSelTeeFreeShm.
         */
        IOServiceClose(ctx->conn);
        ctx->conn = IO_OBJECT_NULL;
    }
    pthread_mutex_destroy(&ctx->mutex);
    free(ctx);
}

static void context_put(struct tee_context *ctx)
{
    if (atomic_fetch_sub(&ctx->references, 1) == 1)
        context_destroy(ctx);
}

static void context_shutdown(struct tee_context *ctx)
{
    atomic_store(&ctx->failed, 1);
    struct callback_entry *removed = NULL;
    pthread_mutex_lock(&g_cb_mutex);
    for (struct callback_entry **e = &g_callbacks; *e; ) {
        if ((*e)->owner == ctx) {
            struct callback_entry *cur = *e;
            *e = cur->next;
            cur->next = removed;
            removed = cur;
        } else {
            e = &(*e)->next;
        }
    }
    pthread_mutex_unlock(&g_cb_mutex);
    while (removed) {
        struct callback_entry *next = removed->next;
        Object_release(removed->object);
        free(removed);
        context_put(ctx);
        removed = next;
    }
}

static Object object_new(struct tee_context *ctx, enum object_kind kind, uint32_t qtee_id)
{
    struct tee_object *obj = calloc(1, sizeof(*obj));
    if (!obj)
        return Object_NULL;
    atomic_init(&obj->references, 1);
    obj->context = ctx;
    obj->kind = kind;
    obj->qtee_id = qtee_id;
    context_get(ctx);
    return (Object){object_invoke, obj};
}

static void callback_remove(struct tee_context *ctx, uint32_t id)
{
    (void)ctx;
    struct callback_entry *removed = NULL;
    pthread_mutex_lock(&g_cb_mutex);
    for (struct callback_entry **e = &g_callbacks; *e; e = &(*e)->next) {
        if ((*e)->id == id) {
            removed = *e;
            *e = removed->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_cb_mutex);
    if (removed) {
        struct tee_context *owner = removed->owner;
        Object_release(removed->object);
        free(removed);
        context_put(owner);
    }
}

static Object callback_find(struct tee_context *ctx, uint32_t id)
{
    (void)ctx;
    Object obj = Object_NULL;
    pthread_mutex_lock(&g_cb_mutex);
    for (struct callback_entry *e = g_callbacks; e; e = e->next) {
        if (e->id == id) {
            obj = e->object;
            Object_retain(obj);
            break;
        }
    }
    pthread_mutex_unlock(&g_cb_mutex);
    return obj;
}

static int object_encode(struct tee_context *ctx, Object obj, uint32_t *out_id, uint32_t *exported)
{
    *out_id = 0;
    *exported = 0;
    if (Object_isNull(obj))
        return 0;
    if (obj.invoke == object_invoke) {
        struct tee_object *h = obj.context;
        if (h->context != ctx || h->kind == OBJ_ROOT)
            return -EINVAL;
        *out_id = h->qtee_id;
        return 0;
    }
    struct callback_entry *cb = calloc(1, sizeof(*cb));
    if (!cb)
        return -ENOMEM;
    if (Object_retain(obj)) {
        free(cb);
        return -EINVAL;
    }
    cb->owner = ctx;
    cb->object = obj;
    context_get(ctx);
    pthread_mutex_lock(&g_cb_mutex);
    if (g_next_cb_id >= 0xffffff00u) {
        pthread_mutex_unlock(&g_cb_mutex);
        Object_release(obj);
        free(cb);
        context_put(ctx);
        return -EOVERFLOW;
    }
    cb->id = g_next_cb_id++;
    cb->next = g_callbacks;
    g_callbacks = cb;
    pthread_mutex_unlock(&g_cb_mutex);
    *out_id = cb->id;
    *exported = cb->id;
    return 0;
}

static Object object_decode(struct tee_context *ctx, uint32_t id)
{
    if (!id)
        return Object_NULL;
    if (!(id & PIANO_FP_OBJ_LOCAL_BIT))
        return object_new(ctx, OBJ_REMOTE, id);
    if (id >= PIANO_FP_OBJ_USER_BASE)
        return callback_find(ctx, id);
    /* Kernel-hosted SHM object */
    Object obj = Object_NULL;
    pthread_mutex_lock(&ctx->mutex);
    for (struct tee_object *m = ctx->memories; m; m = m->next) {
        if (m->qtee_id == id) {
            atomic_fetch_add(&m->references, 1);
            obj = (Object){object_invoke, m};
            break;
        }
    }
    pthread_mutex_unlock(&ctx->mutex);
    return obj;
}

static void process_releases(struct tee_context *ctx, const struct PianoFpTeeReply *reply)
{
    uint32_t n = reply->num_releases;
    if (n > PIANO_FP_TEE_MAX_RELEASES)
        n = PIANO_FP_TEE_MAX_RELEASES;
    for (uint32_t i = 0; i < n; ++i)
        callback_remove(ctx, reply->released_ids[i]);
}

static int32_t run_invoke_sync(struct tee_context *ctx, uint32_t target_id, ObjectOp op,
                               ObjectArg *args, ObjectCounts counts)
{
    if (atomic_load(&ctx->failed))
        return Object_ERROR_UNAVAIL;

    const unsigned bi = ObjectCounts_numBI(counts);
    const unsigned bo = ObjectCounts_numBO(counts);
    const unsigned oi = ObjectCounts_numOI(counts);
    const unsigned total = ObjectCounts_total(counts);
    if ((counts & ~65535u) || total > PIANO_FP_TEE_MAX_ARGS || (total && !args))
        return Object_ERROR_INVALID;

    struct PianoFpTeeRequest *req = calloc(1, sizeof(*req));
    struct PianoFpTeeReply *reply = calloc(1, sizeof(*reply));
    struct PianoFpTeeCbReply *cb_reply = calloc(1, sizeof(*cb_reply));
    if (!req || !reply || !cb_reply) {
        free(req); free(reply); free(cb_reply);
        return Object_ERROR_MEM;
    }

    uint32_t exported[PIANO_FP_TEE_MAX_ARGS] = {0};
    req->cxt = target_id;
    req->op = op;
    req->num_args = total;
    uint32_t data_off = 0;
    int32_t rc = Object_OK;

    for (unsigned i = 0; i < total; ++i) {
        if (i < bi) {
            if (args[i].b.size && !args[i].b.ptr) { rc = Object_ERROR_INVALID; goto rollback; }
            if (args[i].b.size > PIANO_FP_TEE_INLINE_BYTES - data_off) { rc = Object_ERROR_MEM; goto rollback; }
            req->args[i].type = kPianoFpArgIB;
            req->args[i].offset = data_off;
            req->args[i].size = (uint32_t)args[i].b.size;
            if (args[i].b.size)
                memcpy(req->data + data_off, args[i].b.ptr, args[i].b.size);
            data_off += (uint32_t)((args[i].b.size + 7u) & ~7u);
        } else if (i < bi + bo) {
            if (args[i].b.size && !args[i].b.ptr) { rc = Object_ERROR_INVALID; goto rollback; }
            req->args[i].type = kPianoFpArgOB;
            req->args[i].size = (uint32_t)args[i].b.size;
        } else if (i < bi + bo + oi) {
            req->args[i].type = kPianoFpArgIO;
            if (object_encode(ctx, args[i].o, &req->args[i].object, &exported[i]) != 0) {
                rc = Object_ERROR_MEM;
                goto rollback;
            }
        } else {
            req->args[i].type = kPianoFpArgOO;
            args[i].o = Object_NULL;
        }
    }
    req->data_bytes = data_off;

    size_t reply_len = sizeof(*reply);
    kern_return_t kr = IOConnectCallStructMethod(ctx->conn, kPianoFpSelTeeInvoke,
                                                 req, sizeof(*req), reply, &reply_len);
    if (kr != KERN_SUCCESS || reply_len < sizeof(*reply)) {
        atomic_store(&ctx->failed, 1);
        rc = Object_ERROR_UNAVAIL;
        goto cleanup;
    }

    while (reply->state == kPianoFpTeeNeedCallback) {
        process_releases(ctx, reply);
        memset(cb_reply, 0, sizeof(*cb_reply));

        Object cb_obj = callback_find(ctx, reply->cb_cxt);
        int32_t cb_rc = Object_isNull(cb_obj) ? Object_ERROR_BADOBJ : Object_OK;

        ObjectArg cb_args[PIANO_FP_TEE_MAX_ARGS];
        memset(cb_args, 0, sizeof(cb_args));
        uint8_t *cb_ob_bufs[PIANO_FP_TEE_MAX_ARGS] = {0};
        uint32_t cb_exported[PIANO_FP_TEE_MAX_ARGS] = {0};
        unsigned c_bi = 0, c_bo = 0, c_oi = 0, c_oo = 0;
        const unsigned cn = reply->num_args <= PIANO_FP_TEE_MAX_ARGS ? reply->num_args : 0;

        if (!cb_rc) {
            for (unsigned i = 0; i < cn; ++i) {
                const struct PianoFpTeeArgDesc *d = &reply->args[i];
                if (d->type == kPianoFpArgIB) {
                    if (d->offset > reply->data_bytes || d->size > reply->data_bytes - d->offset) {
                        cb_rc = Object_ERROR_INVALID;
                        break;
                    }
                    cb_args[i].b.ptr = reply->data + d->offset;
                    cb_args[i].b.size = d->size;
                    ++c_bi;
                } else if (d->type == kPianoFpArgOB) {
                    if (d->size > PIANO_FP_TEE_INLINE_BYTES) {
                        cb_rc = Object_ERROR_MEM;
                        break;
                    }
                    cb_ob_bufs[i] = calloc(1, d->size ? d->size : 1);
                    if (!cb_ob_bufs[i]) { cb_rc = Object_ERROR_MEM; break; }
                    cb_args[i].b.ptr = cb_ob_bufs[i];
                    cb_args[i].b.size = d->size;
                    ++c_bo;
                } else if (d->type == kPianoFpArgIO) {
                    cb_args[i].o = object_decode(ctx, d->object);
                    ++c_oi;
                } else if (d->type == kPianoFpArgOO) {
                    cb_args[i].o = Object_NULL;
                    ++c_oo;
                }
            }
        }

        if (!cb_rc)
            cb_rc = Object_invoke(cb_obj, reply->cb_op, cb_args, ObjectCounts_pack(c_bi, c_bo, c_oi, c_oo));

        cb_reply->cb_result = cb_rc;
        cb_reply->num_args = cn;
        uint32_t out_off = 0;
        if (!cb_rc) {
            for (unsigned i = 0; i < cn; ++i) {
                const struct PianoFpTeeArgDesc *d = &reply->args[i];
                cb_reply->args[i].type = d->type;
                if (d->type == kPianoFpArgOB) {
                    if (cb_args[i].b.size > d->size || cb_args[i].b.size > PIANO_FP_TEE_INLINE_BYTES - out_off) {
                        cb_reply->cb_result = Object_ERROR_INVALID;
                        break;
                    }
                    cb_reply->args[i].offset = out_off;
                    cb_reply->args[i].size = (uint32_t)cb_args[i].b.size;
                    if (cb_args[i].b.size)
                        memcpy(cb_reply->data + out_off, cb_args[i].b.ptr, cb_args[i].b.size);
                    out_off += (uint32_t)((cb_args[i].b.size + 7u) & ~7u);
                } else if (d->type == kPianoFpArgOO) {
                    if (object_encode(ctx, cb_args[i].o, &cb_reply->args[i].object, &cb_exported[i]) != 0) {
                        cb_reply->cb_result = Object_ERROR_MEM;
                        break;
                    }
                }
            }
            cb_reply->data_bytes = out_off;
        }

        for (unsigned i = 0; i < cn; ++i) {
            if (cb_exported[i] && cb_reply->cb_result)
                callback_remove(ctx, cb_exported[i]);
            if (reply->args[i].type == kPianoFpArgIO || reply->args[i].type == kPianoFpArgOO)
                Object_RELEASE_IF(cb_args[i].o);
            if (cb_ob_bufs[i]) {
                explicit_bzero(cb_ob_bufs[i], reply->args[i].size);
                free(cb_ob_bufs[i]);
            }
        }
        Object_RELEASE_IF(cb_obj);

        reply_len = sizeof(*reply);
        kr = IOConnectCallStructMethod(ctx->conn, kPianoFpSelTeeCallbackReply,
                                       cb_reply, sizeof(*cb_reply), reply, &reply_len);
        if (kr != KERN_SUCCESS || reply_len < sizeof(*reply)) {
            atomic_store(&ctx->failed, 1);
            rc = Object_ERROR_UNAVAIL;
            goto cleanup;
        }
    }

    process_releases(ctx, reply);
    if (reply->state != kPianoFpTeeDone) {
        atomic_store(&ctx->failed, 1);
        rc = Object_ERROR_UNAVAIL;
        goto cleanup;
    }

    rc = reply->qtee_result;
    if (rc == Object_OK) {
        for (unsigned i = bi; i < bi + bo; ++i) {
            const struct PianoFpTeeArgDesc *d = &reply->args[i];
            if (d->size > args[i].b.size || d->offset > reply->data_bytes ||
                d->size > reply->data_bytes - d->offset) {
                rc = Object_ERROR_INVALID;
                break;
            }
            if (d->size)
                memcpy(args[i].b.ptr, reply->data + d->offset, d->size);
            args[i].b.size = d->size;
        }
        for (unsigned i = bi + bo + oi; i < total; ++i) {
            args[i].o = object_decode(ctx, reply->args[i].object);
            if (reply->args[i].object && Object_isNull(args[i].o)) {
                rc = Object_ERROR_MEM;
                break;
            }
        }
    }
    goto cleanup;

rollback:
    for (unsigned i = 0; i < total; ++i)
        if (exported[i])
            callback_remove(ctx, exported[i]);
cleanup:
    explicit_bzero(req, sizeof(*req));
    explicit_bzero(reply, sizeof(*reply));
    explicit_bzero(cb_reply, sizeof(*cb_reply));
    free(req);
    free(reply);
    free(cb_reply);
    return rc;
}

static int32_t object_invoke(ObjectCxt data, ObjectOp op, ObjectArg *args, ObjectCounts counts)
{
    struct tee_object *obj = data;
    struct tee_context *ctx = obj->context;

    if (op == Object_OP_retain) {
        atomic_fetch_add(&obj->references, 1);
        return Object_OK;
    }
    if (op != Object_OP_release) {
        if (obj->kind == OBJ_MEMORY)
            return Object_ERROR_INVALID;
        return run_invoke_sync(ctx, obj->qtee_id, op, args, counts);
    }

    pthread_mutex_lock(&ctx->mutex);
    if (atomic_fetch_sub(&obj->references, 1) != 1) {
        pthread_mutex_unlock(&ctx->mutex);
        return Object_OK;
    }
    if (obj->kind == OBJ_MEMORY) {
        for (struct tee_object **e = &ctx->memories; *e; e = &(*e)->next) {
            if (*e == obj) {
                *e = obj->next;
                break;
            }
        }
    }
    pthread_mutex_unlock(&ctx->mutex);

    if (obj->kind == OBJ_ROOT) {
        context_shutdown(ctx);
    } else if (obj->kind == OBJ_REMOTE) {
        if (!atomic_load(&ctx->failed))
            (void)run_invoke_sync(ctx, obj->qtee_id, Object_OP_release, NULL, 0);
    } else if (obj->kind == OBJ_MEMORY) {
        if (obj->address)
            IOConnectUnmapMemory64(ctx->conn, obj->shm_handle, mach_task_self(),
                                   (mach_vm_address_t)(uintptr_t)obj->address);
        uint64_t h = obj->shm_handle;
        IOConnectCallScalarMethod(ctx->conn, kPianoFpSelTeeFreeShm, &h, 1, NULL, NULL);
    }
    free(obj);
    context_put(ctx);
    return Object_OK;
}

int goodix_tee_open(Object *output)
{
    *output = Object_NULL;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(PIANO_FP_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL)
        return -ENODEV;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS)
        return -EACCES;

    uint64_t out_scalars[2] = {0, 0};
    uint32_t out_cnt = 2;
    kr = IOConnectCallScalarMethod(conn, kPianoFpSelTeeOpen, NULL, 0, out_scalars, &out_cnt);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(conn);
        return -EIO;
    }

    struct tee_context *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        IOServiceClose(conn);
        return -ENOMEM;
    }
    ctx->conn = conn;
    atomic_init(&ctx->references, 0);
    atomic_init(&ctx->failed, 0);
    pthread_mutex_init(&ctx->mutex, NULL);

    /* QTEE root object has fixed ID 1 (QTEE_OBJ_ROOT) */
    Object root = object_new(ctx, OBJ_ROOT, 1u);
    if (Object_isNull(root)) {
        context_destroy(ctx);
        return -ENOMEM;
    }
    *output = root;
    return 0;
}

/* CBOR credentials callback object (identical to piano-goodix-tee.c) */
struct credentials {
    atomic_uint references;
    uint8_t encoded[64];
    size_t bytes;
};

static int32_t credentials_invoke(ObjectCxt data, ObjectOp op, ObjectArg *args, ObjectCounts counts)
{
    struct credentials *cred = data;
    if (op == Object_OP_retain) {
        atomic_fetch_add(&cred->references, 1);
        return Object_OK;
    }
    if (op == Object_OP_release) {
        if (atomic_fetch_sub(&cred->references, 1) == 1) {
            explicit_bzero(cred, sizeof(*cred));
            free(cred);
        }
        return Object_OK;
    }
    if (op == 0 && counts == ObjectCounts_pack(0, 1, 0, 0) && args[0].b.size >= sizeof(size_t)) {
        memcpy(args[0].b.ptr, &cred->bytes, sizeof(size_t));
        args[0].b.size = sizeof(size_t);
        return Object_OK;
    }
    if (op == 1 && counts == ObjectCounts_pack(1, 1, 0, 0) && args[0].b.size == sizeof(uint64_t)) {
        uint64_t offset = 0;
        memcpy(&offset, args[0].b.ptr, sizeof(offset));
        if (offset > cred->bytes)
            return Object_ERROR_INVALID;
        size_t bytes = cred->bytes - (size_t)offset;
        if (bytes > args[1].b.size)
            bytes = args[1].b.size;
        memcpy(args[1].b.ptr, cred->encoded + offset, bytes);
        args[1].b.size = bytes;
        return Object_OK;
    }
    return Object_ERROR_INVALID;
}

int goodix_tee_client(Object root, Object *environment)
{
    *environment = Object_NULL;
    if (root.invoke != object_invoke || ((struct tee_object *)root.context)->kind != OBJ_ROOT)
        return -EINVAL;

    struct credentials *cred = calloc(1, sizeof(*cred));
    if (!cred)
        return -ENOMEM;
    atomic_init(&cred->references, 1);
    Object cb = {credentials_invoke, cred};

    struct timeval tv;
    if (gettimeofday(&tv, NULL)) {
        Object_release(cb);
        return -EIO;
    }
    QCBOREncodeContext enc;
    UsefulBufC encoded;
    QCBOREncode_Init(&enc, (UsefulBuf){cred->encoded, sizeof(cred->encoded)});
    QCBOREncode_OpenMap(&enc);
    QCBOREncode_AddUInt64ToMapN(&enc, 1, getuid());
    QCBOREncode_AddInt64ToMapN(&enc, 6, (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000);
    QCBOREncode_CloseMap(&enc);
    if (QCBOREncode_Finish(&enc, &encoded) != QCBOR_SUCCESS) {
        Object_release(cb);
        return -EIO;
    }
    cred->bytes = encoded.len;

    ObjectArg args[2] = {{.o = cb}, {.o = Object_NULL}};
    int32_t res = Object_invoke(root, 2, args, ObjectCounts_pack(0, 0, 1, 1));
    if (!res && !Object_isNull(args[1].o)) {
        *environment = args[1].o;
    } else {
        /* Fallback: privileged client env (root op 5 with NULL credential, as PianoDevauth uses) */
        ObjectArg priv[2] = {{.o = Object_NULL}, {.o = Object_NULL}};
        res = Object_invoke(root, 5, priv, ObjectCounts_pack(0, 0, 1, 1));
        if (!res && !Object_isNull(priv[1].o))
            *environment = priv[1].o;
    }
    Object_release(cb);
    return Object_isNull(*environment) ? -EIO : 0;
}

static int tee_memory(Object root, size_t bytes, uint64_t flags, Object *output)
{
    *output = Object_NULL;
    if (root.invoke != object_invoke || !bytes)
        return -EINVAL;
    struct tee_object *owner = root.context;
    struct tee_context *ctx = owner->context;
    if (owner->kind != OBJ_ROOT || atomic_load(&ctx->failed))
        return -ENODEV;

    uint64_t in[2] = {(uint64_t)bytes, flags};
    uint64_t out[3] = {0, 0, 0};
    uint32_t out_cnt = 3;
    kern_return_t kr = IOConnectCallScalarMethod(ctx->conn, kPianoFpSelTeeAllocShm,
                                                 in, 2, out, &out_cnt);
    if (kr != KERN_SUCCESS || out_cnt < 3)
        return -ENOMEM;

    const uint32_t handle = (uint32_t)out[0];
    const uint32_t qtee_id = (uint32_t)out[1];
    const size_t actual = (size_t)out[2];

    mach_vm_address_t addr = 0;
    mach_vm_size_t map_size = 0;
    kr = IOConnectMapMemory64(ctx->conn, handle, mach_task_self(), &addr, &map_size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || !addr || map_size < actual) {
        uint64_t h = handle;
        IOConnectCallScalarMethod(ctx->conn, kPianoFpSelTeeFreeShm, &h, 1, NULL, NULL);
        return -ENOMEM;
    }

    Object obj = object_new(ctx, OBJ_MEMORY, qtee_id);
    if (Object_isNull(obj)) {
        IOConnectUnmapMemory64(ctx->conn, handle, mach_task_self(), addr);
        uint64_t h = handle;
        IOConnectCallScalarMethod(ctx->conn, kPianoFpSelTeeFreeShm, &h, 1, NULL, NULL);
        return -ENOMEM;
    }
    struct tee_object *mem = obj.context;
    mem->shm_handle = handle;
    mem->address = (void *)(uintptr_t)addr;
    mem->bytes = (size_t)map_size;

    pthread_mutex_lock(&ctx->mutex);
    mem->next = ctx->memories;
    ctx->memories = mem;
    pthread_mutex_unlock(&ctx->mutex);

    *output = obj;
    return 0;
}

/* A command buffer: this process sees a copy, which the driver moves in and out with each command, so that what the trusted application
 * says cannot be changed here before the kernel reads it. */
int goodix_tee_memory(Object root, size_t bytes, Object *output)
{
    return tee_memory(root, bytes, 0, output);
}

/* The application's image, and the buffers QTEE's listeners use in the middle of a command. */
int goodix_tee_memory_direct(Object root, size_t bytes, Object *output)
{
    return tee_memory(root, bytes, kPianoFpShmDirect, output);
}

int goodix_tee_memory_info(Object object, void **address, size_t *bytes)
{
    if (object.invoke != object_invoke)
        return -EINVAL;
    struct tee_object *mem = object.context;
    if (mem->kind != OBJ_MEMORY)
        return -EINVAL;
    *address = mem->address;
    *bytes = mem->bytes;
    return 0;
}
