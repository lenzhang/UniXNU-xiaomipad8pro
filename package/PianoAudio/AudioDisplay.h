/* SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent */
/* The external display's sound at the DSP: a stream graph and a device graph into the AudioReach DisplayPort sink, opened when the
 * display's HAL device runs on a link that carries sound, closed before that link may stop (../PianoDp/DpSoundClient.h).
 *   device 0x4011: [LOG 0x6120] -> [MFC 0x6122] -> [DisplayPort sink 0x6121]      stream 0x4002: [WR_SH 0x6030] -> [PCM DEC 0x6031] ->
 *   [PCM CNV 0x6032] -> [LOG 0x6035] -> device LOG
 * Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 (BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang.
 * All rights reserved.), drivers/soc/audio/Sm8750Audio/Sm8750AudioReach.c and AudioSequence.c (the display's packets and step order),
 * drivers/soc/audio/Playback.h (the period engine). Piano's own data for the same endpoint: the stock Mi ACDB's graph for DEVICE_RX
 * 0xa2000006 (AUX_DIGITAL) ends in module 0x07001069, and its resource manager runs DISPLAY_PORT-RX-0 with 2 channels of 24 bits.
 * The graph's certain end decides when the link is let go: a claim is released only after the DSP answered that both subgraphs are
 * closed. Pure logic, one owner thread: no I/O, no clock, no waits. */
