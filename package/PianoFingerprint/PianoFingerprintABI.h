/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * PianoFingerprintABI.h
 * Shared IOUserClient ABI between PianoFingerprint.kext (arm64e XNU) and
 * macOS userland (piano-fingerprint-ctl / piano-goodixd).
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
#define PIANO_FP_ABI_VERSION      1u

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
    kPianoFpSelTeeAllocShm      = 12, /* in[0] = bytes -> out[0] = shm_handle (mmap type), out[1] = qtee_obj_id, out[2] = actual_bytes */
    kPianoFpSelTeeFreeShm       = 13, /* in[0] = shm_handle */
    kPianoFpSelTeeInvoke        = 14, /* structIn = PianoFpTeeRequest, structOut = PianoFpTeeReply */
    kPianoFpSelTeeCallbackReply = 15, /* structIn = PianoFpTeeCbReply, structOut = PianoFpTeeReply */

    /* UFS RPMB (WLUN 0xC4, region 0) scoped transport */
    kPianoFpSelRpmbInfo         = 20, /* out[0] = sectors512, out[1] = max_frames, [out[2] = hosted_by_keyboard] */
    kPianoFpSelRpmbRead         = 21, /* in[0] = frames (1..39), structIn = 512B req, structOut = frames*512B */
    kPianoFpSelRpmbWrite        = 22, /* in[0] = frames (1..39), structIn = frames*512B req, structOut = 512B rsp */
    kPianoFpSelRpmbSetWriteAllow = 23, /* in[0] = 0/1: enable scoped AUTH_WRITE during Gatekeeper call */

    /* AppleCredentialManager (acm_fastsim=1) Route 2 Touch ID bridge */
    kPianoFpSelAcmSetBiometry   = 30, /* in[0] = builtinType (1=TouchID), in[1] = availMask (1=TouchID) */
    kPianoFpSelAcmInjectMatch   = 31, /* structIn = PianoFpAcmMatchReq -> injects kACMCredentialTypeBiometryMatched */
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
    uint32_t rpmb_writes;         /* RPMB authenticated write calls served */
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
    uint32_t flags;               /* bit 2 (0x4) = Touch ID */
    uint32_t scope;               /* 1 = context, 2 = global */
    uint32_t unlock_token_len;    /* 0..32 */
    uint32_t unlock_uid;          /* non-zero when BKOptionMatchForUnlock=1: unlock AppleKeyStore keybag */
    uint8_t  unlock_token[32];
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
