/* SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent */
/* See AudioDisplay.h for the origin. The packet layouts are PianoAudioReach.c's, for other ids and 24-bit samples. */
#include "AudioDisplay.h"

/* ------------------------------------------------------------------------------------------------------------- the packets */
typedef struct {uint8_t *p; uint32_t n, cap, cmd, param;} W;

static void put32(W *w, uint32_t v)
{
    if (w->n + 4u <= w->cap) for (unsigned i = 0; i < 4; ++i) w->p[w->n + i] = (uint8_t)(v >> 8 * i);
    w->n += 4;
}
static void put16x2(W *w, uint32_t low, uint32_t high) {put32(w, low | high << 16);}
static void set32(W *w, uint32_t at, uint32_t v) {for (unsigned i = 0; at + 4u <= w->cap && i < 4; ++i) w->p[at + i] = (uint8_t)(v >> 8 * i);}

/* An APM command with its parameters in the packet. */
static W begin(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t dst, uint32_t token, uint32_t opcode)
{
    W w = {out, 0, capacity < GPR_MAX_PACKET ? capacity : GPR_MAX_PACKET, 0, 0};
    put32(&w, 0); put32(&w, GPR_DOMAIN_ADSP | GPR_DOMAIN_APPS << 8); put32(&w, port); put32(&w, dst); put32(&w, token); put32(&w, opcode);
    w.cmd = w.n;
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    return w;
}
static void param(W *w, uint32_t iid, uint32_t id) {w->param = w->n; put32(w, iid); put32(w, id); put32(w, 0); put32(w, 0);}
static void param_end(W *w, int pad)
{
    if (pad && (w->n - w->param) % 8u) put32(w, 0);
    set32(w, w->param + 8u, w->n - w->param - 16u);
}
static uint32_t finish(W *w)
{
    set32(w, w->cmd + 12u, w->n - w->cmd - 16u);
    set32(w, 0, (GPR_VERSION & 0xfu) | (GPR_HEADER_BYTES / 4) << 4 | w->n << 8);
    return w->n <= w->cap ? w->n : 0;
}

typedef struct {uint32_t module, iid, inputs, outputs;} Module;

/* One subgraph in one container, its modules in a chain; the last one linked on to `next` when that is not 0. */
static uint32_t open_graph(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t sg, uint32_t direction,
                           const Module *m, unsigned modules, uint32_t next)
{
    W w = begin(out, capacity, port, AR_APM_IID, token, AR_OP_GRAPH_OPEN);
    param(&w, AR_APM_IID, 0x08001001u);                             /* subgraph: low latency, direction, playback */
    put32(&w, 1); put32(&w, sg); put32(&w, 3);
    put32(&w, 0x0800100eu); put32(&w, 4); put32(&w, 2);
    put32(&w, 0x0800100fu); put32(&w, 4); put32(&w, direction);
    put32(&w, 0x08001010u); put32(&w, 4); put32(&w, 1);
    param_end(&w, 1);
    param(&w, AR_APM_IID, 0x08001000u);                             /* container: generic, stream position, 8 KiB stack, ADSP */
    put32(&w, 1); put32(&w, sg); put32(&w, 4);
    put32(&w, 0x08001011u); put32(&w, 8); put32(&w, 1); put32(&w, 0x0b001001u);
    put32(&w, 0x08001012u); put32(&w, 4); put32(&w, 1);
    put32(&w, 0x08001013u); put32(&w, 4); put32(&w, 8192);
    put32(&w, 0x08001014u); put32(&w, 4); put32(&w, 2);
    param_end(&w, 1);
    param(&w, AR_APM_IID, 0x08001002u);                             /* modules */
    put32(&w, 1); put32(&w, sg); put32(&w, sg); put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {put32(&w, m[i].module); put32(&w, m[i].iid);}
    param_end(&w, 1);
    param(&w, AR_APM_IID, 0x08001003u);                             /* their ports */
    put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {
        put32(&w, m[i].iid); put32(&w, 1); put32(&w, 0x08001015u); put32(&w, 8); put32(&w, m[i].inputs); put32(&w, m[i].outputs);
    }
    param_end(&w, 1);
    param(&w, AR_APM_IID, 0x08001004u);                             /* links, output 1 to input 2 */
    const unsigned links = modules - (next ? 0u : 1u);
    put32(&w, links);
    for (unsigned i = 0; i < links; ++i) {
        put32(&w, m[i].iid); put32(&w, 1); put32(&w, i + 1u < modules ? m[i + 1u].iid : next); put32(&w, 2);
    }
    param_end(&w, 1);
    return finish(&w);
}

