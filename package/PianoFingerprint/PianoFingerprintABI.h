/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * PianoFingerprintABI.h
 * Shared IOUserClient ABI between PianoFingerprint.kext (arm64e XNU) and
 * macOS userland (piano-biometrickitd, and the developer tools piano-fingerprint-ctl and piano-fp-probe).
 *
 * All structures are fixed-width, naturally aligned, and sized to fit within
 * IOKit's 4096-byte inline externalMethod structure buffer (large payloads such
 * as gfpia.elf, Goodix sensor shared memory, and 24 KiB RPMB buffers travel
 * through physically contiguous SHM objects mapped via IOConnectMapMemory64).
 */
#ifndef PIANO_FINGERPRINT_ABI_H
#define PIANO_FINGERPRINT_ABI_H

#include <stdint.h>

#define PIANO_FP_SERVICE_NAME     "PianoFingerprint"
#define PIANO_FP_ABI_VERSION      2u

/* IOKit externalMethod selectors */
enum PianoFpSelector {
    /* Sensor power (L9B), reset (GPIO 73), IRQ (GPIO 85) */
    kPianoFpSelSensorOpen       = 0,  /* out[0] = irq_count */
    kPianoFpSelSensorClose      = 1,  /* power off L9B, assert reset, mask IRQ */
    kPianoFpSelSensorWaitIrq    = 2,  /* in[0] = timeout_ms -> out[0] = fired (0/1), out[1] = irq_count */
    kPianoFpSelSensorAckIrq     = 3,  /* unmask GPIO 85 rising-edge IRQ */
    kPianoFpSelSensorStatus     = 4,  /* structOut = PianoFpStatus */

    /* QTEE (SMCInvoke) session, physically contiguous SHM, and invoke/callback loop */
    kPianoFpSelTeeOpen          = 10, /* out[0] = bridges (1/0), out[1] = waitq_count */
    kPianoFpSelTeeClose         = 11, /* close session & release client SHM handles */
    kPianoFpSelTeeAllocShm      = 12, /* in[0] = bytes, [in[1] = enum PianoFpShmFlags] -> out[0] = shm_handle (mmap type), out[1] = qtee_obj_id, out[2] = actual_bytes */
    kPianoFpSelTeeFreeShm       = 13, /* in[0] = shm_handle */
    kPianoFpSelTeeInvoke        = 14, /* structIn = PianoFpTeeRequest, structOut = PianoFpTeeReply */
    kPianoFpSelTeeCallbackReply = 15, /* structIn = PianoFpTeeCbReply, structOut = PianoFpTeeReply */
    kPianoFpSelTeeReserve       = 16, /* in[0] = 1: hold the 15 MiB of contiguous memory ready; 0: only while used */

    /* UFS RPMB (WLUN 0xC4, region 0) scoped transport */
    kPianoFpSelRpmbInfo         = 20, /* out[0] = sectors512, out[1] = max_frames */
    /* 21..23 were the draft's RPMB transfers: nothing in userland needs them */

    /* AppleCredentialManager (acm_fastsim=1) Route 2 Touch ID bridge */
    kPianoFpSelAcmSetBiometry   = 30, /* in[0] = builtinType (1=TouchID), in[1] = availMask (1=TouchID) */
    /* structIn = PianoFpAcmMatchReq. Needs a match the sensor's trusted application told this process's calls less than 10 s ago; each
     * match is good for one request. */
    kPianoFpSelAcmInjectMatch   = 31,
    kPianoFpSelFingerState      = 32, /* in[0] = uid -> out[0] = wrong fingers in a row | PIANO_FP_FINGER_* */
};

#define PIANO_FP_FINGER_MISSES          0xffu
#define PIANO_FP_FINGER_NEEDS_PASSWORD  0x100u  /* this account's password has not been used since the start */
#define PIANO_FP_FINGER_LOCKED_OUT      0x200u  /* five wrong fingers */

/* A command buffer's mapping is a copy the driver moves in and out with each call. A listener's buffer, which QTEE also reads and
 * writes in the middle of a call, and the application's image are shared directly, and never count as the application's answer. */
