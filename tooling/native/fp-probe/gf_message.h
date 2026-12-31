/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * The messages between the vendor's HAL (libgf_ca.so, libgf_hal.so of odm) and the trusted app gfpia, build OS3.0.303.0
 * (GFPIA_SHA256: as stage-firmware's squash_mdt joins it). Offsets were read out of both and run through the stock handler in an
 * emulator (tests/run_gfpia.py). Only what the first experiments need: load, sensor test, one finger image, close.
 *
 * A request of 128 bytes names a buffer by a 32-bit address; the buffer holds the command's structure: 0x6c bytes of header, then the
 * command's own fields, and the app answers in place. The 64-byte response has the app's result.
 */
#ifndef GF_MESSAGE_H
#define GF_MESSAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GFPIA_SHA256 "fd070682591bfb8793c0b3b60099d09abba217534e2545288599b6b090a40e5a"
#define GF_HAL_SHA256 "7e0cef0212b8c0c0369c6d8b5c51b191bed93fe54d4ac335270086632a9061bc"   /* odm lib64/libgf_hal.so, has the models */

struct gf_request {
    uint32_t buffer;       /* QTEE puts the address of the memory object here (embedded offset 0) */
    uint32_t zero1;
    uint32_t token;        /* counts up */
    uint32_t target;
    uint64_t time_ms;
    uint32_t log;
    uint32_t zero2;
    uint32_t command;
    uint32_t length;
    uint8_t zero3[0x58];
};
struct gf_response {
    int32_t result;
    uint32_t transport;
    uint8_t zero[0x38];
};
_Static_assert(sizeof(struct gf_request) == 0x80 && offsetof(struct gf_request, command) == 0x20, "request");
_Static_assert(sizeof(struct gf_response) == 0x40, "response");

enum gf_target { GF_NORMAL = 1, GF_TEST = 3 };
enum gf_command {
    GF_DETECT = 0x3e8, GF_INIT = 0x3e9, GF_CLOSE = 0x3ea, GF_INIT_FINISHED = 0x3ed, GF_CANCEL = 0x3f1, GF_IRQ = 0x3f8,
    GF_UPDATE_CONFIG = 0x455, GF_MODEL = 0x459,
    GF_TEST_PERFORMANCE = 0x406, GF_TEST_SENSOR = 0x421, GF_TEST_CANCEL = 0x42a
};

#define GF_HEADER 0x6c
#define GF_DETECT_LENGTH 0x280
#define GF_INIT_LENGTH 0x168
#define GF_MODEL_LENGTH 0x7d014
#define GF_INIT_FINISHED_LENGTH 0x74
#define GF_UPDATE_CONFIG_LENGTH 0xc0
#define GF_TEST_SENSOR_LENGTH 0x70
#define GF_CANCEL_LENGTH 0x70
#define GF_IRQ_LENGTH 0xd134
#define GF_LARGEST GF_MODEL_LENGTH
#define GF_ROOM(length) (((((length) + 0xf) & ~(size_t)0xf) + 0x5f) & ~(size_t)0x3f)   /* as libgf_ca allocates it */

static inline uint32_t gf_get(const uint8_t *m, size_t at)
{
    uint32_t v;
    memcpy(&v, m + at, 4);
    return v;
}

static inline void gf_put(uint8_t *m, size_t at, uint32_t v)
{
    memcpy(m + at, &v, 4);
}

/* Just before it is sent: the sequence number in the header, and the request that names the buffer. */
static inline struct gf_request gf_frame(uint8_t *m, uint32_t target, uint32_t command, uint32_t length, uint32_t count, uint64_t ms)
{
    struct gf_request r;
    memset(&r, 0, sizeof r);
    gf_put(m, 0x44, count);
    r.token = count;
    r.target = target;
    r.time_ms = ms;
    r.command = command;
    r.length = length;
    return r;
}

/* DETECT: the app reads the chip id itself and answers with the configuration of that chip. The HAL tries 4, 3, 2, 1. */
static inline void gf_detect(uint8_t *m, unsigned tries_left)
{
    memset(m, 0, GF_DETECT_LENGTH);
    m[0x278] = (uint8_t)tries_left;
}

struct gf_config {
    uint32_t chip, series;
    bool token_checked;    /* enrolment and authentication want a hw_auth_token (gf_ta_enroll) */
    bool palm, asp;        /* models it wants from the HAL */
    uint8_t asp_kind;      /* 0: the model in __asp_CAP_S_2_bin */
    uint8_t update;        /* goes back in UPDATE_CONFIG */
};
#define GF_CHIP_3656ZS1 0x31

static inline struct gf_config gf_config(const uint8_t *m)
{
    const uint8_t *c = m + 0x70;
    return (struct gf_config){.chip = gf_get(c, 0), .series = gf_get(c, 4), .token_checked = c[0x60] != 0, .palm = c[0x17c] != 0,
                              .asp = c[0x19d] != 0, .asp_kind = c[0x1a2], .update = c[0x19c]};
}

static inline void gf_init(uint8_t *m, bool irq_level)
{
    memset(m, 0, GF_INIT_LENGTH);
    m[GF_HEADER] = irq_level;   /* what mi_fp's fw_info ioctl returns: the interrupt line before reset */
}
#define GF_INIT_VERSION_AT 0x165   /* the HAL wants 2 here; +0x98 has the chip's OTP with its UID: never print this answer */
#define GF_VERSION 2

/* The two models the HAL hands over, 0x124ff4 bytes each in three messages. */
#define GF_MODEL_ROOM 0x124ff4u
#define GF_MODEL_PIECE 0x7cf9cu
#define GF_MODEL_PARTS 3
#define GF_ASP_SIZE 0x4b540u
#define GF_PALM_SIZE 0x48c88u
enum gf_model { GF_ASP, GF_PALM };

static inline void gf_model_part(uint8_t *m, enum gf_model kind, const uint8_t *data, unsigned part)
{
    const size_t size = kind == GF_ASP ? GF_ASP_SIZE : GF_PALM_SIZE;
    const size_t from = part * (size_t)GF_MODEL_PIECE;
    const size_t to = from + GF_MODEL_PIECE < GF_MODEL_ROOM ? from + GF_MODEL_PIECE : GF_MODEL_ROOM;
    const struct {
        size_t at, size;
        const void *data;
    } fields[] = {
        {0x6c, 4, &(const uint32_t){kind == GF_ASP ? 0 : 1}},
        {0x70, size, data},
        {kind == GF_ASP ? 0x1248b8 : 0x124ff0, 4, &(const uint32_t){kind == GF_ASP ? GF_ASP_SIZE : 0x12322}},   /* palm: in floats */
    };
    memset(m, 0, GF_MODEL_LENGTH);
    for (unsigned i = 0; i < 3; i++) {   /* the part of each field that is in this piece */
        size_t a = fields[i].at > from ? fields[i].at : from, b = fields[i].at + fields[i].size;
        if (b > to)
            b = to;
        if (a < b)
            memcpy(m + GF_HEADER + (a - from), (const uint8_t *)fields[i].data + (a - fields[i].at), b - a);
    }
    m[0x7d008] = (uint8_t)part;
    gf_put(m, 0x7d00c, GF_MODEL_ROOM);
    gf_put(m, 0x7d010, 0x457);   /* the command these pieces make up */
}

static inline void gf_plain(uint8_t *m, size_t length)
{
    memset(m, 0, length);
}

static inline void gf_update_config(uint8_t *m, uint8_t update)
{
    memset(m, 0, GF_UPDATE_CONFIG_LENGTH);
    m[GF_HEADER] = update;
}

/* After an edge of the interrupt line. The app reads the reader's status and says what to do next. */
static inline void gf_irq(uint8_t *m)
{
    memset(m, 0, GF_IRQ_LENGTH);
    gf_put(m, 0x98, 1);
    gf_put(m, 0xa8, 0x200);
    gf_put(m, 0x2c5, 0x2000000);
}

enum {
    GF_IRQ_DOWN = 1u << 1, GF_IRQ_UP = 1u << 2, GF_IRQ_IMAGE = 1u << 7,
    GF_IRQ_WANTS_RESET = 1u << 0xb | 1u << 0x10 | 1u << 0x12, GF_IRQ_WANTS_POWER_OFF = 1u << 0x11 | 1u << 0x13
};
enum { GF_STEP_IMAGE = 2, GF_STEP_RETRY = 4, GF_STEP_AGAIN = 5 };
enum { GF_OPERATION_PERFORMANCE = 0x1d, GF_OPERATION_SENSOR = 0x2a };
#define GF_ERROR_IRQ_AGAIN 0x428

struct gf_irq_answer {
    uint32_t bits, operation, step;
    int32_t quality, area;     /* of the image, with GF_IRQ_IMAGE */
    int32_t sensor_valid;      /* with GF_OPERATION_SENSOR */
};

static inline struct gf_irq_answer gf_irq_answer(const uint8_t *m)
{
    return (struct gf_irq_answer){.bits = gf_get(m, 0x6c), .operation = gf_get(m, 0x70), .step = gf_get(m, 0x98),
                                  .quality = (int32_t)gf_get(m, 0x2f4), .area = (int32_t)gf_get(m, 0x2f8),
                                  .sensor_valid = (int32_t)gf_get(m, 0xced4)};
}

/* gfpia's own names (gf_strerror) for the results that can come up here. */
static inline const char *gf_error(int32_t result)
{
    switch (result) {
    case 0: return "ok";
    case 1002: return "not ready: no HMAC key";
    case 1003: return "bad parameters";
    case 1006: return "version does not match";
    case 1023: return "SPI transfer";
    case 1024: return "SPI";
    case 1026: return "image checksum";
    case 1035: return "secure file not written";
    case 1041: return "chip id not correct";
    case 1051: return "chip not supported";
    case 1052: return "invalid finger press";
    case 1055: return "token version";
    case 1056: return "token challenge";
    case 1057: return "untrusted enrolment (token signature)";
    case 1061: return "sensor is broken";
    case 1062: return "sensor not available";
    case 1063: return "sensor test failed";
    case 1065: return "finger did not leave";
    case 1067: return "OTP not read";
    case 1070: return "unknown command";
    case 1092: return "calibration not ready";
    case 1097: return "OTP check";
    case 1107: return "needs a reset";
    case 1118: return "over-current";
    }
    return "see gf_message.h";
}

#endif