uint32_t ar_display_open_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    static const Module m[] = {{AR_MOD_LOG, AR_IID_DP_LOG, 1, 1}, {AR_MOD_MFC, AR_IID_DP_MFC, 1, 1}, {AR_MOD_DP_SINK, AR_IID_DP_SINK, 1, 0}};
    return open_graph(out, capacity, port, token, AR_SG_DP_DEVICE, 1, m, 3, 0);
}
uint32_t ar_display_open_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    static const Module m[] = {{AR_MOD_WR_SHMEM, AR_IID_DP_SHMEM, 0, 1}, {AR_MOD_PCM_DEC, AR_IID_DP_DEC, 1, 1},
                               {AR_MOD_PCM_CNV, AR_IID_DP_CNV, 1, 1}, {AR_MOD_LOG, AR_IID_DP_STREAM_LOG, 1, 1}};
    return open_graph(out, capacity, port, token, AR_SG_DP_STREAM, 2, m, 4, AR_IID_DP_LOG);
}

static uint32_t logger(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t iid, uint32_t code)
{
    W w = begin(out, capacity, port, AR_APM_IID, token, AR_OP_SET_CFG);
    param(&w, iid, 0x08001031u);
    put32(&w, code); put32(&w, 1); put32(&w, 0);
    param_end(&w, 0);
    return finish(&w);
}
uint32_t ar_display_config_mfc(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    W w = begin(out, capacity, port, AR_APM_IID, token, AR_OP_SET_CFG);
    param(&w, AR_IID_DP_MFC, 0x08001024u);
    put32(&w, 48000); put16x2(&w, 24, 2); put16x2(&w, AR_CH_FL, AR_CH_FR);
    param_end(&w, 0);
    return finish(&w);
}
/* The endpoint's format and frame size factor, then PARAM_ID_DISPLAY_PORT_INTF_CFG: channel allocation 0 (CTA-861 front left and
 * right), stream 0 of controller 0. */
uint32_t ar_display_config_sink(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    W w = begin(out, capacity, port, AR_APM_IID, token, AR_OP_SET_CFG);
    param(&w, AR_IID_DP_SINK, 0x08001017u);
    put32(&w, 48000); put16x2(&w, 24, 2); put32(&w, 1);
    param_end(&w, 1);
    param(&w, AR_IID_DP_SINK, 0x08001018u);
    put32(&w, 1);
    param_end(&w, 1);
    param(&w, AR_IID_DP_SINK, 0x08001154u);
    put32(&w, 0); put32(&w, 0); put32(&w, 0);
    param_end(&w, 1);
    return finish(&w);
}
uint32_t ar_display_config_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    W w = begin(out, capacity, port, AR_IID_DP_SHMEM, token, AR_OP_SET_CFG);
    param(&w, AR_IID_DP_SHMEM, 0x0800100cu);
    put32(&w, 1); put32(&w, 0x09001000u); put32(&w, 36);
    put32(&w, 48000); put16x2(&w, 24, 1); put16x2(&w, 32, 23); put16x2(&w, 1, 2); put32(&w, AR_CH_FL | AR_CH_FR << 8);
    param_end(&w, 1);
    return finish(&w);
}
uint32_t ar_display_config_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    W w = begin(out, capacity, port, AR_APM_IID, token, AR_OP_SET_CFG);
    for (unsigned i = 0; i < 2; ++i) {                              /* interleaved out of the decoder, deinterleaved unpacked after */
        param(&w, i ? AR_IID_DP_CNV : AR_IID_DP_DEC, 0x08001008u);
        put32(&w, 1); put32(&w, 0x09001000u); put32(&w, 20);
        put16x2(&w, 24, 1); put16x2(&w, 32, 23); put16x2(&w, 1, i ? 3 : 1); put16x2(&w, 0, 2); put32(&w, AR_CH_FL | AR_CH_FR << 8);
        param_end(&w, 1);
    }
    return finish(&w);
}