#ifndef PIANO_AUDIO_DISPLAY_H
#define PIANO_AUDIO_DISPLAY_H
#include "AudioSequence.h"
#include "PianoGpr.h"
#ifdef __cplusplus
extern "C" {
#endif

#define AR_MOD_DP_SINK 0x07001069u
#define AR_SG_DP_STREAM 0x4002u
#define AR_SG_DP_DEVICE 0x4011u
#define AR_IID_DP_SHMEM 0x6030u
#define AR_IID_DP_DEC 0x6031u
#define AR_IID_DP_CNV 0x6032u
#define AR_IID_DP_STREAM_LOG 0x6035u
#define AR_IID_DP_LOG 0x6120u
#define AR_IID_DP_SINK 0x6121u
#define AR_IID_DP_MFC 0x6122u
#define AR_PORT_DP_DATA (AR_PORT_DATA + 2u)

/* 48 kHz, front left and right, 24 bits in the low part of 32. */
uint32_t ar_display_open_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_display_open_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_display_config_mfc(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_display_config_sink(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_display_config_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t ar_display_config_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);

/* 10 ms periods, four with the DSP. The window is one map of its own, apart from the speaker's and the microphone's. */
#define AUDIO_DP_PERIOD_FRAMES 480u
#define AUDIO_DP_FRAME_BYTES 8u
#define AUDIO_DP_PERIOD_BYTES (AUDIO_DP_PERIOD_FRAMES * AUDIO_DP_FRAME_BYTES)
#define AUDIO_DP_SLOTS 16u
#define AUDIO_DP_DEPTH 4u
#define AUDIO_DP_DMA_BYTES 0x10000u
#define AUDIO_DP_ANSWER_MS 5000u     /* Linux q6apm_send_cmd_sync */
#define AUDIO_DP_LATE_MS 500u
#define AUDIO_DP_PAUSE_MS 1000u      /* before what the DSP did not confirm is closed again, or a stream that broke is built again */
#define AUDIO_DP_TOKENS 0x40000000u  /* commands and periods of this stream alone */

typedef struct {
    void *ctx;
    int (*send)(void *ctx, const uint8_t *packet, uint32_t bytes);        /* 0: queued */
    /* DpSoundOps, as C. offer: the generation that carries sound now, 0 none. link: 0 done, ArLocalPending, or an error. */
    uint64_t (*offer)(void *ctx);
    int (*claim)(void *ctx, uint64_t generation);                         /* 1: claimed */
    int (*link)(void *ctx, uint64_t generation, int on);
    void (*release)(void *ctx, uint64_t generation);
    /* Stereo frames of the HAL's format, 24 bits at the top of 32; returns how many it had. */
    uint32_t (*pull)(void *ctx, int32_t *stereo, uint32_t frames);
    void (*publish)(void *ctx);                                           /* the period is in memory before its WRITE */
    void (*log)(void *ctx, const char *line);
    uint8_t *dma;
    uint64_t dma_phys;
} AudioDisplayOps;

enum {AudioDpNone = 0, AudioDpMaybe = 1, AudioDpOpen = 2};   /* a subgraph at the DSP: absent, asked for without an answer, open */

typedef struct {
    AudioDisplayOps ops;
    ArSeq seq;
    ArPump pump;
    uint64_t generation;                 /* claimed; 0: none */
    uint64_t failed_generation;          /* its graph never came up: not tried again before the device or the display starts anew */
    int active, cleaning, streaming, stopping, ran;
    int device, stream;                  /* AudioDpNone... */
    uint32_t handle;                     /* a map the DSP still has */
    uint8_t packet[GPR_MAX_PACKET];
    uint32_t unsent;                     /* the command in packet the transport did not take yet */
    uint32_t sent_at, closed_at;
    int pause;                           /* wait AUDIO_DP_PAUSE_MS from closed_at */
    int filled;                          /* the next slot holds a period not sent yet */
    int32_t period[2u * AUDIO_DP_PERIOD_FRAMES];
    uint32_t runs, starts, closes, unconfirmed, stale, sent, returned, short_periods;
} AudioDisplay;

void audio_display_init(AudioDisplay *d, const AudioDisplayOps *ops);
/* One pass of the owner. want: the HAL device runs. ready: the DSP is there. wire: no other command is out and none is forbidden
 * (one command at a time over all of the driver's graphs). Returns the milliseconds until it needs another. */
uint32_t audio_display_tick(AudioDisplay *d, uint32_t now_ms, int want, int ready, int wire);
/* 1: the packet was this stream's, current or stale. Ask before the speaker and the microphone. */
int audio_display_receive(AudioDisplay *d, const uint8_t *packet, uint32_t bytes);
/* A command of its is out: nobody else may send one. */
int audio_display_waiting(const AudioDisplay *d);
/* Nothing of it is left at the DSP and no link is claimed. */
int audio_display_idle(const AudioDisplay *d);
/* The channel to the DSP went down. The link stays claimed: this proves nothing about its DMA. */
void audio_display_dsp_down(AudioDisplay *d, uint32_t now_ms);

/* ---- the frames between the HAL device's engine (one writer) and the periods above (one reader), 24 bits at the top of 32. Both run
 * at 48 kHz on their own clocks: the reader holds the average fill where it settled by single frames, as the Speaker's does. */
#define AUDIO_DP_FIFO_FRAMES 4096u
/* Three periods: when the two clocks drift past each other the fill at a read falls by a whole period at once. */
#define AUDIO_DP_FIFO_PRIME (3u * AUDIO_DP_PERIOD_FRAMES)
#define AUDIO_DP_OUTPUT_LATENCY (AUDIO_DP_FIFO_PRIME + AUDIO_DP_DEPTH * AUDIO_DP_PERIOD_FRAMES)
typedef struct {
    int32_t frame[AUDIO_DP_FIFO_FRAMES][2];
    uint32_t head, tail, epoch;          /* head, epoch: the writer's */
    uint32_t seen;                       /* from here on the reader's */
    int primed;
    int32_t average, level;              /* 1/64 frames */
    uint32_t samples, dropped, repeated, refused;
} AudioDisplayFifo;
void audio_display_fifo_restart(AudioDisplayFifo *f);                                  /* the writer: what is queued is old */
uint32_t audio_display_fifo_write(AudioDisplayFifo *f, const int32_t *stereo, uint32_t frames);
uint32_t audio_display_fifo_read(AudioDisplayFifo *f, int32_t *stereo, uint32_t frames);

#ifdef __cplusplus
}
#endif
#endif