enum PianoFpShmFlags {
    kPianoFpShmDirect = 1,
};

/* Local QTEE object ID partitioning (all have QTEE_OBJ_LOCAL = 0x80000000 set) */
#define PIANO_FP_OBJ_LOCAL_BIT    0x80000000u
#define PIANO_FP_OBJ_PRIMORDIAL   0x80000000u  /* kernel-handled: MapRegion, Yield, Sleep */
#define PIANO_FP_OBJ_SHM_BASE     0x80000100u  /* kernel-handled SHM objects: 0x80000101..0x8000013F */
#define PIANO_FP_OBJ_SHM_MAX      63u
#define PIANO_FP_OBJ_MAP_BASE     0x80000200u  /* kernel-handled MapRegion mapping IDs: 0x80000200..0x80000FFF */
#define PIANO_FP_OBJ_MAP_END      0x80001000u
#define PIANO_FP_OBJ_USER_BASE    0x80001000u  /* userland callback objects (credentials, IListenerCBO, etc.) */

/* Fixed limits for inline QTEE invoke / callback arguments */
#define PIANO_FP_TEE_MAX_ARGS     16u
#define PIANO_FP_TEE_INLINE_BYTES 3072u
#define PIANO_FP_TEE_MAX_RELEASES 16u

/* QTEE argument types (matches QcomTeeMsg.h enum qtee_arg_type) */
enum PianoFpArgType {
    kPianoFpArgIB = 0,
    kPianoFpArgOB = 1,
    kPianoFpArgIO = 2,
    kPianoFpArgOO = 3,
};

/* Reply state from kPianoFpSelTeeInvoke / kPianoFpSelTeeCallbackReply */
enum PianoFpTeeState {
    kPianoFpTeeDone         = 0,  /* Invoke finished; qtee_result & OB/OO args are valid */
    kPianoFpTeeNeedCallback = 1,  /* Paused on userland callback; call kPianoFpSelTeeCallbackReply */
    kPianoFpTeeError        = 2,  /* Transport / SCM error; scm_error is negative errno */
};

struct PianoFpStatus {
    uint32_t abi_version;
    uint32_t l9b_rpmh_addr;       /* cmd-db address of ldob9 (0 if not found) */
    uint32_t sensor_powered;      /* 1 if L9B voted on & GPIO 73 released */
    uint32_t gpio73_level;        /* current TLMM GPIO 73 input/output level */
    uint32_t gpio85_level;        /* current TLMM GPIO 85 input level */
    uint32_t irq_count;           /* total GPIO 85 rising edges observed */
    uint32_t irq_masked;          /* 1 if GPIO 85 IRQ is currently masked */
    uint32_t tee_ready;           /* 1 if SMCInvoke session buffers & bridges are up */
    int32_t  tee_bridges;         /* 1=on, 0=not used, -1=failed, -2=not tried */
    uint32_t tee_waitq_count;     /* QTEE wait queues reported by WAITQ_GET_INFO */
    uint32_t tee_invokes;         /* total QTEE invocations */
    uint32_t tee_callbacks;       /* total QTEE callbacks handled */
    uint32_t rpmb_sectors512;     /* UFS RPMB size in 512-byte sectors (0 if unavailable) */
    uint32_t rpmb_max_frames;     /* UFS RPMB max frames per SECURITY PROTOCOL command */
    uint32_t rpmb_reads;          /* RPMB read calls served */
    uint32_t rpmb_writes_refused; /* RPMB writes a trusted application asked for and did not get */
    uint32_t tee_objects;         /* QTEE objects clients hold */
    uint32_t shm_buffers;         /* shared buffers in use, with shm_waiting */
    uint32_t shm_waiting;         /* of those, without a client: QTEE still holds them */
};

struct PianoFpTeeArgDesc {
    uint8_t  type;                /* enum PianoFpArgType */
    uint8_t  reserved[3];
    uint32_t offset;              /* offset in inline data[] for IB/OB */
    uint32_t size;                /* IB: input len; OB: capacity in / written len out */
    uint32_t object;              /* IO/OO: QTEE object ID */
};