/* ---------------------------------------------------------------------------------------------------------------- the plan */
static AudioDisplay *owner(const ArSeq *s) {return (AudioDisplay *)s->context;}
#define BUILD(name, call) static uint32_t name(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return call;}
BUILD(open_dev, ar_display_open_device(o, c, s->port, t))
BUILD(dev_log, logger(o, c, s->port, t, AR_IID_DP_LOG, AR_LOG_CODE_DEVICE))
BUILD(dev_mfc, ar_display_config_mfc(o, c, s->port, t))
BUILD(dev_sink, ar_display_config_sink(o, c, s->port, t))
BUILD(open_str, ar_display_open_stream(o, c, s->port, t))
BUILD(str_shmem, ar_display_config_shmem(o, c, s->port, t))
BUILD(str_pcm, ar_display_config_stream(o, c, s->port, t))
BUILD(str_log, logger(o, c, s->port, t, AR_IID_DP_STREAM_LOG, AR_LOG_CODE_STREAM))
BUILD(prep_dev, ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_PREPARE, AR_SG_DP_DEVICE))
BUILD(prep_str, ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_PREPARE, AR_SG_DP_STREAM))
BUILD(start_dev, ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_START, AR_SG_DP_DEVICE))
BUILD(start_str, ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_START, AR_SG_DP_STREAM))
/* Nothing is asked of a graph the DSP does not have. */
BUILD(stop_dev, owner(s)->device ? ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_STOP, AR_SG_DP_DEVICE) : 0)
BUILD(stop_str, owner(s)->stream ? ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_STOP, AR_SG_DP_STREAM) : 0)
BUILD(close_dev, owner(s)->device ? ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_CLOSE, AR_SG_DP_DEVICE) : 0)
BUILD(close_str, owner(s)->stream ? ar_graph_command(o, c, s->port, t, AR_OP_GRAPH_CLOSE, AR_SG_DP_STREAM) : 0)
BUILD(unmap, owner(s)->handle ? ar_unmap(o, c, s->port, t, owner(s)->handle) : 0)
static uint32_t map(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    uint64_t address;
    const uint64_t phys = owner(s)->ops.dma_phys;
    if (phys % 4096u || ar_dsp_address(phys, 0x1001, &address)) return 0;
    return ar_map(o, c, s->port, t, address, AUDIO_DP_DMA_BYTES);
}
static int sound_on(const ArSeq *s) {AudioDisplay *d = owner(s); return d->ops.link(d->ops.ctx, d->generation, 1);}
static int sound_off(const ArSeq *s) {AudioDisplay *d = owner(s); return d->generation ? d->ops.link(d->ops.ctx, d->generation, 0) : 0;}

