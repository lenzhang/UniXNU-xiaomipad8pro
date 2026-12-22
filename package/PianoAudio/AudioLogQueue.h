// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

/* The log lines of the live owner and the HAL threads, for one printing thread. IOLog costs microseconds per character on the caller
 * (piano: 2.5-7.6), so a five-line report held the DSP owner for milliseconds. A producer copies its finished line into a slot and
 * goes on; it never waits. A full queue drops the new line and counts it: the printer says how many are missing.
 * Bounded queue, several producers, one consumer. A slot's turn says whose it is: turn == position, free for that producer;
 * turn == position + 1, written, for the consumer. Zeroed memory is a valid empty queue except for the turns (audio_log_init). */
#define AUDIO_LOG_SLOTS 256u   /* a power of two; a protected speaker start prints about 230 lines */
#define AUDIO_LOG_BYTES 400u
typedef struct {
    uint32_t turn;
    char text[AUDIO_LOG_BYTES];
} AudioLogSlot;
typedef struct {
    uint32_t head, tail;          /* producers; the consumer alone */
    uint32_t dropped, reported;   /* lines lost; how many of them the consumer has told */
    AudioLogSlot slot[AUDIO_LOG_SLOTS];
} AudioLogQueue;

static inline void audio_log_init(AudioLogQueue *q)
{
    q->head = q->tail = q->dropped = q->reported = 0;
    for (uint32_t i = 0; i < AUDIO_LOG_SLOTS; ++i) __atomic_store_n(&q->slot[i].turn, i, __ATOMIC_RELEASE);
}

/* 1: queued (cut at AUDIO_LOG_BYTES - 1); 0: the queue is full, counted. */
static inline int audio_log_put(AudioLogQueue *q, const char *text)
{
    uint32_t at = __atomic_load_n(&q->head, __ATOMIC_RELAXED);
    AudioLogSlot *s;
    for (;;) {
        s = &q->slot[at % AUDIO_LOG_SLOTS];
        const int32_t turn = (int32_t)(__atomic_load_n(&s->turn, __ATOMIC_ACQUIRE) - at);
        if (turn < 0) {
            __atomic_add_fetch(&q->dropped, 1u, __ATOMIC_RELAXED);
            return 0;
        }
        if (turn > 0) at = __atomic_load_n(&q->head, __ATOMIC_RELAXED);
        else if (__atomic_compare_exchange_n(&q->head, &at, at + 1u, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    uint32_t n = 0;
    for (; n < AUDIO_LOG_BYTES - 1u && text[n]; ++n) s->text[n] = text[n];
    s->text[n] = 0;
    __atomic_store_n(&s->turn, at + 1u, __ATOMIC_RELEASE);
    return 1;
}

/* The oldest line, valid until audio_log_done; null when there is none. */
static inline const char *audio_log_peek(AudioLogQueue *q)
{
    AudioLogSlot *s = &q->slot[q->tail % AUDIO_LOG_SLOTS];
    return __atomic_load_n(&s->turn, __ATOMIC_ACQUIRE) == q->tail + 1u ? s->text : 0;
}

static inline void audio_log_done(AudioLogQueue *q)
{
    AudioLogSlot *s = &q->slot[q->tail % AUDIO_LOG_SLOTS];
    __atomic_store_n(&s->turn, q->tail + AUDIO_LOG_SLOTS, __ATOMIC_RELEASE);
    ++q->tail;
}

/* Lines dropped since the last call. */
static inline uint32_t audio_log_lost(AudioLogQueue *q)
{
    const uint32_t now = __atomic_load_n(&q->dropped, __ATOMIC_RELAXED), lost = now - q->reported;
    q->reported = now;
    return lost;
}