/* Sent to kPianoFpSelTeeInvoke */
struct PianoFpTeeRequest {
    uint32_t cxt;                 /* target QTEE object ID (e.g. QTEE_OBJ_ROOT = 1) */
    uint32_t op;                  /* QTEE method ID */
    uint32_t num_args;            /* 0..PIANO_FP_TEE_MAX_ARGS */
    uint32_t data_bytes;          /* used bytes in data[] */
    struct PianoFpTeeArgDesc args[PIANO_FP_TEE_MAX_ARGS];
    uint8_t  data[PIANO_FP_TEE_INLINE_BYTES];
};

/* Sent to kPianoFpSelTeeCallbackReply */
struct PianoFpTeeCbReply {
    int32_t  cb_result;           /* 0=Object_OK, positive=TA error, negative=-errno */
    uint32_t num_args;            /* matches pending callback arg count */
    uint32_t data_bytes;          /* used bytes in data[] for OB outputs */
    uint32_t reserved;
    struct PianoFpTeeArgDesc args[PIANO_FP_TEE_MAX_ARGS];
    uint8_t  data[PIANO_FP_TEE_INLINE_BYTES];
};

/* Returned by both kPianoFpSelTeeInvoke and kPianoFpSelTeeCallbackReply */
struct PianoFpTeeReply {
    uint32_t state;               /* enum PianoFpTeeState */
    int32_t  qtee_result;         /* valid when state == kPianoFpTeeDone */
    int32_t  scm_error;           /* negative errno when state == kPianoFpTeeError */
    uint32_t cb_cxt;              /* valid when state == kPianoFpTeeNeedCallback */
    uint32_t cb_op;               /* valid when state == kPianoFpTeeNeedCallback */
    uint32_t num_args;            /* invoke OB/OO results OR callback args */
    uint32_t data_bytes;          /* used bytes in data[] */
    uint32_t num_releases;        /* number of async/sync released userland local IDs */
    uint32_t released_ids[PIANO_FP_TEE_MAX_RELEASES];
    struct PianoFpTeeArgDesc args[PIANO_FP_TEE_MAX_ARGS];
    uint8_t  data[PIANO_FP_TEE_INLINE_BYTES];
};

struct PianoFpAcmMatchReq {
    uint8_t  acm_handle[16];      /* 16-byte ACMHandle from BKMatchOptionCredentialSet */
    uint8_t  keybag_uuid[16];     /* user/device keybag UUID */
    uint8_t  catacomb_uuid[16];   /* identities database UUID */
    uint8_t  db_hash[32];         /* identities database SHA-256 */
    uint8_t  template_uuid[16];   /* matched template UUID */
    uint8_t  identity_uuid[16];   /* matched identity UUID */
    uint32_t uid;                 /* the account whose finger matched */
    uint32_t unlock;              /* 1: its screen unlocks too */
};

#ifdef __cplusplus
static_assert(sizeof(struct PianoFpTeeRequest) <= 4096, "PianoFpTeeRequest must fit inline IOKit struct");
static_assert(sizeof(struct PianoFpTeeCbReply) <= 4096, "PianoFpTeeCbReply must fit inline IOKit struct");
static_assert(sizeof(struct PianoFpTeeReply) <= 4096, "PianoFpTeeReply must fit inline IOKit struct");
static_assert(sizeof(struct PianoFpAcmMatchReq) <= 4096, "PianoFpAcmMatchReq must fit inline IOKit struct");
#else
_Static_assert(sizeof(struct PianoFpTeeRequest) <= 4096, "PianoFpTeeRequest must fit inline IOKit struct");
_Static_assert(sizeof(struct PianoFpTeeCbReply) <= 4096, "PianoFpTeeCbReply must fit inline IOKit struct");
_Static_assert(sizeof(struct PianoFpTeeReply) <= 4096, "PianoFpTeeReply must fit inline IOKit struct");
_Static_assert(sizeof(struct PianoFpAcmMatchReq) <= 4096, "PianoFpAcmMatchReq must fit inline IOKit struct");
#endif

#endif /* PIANO_FINGERPRINT_ABI_H */