#define CMD(name, build, opcode) name, build, opcode, ArBasicResult, 0
#define UNDO(build, opcode) build, opcode, ArBasicResult, 0, 0
#define NOUNDO 0, 0, 0, 0, 0
/* Linux prepares the codec, which turns the link's sound on, before it triggers the stream. */
static const ArStep kSteps[] = {
    {CMD("open display device graph", open_dev, AR_OP_GRAPH_OPEN), UNDO(close_dev, AR_OP_GRAPH_CLOSE)},
    {CMD("device logger", dev_log, AR_OP_SET_CFG), NOUNDO},
    {CMD("device MFC 2 x 24-bit", dev_mfc, AR_OP_SET_CFG), NOUNDO},
    {CMD("device DisplayPort interface", dev_sink, AR_OP_SET_CFG), NOUNDO},
    {CMD("open display stream graph", open_str, AR_OP_GRAPH_OPEN), UNDO(close_str, AR_OP_GRAPH_CLOSE)},
    {CMD("stream shared memory format", str_shmem, AR_OP_SET_CFG), NOUNDO},
    {CMD("stream decoder and converter", str_pcm, AR_OP_SET_CFG), NOUNDO},
    {CMD("stream logger", str_log, AR_OP_SET_CFG), NOUNDO},
    {"map the period buffer", map, AR_OP_MEM_MAP, ArMapped, 0, UNDO(unmap, AR_OP_MEM_UNMAP)},
    {CMD("prepare device", prep_dev, AR_OP_GRAPH_PREPARE), NOUNDO},
    {CMD("prepare stream", prep_str, AR_OP_GRAPH_PREPARE), NOUNDO},
    {"DisplayPort sound on", 0, 0, 0, sound_on, 0, 0, 0, sound_off, 0},
    {CMD("start device", start_dev, AR_OP_GRAPH_START), UNDO(stop_dev, AR_OP_GRAPH_STOP)},
    {CMD("start stream", start_str, AR_OP_GRAPH_START), UNDO(stop_str, AR_OP_GRAPH_STOP)},
};
enum {kStepCount = sizeof kSteps / sizeof kSteps[0], kOpenDevice = 0, kOpenStream = 4};

/* -------------------------------------------------------------------------------------------------------------- the engine */
static void say(AudioDisplay *d, const char *line) {if (d->ops.log) d->ops.log(d->ops.ctx, line);}

void audio_display_init(AudioDisplay *d, const AudioDisplayOps *ops)
{
    for (unsigned i = 0; i < sizeof *d; ++i) ((uint8_t *)d)[i] = 0;
    d->ops = *ops;
}
int audio_display_waiting(const AudioDisplay *d) {return d->active && d->seq.state == ArSeqWaiting && !d->unsent;}
int audio_display_idle(const AudioDisplay *d) {return !d->active && !d->generation && !d->device && !d->stream;}

static void run(AudioDisplay *d, int cleaning)
{
    const uint32_t tokens = AUDIO_DP_TOKENS + 0x10000u + (d->runs++ % 0x4000u) * AR_SEQ_TOKEN_SPAN;
    ar_seq_init(&d->seq, kSteps, kStepCount, AR_PORT_APM, AR_PORT_PRM, tokens, d);
    if (cleaning) {                      /* the whole plan undone; steps for what is not there build nothing */
        d->seq.done = d->seq.undo_next = kStepCount;
        d->seq.state = ArSeqUnwinding;
    }
    d->active = 1;
    d->cleaning = cleaning;
    d->streaming = d->stopping = d->filled = d->ran = 0;
    d->unsent = 0;
}

/* A step's state at the DSP is known from its answers alone. */
static void graph_answer(int *graph, int undo, int refused, int close)
{
    if (!undo) {
        *graph = refused ? AudioDpNone : AudioDpOpen;
    } else if (close && (!refused || *graph == AudioDpMaybe)) {
        *graph = AudioDpNone;            /* a graph that may never have been there and cannot be closed is not there */
    }
}

int audio_display_receive(AudioDisplay *d, const uint8_t *packet, uint32_t bytes)
{
    ArAnswer a = {0};
    const int kind = ar_parse(packet, bytes, &a);
    if (a.token < AUDIO_DP_TOKENS || (a.dst_port != AR_PORT_APM && a.dst_port != AR_PORT_DP_DATA)) return 0;
    if (a.dst_port == AR_PORT_DP_DATA) {
        if (a.opcode != AR_OP_WRITE_DONE) return 0;
        if (!d->streaming || a.token - d->pump.token_base >= AUDIO_DP_SLOTS) {d->stale++; return 1;}
        if (kind != ArWriteDone || ar_pump_done(&d->pump, &a) != 1) {
            say(d, "display: a period came back with an error: undoing the graph");
            d->streaming = 0;
            ar_seq_abort(&d->seq, ArSeqErrAnswer, 0);
        } else {
            d->returned++;
        }
        return 1;
    }
    if (audio_display_waiting(d) && a.token == d->seq.pending_token) {
        const int undo = d->seq.pending_undo;
        const uint32_t opcode = d->seq.pending_opcode, step = a.token - d->seq.token_base - (undo ? AR_SEQ_TOKEN_SPAN / 2u : 0u);
        const int r = ar_seq_receive(&d->seq, packet, bytes);
        if (r == ArSeqIgnored) return 1;
        if (step == kOpenDevice) graph_answer(&d->device, undo, r == ArSeqError, opcode == AR_OP_GRAPH_CLOSE);
        if (step == kOpenStream) graph_answer(&d->stream, undo, r == ArSeqError, opcode == AR_OP_GRAPH_CLOSE);
        if (opcode == AR_OP_MEM_MAP && d->seq.handle) d->handle = d->seq.handle;
        if (opcode == AR_OP_MEM_UNMAP && (r == ArSeqAdvanced || d->cleaning)) d->handle = 0;   /* refused twice: not a map it has */
        if (r == ArSeqError) say(d, undo ? "display: the DSP refused to undo a step" : "display: the DSP refused a step: undoing the graph");
        return 1;
    }
    /* An answer that came after its time. A map's still names memory the DSP holds. */
    d->stale++;
    if (kind == ArMapped && a.handle && !d->handle) d->handle = a.handle;
    return 1;
}

static void closed(AudioDisplay *d, uint32_t now)
{
    const int failed = !d->cleaning && d->seq.error != ArSeqOk && !d->stopping;
    if (failed && !d->ran) d->failed_generation = d->generation;
    d->active = d->streaming = 0;
    d->closed_at = now;
    d->pause = failed || d->seq.undo_errors;
    if (d->device || d->stream) {        /* the claim stays, so the link's clocks do */
        d->pause = 1;
        if (!d->cleaning) {
            d->unconfirmed++;
            say(d, "display: the graph's end is not confirmed: the link stays claimed, closing again");
        }
        return;
    }
    if (!d->generation) return;
    const uint64_t generation = d->generation;
    d->generation = 0;
    d->closes++;
    d->ops.release(d->ops.ctx, generation);
    say(d, failed ? "display: the graph failed and is closed" : "display: the graph is closed");
}

void audio_display_dsp_down(AudioDisplay *d, uint32_t now_ms)
{
    if (d->device) d->device = AudioDpMaybe;    /* another DSP life would not know them */
    if (d->stream) d->stream = AudioDpMaybe;
    if (!d->active) return;
    d->unsent = 0;
    d->streaming = 0;
    ar_seq_abort(&d->seq, ArSeqErrDspDown, 1);
    (void)ar_seq_next_local(&d->seq);
    if (d->seq.state == ArSeqDown || d->seq.state == ArSeqFailed) closed(d, now_ms);
}

static void commands(AudioDisplay *d, uint32_t now, int wire)
{
    if (audio_display_waiting(d)) {
        if (now - d->sent_at < AUDIO_DP_ANSWER_MS) return;
        say(d, "display: no answer from the DSP: undoing the graph");
        if (d->seq.pending_opcode == AR_OP_GRAPH_CLOSE) {   /* it may have closed it: a later refusal then means it did */
            const uint32_t step = d->seq.pending_token - d->seq.token_base - AR_SEQ_TOKEN_SPAN / 2u;
            *(step == kOpenDevice ? &d->device : &d->stream) = AudioDpMaybe;
        }
        ar_seq_timeout(&d->seq);
    }
    if (!wire) {
        if (!d->unsent) (void)ar_seq_next_local(&d->seq);
        return;
    }
    if (!d->unsent) d->unsent = ar_seq_next(&d->seq, d->packet, sizeof d->packet);
    if (!d->unsent || d->ops.send(d->ops.ctx, d->packet, d->unsent)) return;
    d->unsent = 0;
    d->sent_at = now;
    if (d->seq.pending_undo) return;
    if (d->seq.done == kOpenDevice) d->device = AudioDpMaybe;
    if (d->seq.done == kOpenStream) d->stream = AudioDpMaybe;
}

static void periods(AudioDisplay *d, uint32_t now)
{
    uint8_t packet[GPR_MAX_PACKET];
    for (int slot; !d->stopping && (slot = ar_pump_free_slot(&d->pump)) >= 0;) {
        if (!d->filled) {
            volatile int32_t *at = (volatile int32_t *)(void *)(d->ops.dma + (uint32_t)slot * AUDIO_DP_PERIOD_BYTES);
            const uint32_t n = d->ops.pull(d->ops.ctx, d->period, AUDIO_DP_PERIOD_FRAMES);
            for (uint32_t i = 0; i < 2u * AUDIO_DP_PERIOD_FRAMES; ++i) at[i] = i < 2u * n ? d->period[i] >> 8 : 0;
            if (n < AUDIO_DP_PERIOD_FRAMES) d->short_periods++;
            if (d->ops.publish) d->ops.publish(d->ops.ctx);
            d->filled = 1;
        }
        /* Nothing is in flight before the transport has it. */
        const uint32_t token = d->pump.token_base + (uint32_t)slot;
        const uint32_t n = ar_write(packet, sizeof packet, d->pump.port, token, d->pump.base + (uint32_t)slot * AUDIO_DP_PERIOD_BYTES,
                                    d->pump.handle, AUDIO_DP_PERIOD_BYTES);
        for (unsigned i = 0; n && i < 4; ++i) packet[12 + i] = (uint8_t)(AR_IID_DP_SHMEM >> 8 * i);   /* ar_write names the speaker's */
        if (!n || d->ops.send(d->ops.ctx, packet, n)) return;
        (void)ar_pump_write(&d->pump, packet, sizeof packet, now);
        d->filled = 0;
        d->sent++;
    }
}

uint32_t audio_display_tick(AudioDisplay *d, uint32_t now, int want, int ready, int wire)
{
    const uint64_t offered = d->ops.offer(d->ops.ctx);
    if (!want) d->failed_generation = 0;
    if (!d->active) {
        if (!ready) return AUDIO_DP_PAUSE_MS;
        if (d->pause && now - d->closed_at < AUDIO_DP_PAUSE_MS) return AUDIO_DP_PAUSE_MS - (now - d->closed_at);
        if (d->device || d->stream || d->handle) {
            run(d, 1);
        } else {
            if (!want || !offered || offered == d->failed_generation) return AUDIO_DP_PAUSE_MS;
            if (!d->ops.claim(d->ops.ctx, offered)) return 10;
            d->generation = offered;
            run(d, 0);
        }
    }
    if (!d->cleaning && !d->stopping && (!want || offered != d->generation)) d->stopping = 1;
    if (d->stopping) {
        /* Never on top of an answer that is still to come: it says what there is to undo. A running stream first gets back the
         * periods the DSP has. */
        const int waiting = audio_display_waiting(d);
        if (d->unsent && !d->seq.pending_undo) {
            d->unsent = 0;               /* the DSP never saw it */
            d->seq.state = ArSeqIdle;
        }
        if (d->seq.state == ArSeqIdle || (d->seq.state == ArSeqUp && (!d->streaming || !d->pump.in_flight))) {
            d->streaming = 0;
            ar_seq_stop(&d->seq);
        }
        if (waiting && d->seq.state == ArSeqWaiting && now - d->sent_at < AUDIO_DP_ANSWER_MS) return 2;
    }
    commands(d, now, wire && ready);
    if (d->seq.state == ArSeqUp && !d->streaming && !d->stopping) {
        uint64_t address;
        if (ar_dsp_address(d->ops.dma_phys, 0x1001, &address) ||
            ar_pump_init(&d->pump, address, d->handle, AR_PORT_DP_DATA, AUDIO_DP_SLOTS, AUDIO_DP_PERIOD_BYTES, AUDIO_DP_DEPTH, AUDIO_DP_LATE_MS)) {
            ar_seq_abort(&d->seq, ArSeqErrBuild, 0);
        } else {
            d->pump.token_base = AUDIO_DP_TOKENS + 0x1000000u + (d->starts++ % 0x10000u) * AUDIO_DP_SLOTS;
            d->streaming = d->ran = 1;
            say(d, "display: the graph runs");
        }
    }
    if (d->streaming) {
        periods(d, now);
        if (ar_pump_check(&d->pump, now)) {
            say(d, "display: a period did not come back: undoing the graph");
            d->streaming = 0;
            ar_seq_abort(&d->seq, ArSeqErrTimeout, 0);
        }
    }
    if (d->seq.state == ArSeqDown || d->seq.state == ArSeqFailed) {
        closed(d, now);
        return 1;
    }
    return d->streaming && !d->stopping ? 5 : 2;
}

/* ---------------------------------------------------------------------------------------------------------------- the frames */
void audio_display_fifo_restart(AudioDisplayFifo *f) {__atomic_fetch_add(&f->epoch, 1u, __ATOMIC_RELEASE);}

uint32_t audio_display_fifo_write(AudioDisplayFifo *f, const int32_t *stereo, uint32_t frames)
{
    const uint32_t head = f->head, room = AUDIO_DP_FIFO_FRAMES - (head - __atomic_load_n(&f->tail, __ATOMIC_ACQUIRE));
    const uint32_t n = frames < room ? frames : room;
    for (uint32_t i = 0; i < n; ++i)
        for (unsigned c = 0; c < 2; ++c) f->frame[(head + i) % AUDIO_DP_FIFO_FRAMES][c] = stereo[2u * i + c];
    f->refused += frames - n;
    __atomic_store_n(&f->head, head + n, __ATOMIC_RELEASE);
    return n;
}

/* 1: one frame too many is queued, -1: one too few. */
static int fifo_slip(AudioDisplayFifo *f, uint32_t fill)
{
    const int32_t now = (int32_t)fill * 64, band = 48 * 64;
    f->average = f->samples ? f->average + (now - f->average) / 64 : now;
    if (f->samples < 64) {
        if (++f->samples == 64) f->level = f->average;
        return 0;
    }
    if (f->average > f->level + band) {f->average -= 64; return 1;}
    if (f->average < f->level - band) {f->average += 64; return -1;}
    return 0;
}

uint32_t audio_display_fifo_read(AudioDisplayFifo *f, int32_t *stereo, uint32_t frames)
{
    const uint32_t epoch = __atomic_load_n(&f->epoch, __ATOMIC_ACQUIRE), head = __atomic_load_n(&f->head, __ATOMIC_ACQUIRE);
    uint32_t tail = f->tail;
    if (epoch != f->seen) {
        f->seen = epoch;
        f->primed = 0;
        tail = head;
    }
    if (f->primed && head - tail > 2u * AUDIO_DP_FIFO_PRIME) {   /* the reader stood still: start over near the newest */
        f->dropped += head - tail - AUDIO_DP_FIFO_PRIME;
        tail = head - AUDIO_DP_FIFO_PRIME;
        f->samples = 0;
    }
    if (!f->primed && head - tail >= AUDIO_DP_FIFO_PRIME) {
        tail = head - AUDIO_DP_FIFO_PRIME;
        f->primed = 1;
        f->samples = 0;
    }
    uint32_t n = 0;
    if (f->primed) {
        const int slip = fifo_slip(f, head - tail);
        if (slip > 0 && head - tail > frames) {++tail; f->dropped++;}
        for (; n < frames && tail != head; ++n) {
            stereo[2u * n] = f->frame[tail % AUDIO_DP_FIFO_FRAMES][0];
            stereo[2u * n + 1u] = f->frame[tail % AUDIO_DP_FIFO_FRAMES][1];
            if (slip < 0 && !n) {f->repeated++; continue;}
            ++tail;
        }
        if (n < frames) f->primed = 0;
    }
    __atomic_store_n(&f->tail, tail, __ATOMIC_RELEASE);
    return n;
}
