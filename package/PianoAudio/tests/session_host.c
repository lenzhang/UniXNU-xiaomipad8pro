// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of levels 4-7 (AudioSession.c) against a model of the DSP (PRM clocks and votes, the APM's graphs, the shared memory
// endpoint playing one 10 ms buffer after another) and of the four amplifiers on their bus and reset lines, in simulated time:
//   - the DSP commands of each level in the designed order, each from the port of the port set (Ubuntu's, sheng's, SunUEFI's);
//   - speaker safety, checked at every amplifier write and every buffer handed to the DSP: no amplifier is powered up but while the
//     bit clock and both speaker graphs run at level 7, none unmuted before four silent periods came back, no gain above 160, no
//     sample above -20 dBFS, nothing but zeros while the amplifiers are muted, at most 3 s of tone; the amplifiers are down before
//     a speaker graph stops and held in reset at the end;
//   - without piano-audio-tone=1 nothing is ever powered up and nothing but zeros reaches the DSP;
//   - at a refused or unanswered command, a fatal report, a new link generation, a refused or late period, an amplifier whose
//     status changes, the watchdog: the amplifiers go down at once, nothing new goes to the DSP that should not, what was done is
//     undone, the levels after are skipped;
//   - level 5 without the DSP, a missing amplifier, a preset that is not the stock file;
//   - a status poll that gets no acknowledge from an amplifier: read again once a few milliseconds later (level 6 survives one,
//     a second failure stops the stream, an amplifier that answered powered up stops it at once);
//   - the sleep readiness gate of a boot whose levels 8-10 did not run: released, and the boot's sleep requests answered
//     (the kext glue's text, which the host does not compile).
//   cc -std=c11 -Wall -Wextra -Werror session_host.c ../AudioSession.c ../AudioAmps.c ../Fs19xx.c ../AudioSha256.c \
//      ../AudioSequence.c ../PianoAudioReach.c ../PianoGpr.c ../AudioSafety.c ../AudioDspLink.c && ./a.out
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioOwnerWake.h"
#include "../AudioSession.h"
#include "../PianoGpr.h"
#include "synthetic_fsm.h"

static unsigned checks;
static void dump(void);
#define CHECK(x) do {if (!(x)) {dump(); fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}

#define DMA_PHYS 0x9da00000ull
#define HANDLE 0x55u

struct Answer {uint32_t due, n; uint8_t b[64];};
struct Amp {uint8_t address; int present, released; uint16_t reg[256]; uint16_t inject;};
struct World {
    uint64_t now_us;
    // ---- the DSP
    struct Answer q[512];
    unsigned nq;
    char cmd[256][40];
    unsigned ncmd;                    // every command (not the WRITEs), one line each
    unsigned writes, write_dones;
    const char *fail_match;           // the first command whose line is this is refused (fail_status) or, with drop, not answered
    int fail_seen, drop;
    uint32_t fail_status;
    int drop_writes_after;            // WRITEs after this many are never answered (-1: all answered)
    int write_error_at;               // this WRITE (by count) is answered with status 5 (-1: none)
    uint32_t period_us, play_until_us;
    int clock_on, va_votes, va_mclk, dev_started, str_started, mapped;
    uint32_t apm, prm, data;          // the ports every packet must come from
    unsigned stream_dones;            // WRITE_DONEs since the stream graph started
    int queue_full_every;
    unsigned send_calls, sends_after_off;
    int off;                          // the health went bad: nothing may be sent any more
    // ---- the amplifiers, the pins, the SMMU, the LPASS reads
    struct Amp amp[4];
    unsigned power_ups, unmutes, transfers, lost_power, lost_unmute;
    int fail_shutdown, fail_reset, reset_once, ignore_pwdn;
    unsigned miss[4];                  // per slot: the next so many of its transfers get no acknowledge
    unsigned wrong[4];                 // per slot: the next so many PWRCTRL reads are answered with DIGSTAT's idle value (PWDN clear)
    unsigned nack_count;               // the next so many transfers get no acknowledge ...
    uint8_t nack_address;              // ... to this address (0: to any)
    unsigned nacks, status_reads;      // the failures injected; the STATUS reads (one per amplifier per poll)
    uint64_t nack_us, answer_us;       // when the last one got no acknowledge, when that amplifier's STATUS was read again
    int silent_bus;
    int lpass_reads, pins_on, pins_calls, smmu_calls;
    // ---- the buffer handed to the DSP
    uint8_t dma[AUDIO_DMA_BYTES];
    uint64_t tone_frames;
    int32_t peak;
    // ---- what went wrong
    unsigned violations;
    char violation[200];
    // ---- the session's log
    char lines[3000][220];
    unsigned nlines;
    AdgObservation o;
};
static struct World w;
static uint32_t now_ms(void) {return (uint32_t)(w.now_us / 1000u);}

static void violate(const char *what)
{
    if (!w.violations++) snprintf(w.violation, sizeof w.violation, "%s (at %u ms)", what, now_ms());
}

static void dump(void)
{
    const unsigned from = w.nlines > 80 ? w.nlines - 80 : 0;
    for (unsigned i = from; i < w.nlines; ++i) fprintf(stderr, "  | %s\n", w.lines[i]);
    for (unsigned i = 0; i < w.ncmd; ++i) fprintf(stderr, "  cmd %u: %s\n", i, w.cmd[i]);
    if (w.violations) fprintf(stderr, "  first violation: %s\n", w.violation);
}

static void log_line(void *ctx, const char *fmt, ...)
{
    (void)ctx;
    va_list ap;
    va_start(ap, fmt);
    if (w.nlines < 3000) vsnprintf(w.lines[w.nlines++], sizeof w.lines[0], fmt, ap);
    va_end(ap);
    if (getenv("SESSION_LOG")) fprintf(stderr, "[%6u] %s\n", now_ms(), w.nlines ? w.lines[w.nlines - 1] : "");
}
static int logged(const char *needle)
{
    for (unsigned i = 0; i < w.nlines; ++i) if (strstr(w.lines[i], needle)) return 1;
    return 0;
}
static unsigned count_logged(const char *needle)
{
    unsigned n = 0;
    for (unsigned i = 0; i < w.nlines; ++i) n += strstr(w.lines[i], needle) != 0;
    return n;
}

// ------------------------------------------------------------------------------------------------------- the amplifiers
static int any_powered(void)
{
    for (int i = 0; i < 4; ++i) if (w.amp[i].released && !(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN)) return 1;
    return 0;
}
static int any_unmuted(void)
{
    for (int i = 0; i < 4; ++i)
        if (w.amp[i].released && !(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && !(w.amp[i].reg[FS19XX_REG_DACCTRL] & FS19XX_DACCTRL_MUTE_BIT))
            return 1;
    return 0;
}
static void amp_defaults(struct Amp *a)
{
    memset(a->reg, 0, sizeof a->reg);
    a->reg[FS19XX_REG_DEVID] = FS19XX_DEVID; a->reg[FS19XX_REG_REVID] = 0x00b1; a->reg[FS19XX_REG_CHIPINI] = 0x0003;
    a->reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN; a->reg[FS19XX_REG_VOLCTRL] = 0xffc0;   // 0 dB after reset: the dangerous default
    a->reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE; a->reg[FS19XX_REG_I2SCTRL] = 0x0003;
}
static void amp_derive(struct Amp *a)
{
    const int on = !(a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && a->reg[FS19XX_REG_SYSCTRL] == FS19XX_SYSCTRL_ON;
    const int clocked = w.clock_on && w.dev_started;
    a->reg[FS19XX_REG_DIGSTAT] = on && clocked && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE ? FS19XX_DIGSTAT_DACRUN : 0;
    a->reg[FS19XX_REG_STATUS] = (uint16_t)((clocked ? 0x0040 : 0) | (on && clocked ? 0x0002 : 0) | a->inject);   // CLKS, PLLS
}
static struct Amp *amp_at(uint8_t address)
{
    for (int i = 0; i < 4; ++i) if (w.amp[i].address == address && w.amp[i].present && w.amp[i].released) return &w.amp[i];
    return 0;
}
static int transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    (void)ctx;
    w.transfers++;
    w.now_us += 400;   // a byte-banged transfer takes its time
    const int status = out_len == 1 && in_len == 2 && out[0] == FS19XX_REG_STATUS;
    if (status) w.status_reads++;
    if (w.nack_count && (!w.nack_address || w.nack_address == address)) {   // no acknowledge: the lines are left as they are
        w.nack_count--;
        w.nacks++;
        w.nack_us = w.now_us;
        return -1;
    }
    struct Amp *a = amp_at(address);
    if (a == &w.amp[1] && w.fail_shutdown && out_len == 3 && w.unmutes == 4) {
        w.nacks++;
        return -1;
    }
    if (a && w.miss[a - w.amp]) {
        w.miss[a - w.amp]--;
        w.nacks++;
        return -1;
    }
    if (a && out_len == 1 && out[0] == FS19XX_REG_PWRCTRL && w.wrong[a - w.amp]) {
        w.wrong[a - w.amp]--;
        in[0] = 0; in[1] = 0x80;
        return 0;
    }
    if (!a || w.silent_bus) return -1;
    if (status && w.nacks && !w.answer_us && address == w.nack_address) w.answer_us = w.now_us;   // its status read again
    amp_derive(a);
    if (out_len == 3 && !in_len) {
        const uint8_t reg = out[0];
        const uint16_t v = (uint16_t)(out[1] << 8 | out[2]);
        if (a == &w.amp[1] && reg == FS19XX_REG_PWRCTRL && !v && w.lost_power) {--w.lost_power; return 0;}
        if (a == &w.amp[1] && reg == FS19XX_REG_DACCTRL && v == FS19XX_DACCTRL_UNMUTE && w.lost_unmute) {--w.lost_unmute; return 0;}
        // the gain: never above the core's cap (192), and at most 160 whenever the DAC is unmuted (the test gain)
        const int unmuted = !(a->reg[FS19XX_REG_DACCTRL] & FS19XX_DACCTRL_MUTE_BIT);
        if (reg == FS19XX_REG_VOLCTRL && (v >> 8) > FS19XX_GAIN_CAP) violate("an amplifier gain above the cap");
        if (reg == FS19XX_REG_VOLCTRL && unmuted && (v >> 8) > AUDIO_AMPS_TEST_GAIN) violate("an unmuted amplifier's gain above 160");
        if (reg == FS19XX_REG_DACCTRL && !(v & FS19XX_DACCTRL_MUTE_BIT) && (a->reg[FS19XX_REG_VOLCTRL] >> 8) > AUDIO_AMPS_TEST_GAIN)
            violate("an amplifier unmuted at a gain above 160");
        if (reg == FS19XX_REG_PWRCTRL && !(v & (FS19XX_PWRCTRL_PWDN | FS19XX_PWRCTRL_I2CR))) {
            w.power_ups++;
            if (!w.clock_on || !w.dev_started || !w.str_started) violate("an amplifier powered up without the bit clock and both graphs");
        }
        if (reg == FS19XX_REG_DACCTRL && !(v & FS19XX_DACCTRL_MUTE_BIT)) {
            w.unmutes++;
            if (w.stream_dones < AUDIO_UNMUTE_PERIODS) violate("an amplifier unmuted before four silent periods came back");
            if (a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) violate("an amplifier unmuted while powered down");
        }
        if (reg == FS19XX_REG_PWRCTRL && (v & FS19XX_PWRCTRL_I2CR)) {amp_defaults(a); return -1;}   // soft reset: no acknowledge
        if (reg == FS19XX_REG_PWRCTRL && v == FS19XX_PWRCTRL_PWDN && w.ignore_pwdn) return 0;
        a->reg[reg] = v;
        amp_derive(a);
        return 0;
    }
    if (out_len == 1 && in_len == 2) {
        in[0] = (uint8_t)(a->reg[out[0]] >> 8); in[1] = (uint8_t)a->reg[out[0]];
        return 0;
    }
    return -1;
}
static void sleep_us(void *ctx, uint32_t us) {(void)ctx; w.now_us += us;}
static const Fs19xxBus bus = {0, transfer, sleep_us, 0, 0};   // no reset line, no note: a read-back that stays silent fails closed
static int reset_line(void *owner, unsigned slot, int release)
{
    (void)owner;
    if (slot >= 4) return -1;
    if (!release && slot == 1 && w.reset_once) {w.reset_once = 0; return -1;}
    if (!release && slot == 1 && w.fail_reset && w.nacks) return -1;
    struct Amp *a = &w.amp[slot];
    if (release && !a->released) amp_defaults(a);
    if (!release) amp_defaults(a);   // held in shutdown: the registers are lost
    a->released = release;
    return 0;
}

// ------------------------------------------------------------------------------------------------------------- the DSP
static void queue(uint32_t due_ms, const GprPacket *r, const uint32_t *words, unsigned n)
{
    CHECK(w.nq < 512);
    struct Answer *a = &w.q[w.nq++];
    a->due = due_ms;
    a->n = gpr_encode(a->b, sizeof a->b, r, words, 4 * n);
    CHECK(a->n);
}

static void describe(const GprPacket *p, char *s, unsigned size)
{
    const uint8_t *d = p->payload;
    switch (p->opcode) {
    case AR_OP_PRM_REQUEST:
        if (le32(d + 20) == 0x08001032u) snprintf(s, size, "PRM VOTE %u", le32(d + 32));
        else snprintf(s, size, "PRM REQ %#x %u", le32(d + 36), le32(d + 40));
        break;
    case AR_OP_PRM_RELEASE:
        if (le32(d + 20) == 0x08001032u) snprintf(s, size, "PRM UNVOTE %u", le32(d + 32));
        else snprintf(s, size, "PRM REL %#x", le32(d + 36));
        break;
    case AR_OP_GRAPH_OPEN: snprintf(s, size, "OPEN %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_PREPARE: snprintf(s, size, "PREPARE %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_START: snprintf(s, size, "START %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_STOP: snprintf(s, size, "STOP %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_CLOSE: snprintf(s, size, "CLOSE %#x", le32(d + 36)); break;
    case AR_OP_SET_CFG: snprintf(s, size, "CFG %#x", le32(d + 16)); break;
    case AR_OP_MEM_MAP: snprintf(s, size, "MAP %#x%08x", le32(d + 12), le32(d + 8)); break;
    case AR_OP_MEM_UNMAP: snprintf(s, size, "UNMAP %#x", le32(d)); break;
    default: snprintf(s, size, "OP %#x", p->opcode);
    }
}

static void dsp_write(const GprPacket *p)
{
    const uint8_t *d = p->payload;
    w.writes++;
    if (p->src_port != w.data || p->dst_port != AR_IID_PLAY_SHMEM) violate("a WRITE from the wrong port");
    if (!w.str_started || !w.dev_started || !w.clock_on) violate("a WRITE without the running graphs");
    const uint64_t address = le32(d) | (uint64_t)le32(d + 4) << 32;
    const uint64_t offset = (address & 0xffffffffu) - DMA_PHYS;
    if (address >> 32 != 1 || offset % AUDIO_SPK_PERIOD_BYTES || offset + AUDIO_SPK_PERIOD_BYTES > (AUDIO_SPK_SLOTS * AUDIO_SPK_PERIOD_BYTES) || le32(d + 8) != HANDLE ||
        le32(d + 12) != AUDIO_SPK_PERIOD_BYTES)
        violate("a WRITE of another buffer");
    else {
        const int16_t *pcm = (const int16_t *)(const void *)(w.dma + offset);
        for (uint32_t f = 0; f < AUDIO_PERIOD_FRAMES; ++f) {
            int sound = 0;
            for (int c = 0; c < 4; ++c) {
                const int v = abs(pcm[4 * f + c]);
                if (v > AUDIO_TEST_PEAK) violate("a sample above -20 dBFS");
                if (v > w.peak) w.peak = v;
                sound |= v != 0;
            }
            if (sound) {
                w.tone_frames++;
                if (!any_unmuted()) violate("sound while every amplifier is muted (the stream must start with zeros)");
            }
        }
    }
    const int k = (int)w.writes;
    if (w.drop_writes_after >= 0 && k > w.drop_writes_after) return;
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = p->dst_port, .dst_port = p->src_port,
                   .token = p->token, .opcode = AR_OP_WRITE_DONE};
    const uint32_t words[4] = {le32(d), le32(d + 4), le32(d + 8), k == w.write_error_at ? 5u : 0u};
    uint64_t at = w.play_until_us > w.now_us ? w.play_until_us : w.now_us;
    at += w.period_us;
    w.play_until_us = at;
    queue((uint32_t)(at / 1000u), &r, words, 4);
}

static int dsp_send(void *ctx, const uint8_t *b, uint32_t n)
{
    (void)ctx;
    w.send_calls++;
    if (w.queue_full_every && w.send_calls % (unsigned)w.queue_full_every == 0) return -1;
    if (w.off) w.sends_after_off++;
    GprPacket p;
    CHECK(gpr_decode(b, n, &p) == GprOk && p.size == n && n <= GPR_MAX_PACKET);
    CHECK(p.dst_domain == GPR_DOMAIN_ADSP && p.src_domain == GPR_DOMAIN_APPS);
    if (p.opcode == AR_OP_WRITE) {dsp_write(&p); return 0;}
    char line[40];
    describe(&p, line, sizeof line);
    if (w.ncmd < 256) snprintf(w.cmd[w.ncmd++], sizeof w.cmd[0], "%s", line);
    const int prm = p.opcode == AR_OP_PRM_REQUEST || p.opcode == AR_OP_PRM_RELEASE;
    if (p.src_port != (prm ? w.prm : w.apm)) violate("a command from the wrong port");
    if (prm && p.dst_port != AR_PRM_IID) violate("a PRM request not to the PRM");
    uint32_t status = 0;
    if (w.fail_match && !w.fail_seen && !strcmp(line, w.fail_match)) {
        w.fail_seen = 1;
        if (w.drop) return 0;
        status = w.fail_status;
    }
    if (!status) {   // the model's state
        if (!strcmp(line, "PRM REQ 0x202 6144000")) w.clock_on = 1;
        if (!strcmp(line, "PRM REL 0x202")) {if (w.dev_started || w.str_started) violate("the bit clock released under running graphs"); w.clock_on = 0;}
        if (!strncmp(line, "PRM VOTE", 8)) w.va_votes++;
        if (!strncmp(line, "PRM UNVOTE", 10)) w.va_votes--;
        if (!strcmp(line, "PRM REQ 0x30c 19200000")) w.va_mclk = 1;
        if (!strcmp(line, "PRM REL 0x30c")) w.va_mclk = 0;
        if (!strcmp(line, "START 0x4005")) {if (!w.clock_on) violate("the device graph started without the bit clock"); w.dev_started = 1;}
        if (!strcmp(line, "START 0x4001")) {w.str_started = 1; w.stream_dones = 0;}
        if (!strcmp(line, "STOP 0x4001") || !strcmp(line, "STOP 0x4005")) {
            if (any_powered()) violate("a speaker graph stopped with an amplifier powered up");
            if (line[10] == '1') w.str_started = 0; else w.dev_started = 0;
        }
        if (!strncmp(line, "MAP", 3)) w.mapped++;
        if (!strncmp(line, "UNMAP", 5)) w.mapped--;
    }
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = p.dst_port, .dst_port = p.src_port,
                   .token = p.token};
    const uint32_t due = now_ms() + 1;
    if (p.opcode == AR_OP_MEM_MAP && !status) {
        r.opcode = AR_OP_MEM_MAP_DONE;
        const uint32_t h = HANDLE;
        queue(due, &r, &h, 1);
        return 0;
    }
    r.opcode = p.opcode == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : p.opcode == AR_OP_PRM_RELEASE ? AR_OP_PRM_RELEASE_DONE : GPR_OP_BASIC_RESULT;
    const uint32_t words[2] = {p.opcode, status};
    queue(due, &r, words, 2);
    return 0;
}

// ---------------------------------------------------------------------------------------------------- the owner's side
static void lpass_read(void *ctx)
{
    (void)ctx;
    w.lpass_reads++;
    if (w.va_votes != 2 || !w.va_mclk) violate("the LPASS registers read without both votes and the mclk");
}
static int tdm_pins(void *ctx, int on) {(void)ctx; w.pins_calls++; w.pins_on = on; return 0;}
static int smmu(void *ctx) {(void)ctx; w.smmu_calls++; if (w.mapped) violate("the SMMU set after a map"); return 0;}
static void publish(void *ctx) {(void)ctx;}

static uint8_t preset[4096];
static unsigned preset_bytes;

struct Scenario {
    uint32_t level;
    int dsp, ports, tone, any, mic;
    uint32_t silence_ms, limit_ms;
    void (*hook)(AudioSession *s, uint32_t now);
};

static AudioSession session;
static AudioDspGuard guard;
static const AudioSession *run(const struct Scenario *sc, void (*setup)(AudioSessionConfig *, AudioSessionOps *))
{
    memset(&w, 0, sizeof w);
    const uint8_t addresses[4] = AUDIO_AMP_ADDRESSES;
    for (int i = 0; i < 4; ++i) {w.amp[i].address = addresses[i]; w.amp[i].present = 1; amp_defaults(&w.amp[i]);}
    w.drop_writes_after = -1;
    w.write_error_at = -1;
    w.period_us = 10000;
    const AudioPorts *ports = audio_ports(sc->ports);
    w.apm = ports->apm; w.prm = ports->prm; w.data = ports->data;
    w.o = (AdgObservation){1, 1, 0, 0, 3, ADG_CHARGER_UP, 1, 0, "", 1};
    // level 2's guard, already running
    adg_init(&guard, 0);
    CHECK(adg_observe(&guard, &w.o, 0) == AdgRun);
    AudioSessionConfig c;
    audio_session_defaults(&c);
    c.level = sc->level; c.dsp = sc->dsp; c.ports = sc->ports; c.tone = sc->tone; c.preset_any = sc->any; c.mic = sc->mic;
    if (sc->silence_ms) c.silence_ms = sc->silence_ms;
    AudioSessionOps ops = {0};
    ops.log = log_line;
    ops.send = dsp_send;
    ops.lpass_read = lpass_read;
    ops.amps = (AudioAmpsIo){0, &bus, reset_line};
    ops.preset = preset; ops.preset_bytes = preset_bytes;
    ops.tdm_pins = tdm_pins;
    ops.smmu = smmu;
    ops.dma = w.dma; ops.dma_phys = DMA_PHYS; ops.dma_bytes = sizeof w.dma;
    ops.publish = publish;
    if (setup) setup(&c, &ops);
    audio_session_init(&session, &c, &ops, sc->dsp ? &guard : 0);
    uint64_t next = 0;
    while (!session.finished && w.now_us < (uint64_t)sc->limit_ms * 1000u) {
        // answers that are due, in order
        for (unsigned i = 0; i < w.nq;) {
            if (w.q[i].due <= now_ms()) {
                struct Answer a = w.q[i];
                memmove(&w.q[i], &w.q[i + 1], (w.nq - i - 1) * sizeof w.q[0]);
                w.nq--;
                if (a.n >= 24 && le32(a.b + 20) == AR_OP_WRITE_DONE) {w.write_dones++; if (w.str_started) w.stream_dones++;}
                audio_session_receive(&session, a.b, a.n, now_ms());
                continue;
            }
            ++i;
        }
        if (sc->hook) sc->hook(&session, now_ms());
        if (w.now_us >= next) {
            const uint32_t d = audio_session_tick(&session, &w.o, now_ms());
            next = w.now_us + (d ? d : 1) * 1000u;
        }
        w.now_us += 1000;
    }
    CHECK(session.finished);
    if (w.fail_shutdown && w.fail_reset) {
        CHECK(!w.violations && w.clock_on && w.dev_started && w.str_started && w.pins_on);
        CHECK(!session.kept && session.seq.mapping_uncertain && session.seq.mapping_live && w.mapped);
        CHECK(w.dma[sizeof w.dma - 1] == 0x5a && any_unmuted());
        return &session;
    }
    if (session.kept) {
        // handed over to levels 8-10: every usable amplifier out of reset, configured, powered down and muted, the others held in
        // reset; the pins still muxed
        for (int i = 0; i < 4; ++i) if (!(session.amps.configured >> i & 1u)) CHECK(!w.amp[i].released);
        for (int i = 0; i < 4; ++i) if (session.amps.configured >> i & 1u)
            CHECK(w.amp[i].released && (w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && (w.amp[i].reg[FS19XX_REG_DACCTRL] & FS19XX_DACCTRL_MUTE_BIT));
        CHECK(w.pins_on && session.cfg.keep && !w.clock_on && !w.mapped);
    } else {
        // whatever happened: every amplifier held in reset, the pins given back
        for (int i = 0; i < 4; ++i) CHECK(!w.amp[i].released);
        CHECK(!w.pins_on);
    }
    for (unsigned i = 0; i < sizeof w.dma; ++i) if (w.dma[i]) {CHECK(!"the buffer is not zeroed at the end"); break;}
    return &session;
}

// The commands, as the DSP saw them.
static const char *kL4[] = {"PRM REQ 0x202 6144000", "PRM REL 0x202", "PRM VOTE 1", "PRM VOTE 2", "PRM REQ 0x30c 19200000", "PRM REL 0x30c",
                            "PRM UNVOTE 2", "PRM UNVOTE 1"};
static const char *kSpeakerUp[] = {"PRM REQ 0x202 6144000", "OPEN 0x4005", "CFG 0x6050", "CFG 0x6051", "CFG 0x6052", "OPEN 0x4001",
                                   "CFG 0x6001", "CFG 0x6002", "CFG 0x6004", "MAP 0x19da00000", "PREPARE 0x4005", "PREPARE 0x4001",
                                   "START 0x4005", "START 0x4001"};
static const char *kSpeakerDown[] = {"STOP 0x4001", "STOP 0x4005", "UNMAP 0x55", "CLOSE 0x4001", "CLOSE 0x4005", "PRM REL 0x202"};
static const char *kMic[] = {"PRM VOTE 1", "PRM VOTE 2", "PRM REQ 0x30c 19200000", "OPEN 0x4008", "CFG 0x6080", "CFG 0x6081",
                             "OPEN 0x4003", "CFG 0x6021", "CFG 0x6020", "MAP 0x19da10000", "PREPARE 0x4008", "PREPARE 0x4003",
                             "UNMAP 0x55", "CLOSE 0x4003", "CLOSE 0x4008", "PRM REL 0x30c", "PRM UNVOTE 2", "PRM UNVOTE 1"};
#define N(a) (sizeof a / sizeof a[0])
static unsigned expect(unsigned at, const char *const *want, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (at + i >= w.ncmd || strcmp(w.cmd[at + i], want[i])) {
            fprintf(stderr, "command %u: got \"%s\", want \"%s\"\n", at + i, at + i < w.ncmd ? w.cmd[at + i] : "(none)", want[i]);
            CHECK(0);
        }
    }
    return at + n;
}

// ------------------------------------------------------------------------------------------------------------- the tests
static void testFullWalk(int ports)
{
    const struct Scenario sc = {7, 1, ports, 1, 1, 1, 1000, 60000, 0};
    const AudioSession *s = run(&sc, 0);
    CHECK(!w.violations);
    unsigned at = expect(0, kL4, N(kL4));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    at = expect(at, kSpeakerDown, N(kSpeakerDown));
    at = expect(at, kMic, N(kMic));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    at = expect(at, kSpeakerDown, N(kSpeakerDown));
    CHECK(at == w.ncmd);
    for (unsigned l = 4; l <= 7; ++l) CHECK(s->result[l] == AudioLevelPassed);
    CHECK(w.lpass_reads == 1 && w.smmu_calls == 1 && w.pins_calls == 2 && !w.clock_on && !w.va_votes && !w.va_mclk && !w.mapped);
    // the walk: four tones of 600 ms (rounded to the 20 ms ramps' zero samples), at the test level, four power-ups and unmutes
    CHECK(w.tone_frames > 4 * 590 * 48 && w.tone_frames <= 4 * 600 * 48 && w.peak > AUDIO_TEST_PEAK * 99 / 100 && w.peak <= AUDIO_TEST_PEAK);
    CHECK(w.power_ups == 4 && w.unmutes == 4);
    CHECK(logged("stream: done") && logged("the amplifiers unmuted") && logged("level 7: passed"));
    CHECK(logged("amp Top Left: first STATUS 0x0040 (CLKS)"));   // level 6: clocked, powered down
}

static void testNoTone(void)
{
    // level 7 without piano-audio-tone=1: levels 4-6 run, nothing is powered up, nothing but zeros reaches the DSP
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 0, 1, 1, 500, 60000, 0};
    const AudioSession *s = run(&sc, 0);
    CHECK(!w.violations && w.power_ups == 0 && w.unmutes == 0 && w.tone_frames == 0 && w.writes > 0);
    CHECK(s->result[6] == AudioLevelPassed && s->result[7] == AudioLevelSkipped && strstr(s->why[7], "piano-audio-tone=1"));
    unsigned at = expect(0, kL4, N(kL4));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    at = expect(at, kSpeakerDown, N(kSpeakerDown));
    at = expect(at, kMic, N(kMic));
    CHECK(at == w.ncmd);
    // the silent stream ran its time (500 ms of 10 ms periods) and the amplifiers stayed down all along
    CHECK(w.writes >= 50 && w.writes <= 60 && logged("first STATUS"));
}

static void silent_bus(AudioSessionConfig *c, AudioSessionOps *o) {(void)c; (void)o; w.silent_bus = 1;}
static void testSilentBus(void)
{
    const struct Scenario sc = {5, 0, AudioPortsUbuntu, 0, 1, 1, 0, 30000, 0};
    const AudioSession *s = run(&sc, silent_bus);
    CHECK(s->result[5] == AudioLevelFailed && logged("no answer within 100 ms"));
}

static void testLevels(void)
{
    // level 4 alone: the clocks, nothing else; the amplifiers untouched
    struct Scenario sc = {4, 1, AudioPortsUbuntu, 0, 1, 1, 0, 30000, 0};
    const AudioSession *s = run(&sc, 0);
    CHECK(!w.violations && s->result[4] == AudioLevelPassed && expect(0, kL4, N(kL4)) == w.ncmd && w.transfers == 0 && w.lpass_reads == 1);
    // level 5 without the DSP: the amplifiers alone, held in reset at the end, no packet at all
    sc = (struct Scenario){5, 0, AudioPortsUbuntu, 0, 1, 1, 0, 30000, 0};
    s = run(&sc, 0);
    CHECK(!w.violations && w.send_calls == 0 && s->result[4] == AudioLevelSkipped && s->result[5] == AudioLevelPassed && w.power_ups == 0);
    CHECK(logged("amp Top Left 0x35 (slot 0): DEVID 0x2900") && logged("configured: ") && logged("powered down"));
    // level 6 without the DSP: 4 skipped, 5 passed, 6 skipped
    sc.level = 6;
    s = run(&sc, 0);
    CHECK(s->result[5] == AudioLevelPassed && s->result[6] == AudioLevelSkipped && w.send_calls == 0);
}

static void no_lpass(AudioSessionConfig *c, AudioSessionOps *o) {(void)o; c->lpass_read = 0;}
static void testPreset(void)
{
    // the synthetic preset is not the stock file: refused without piano-audio-preset-any=1, nothing configured
    struct Scenario sc = {5, 1, AudioPortsUbuntu, 0, 0, 1, 0, 30000, 0};
    const AudioSession *s = run(&sc, no_lpass);
    CHECK(s->result[5] == AudioLevelFailed && logged("NOT the stock file") && logged("not the stock fs19xx.fsm") && w.lpass_reads == 0);
    // a hostile preset with any=1: configured, but its power, unmute and gain units are filtered (the model flags none)
    uint8_t keep[4096];
    const unsigned keep_bytes = preset_bytes;
    memcpy(keep, preset, sizeof keep);
    preset_bytes = sfsm_build(preset, sizeof preset, 1);
    sc.any = 1;
    s = run(&sc, 0);
    CHECK(!w.violations && s->result[5] == AudioLevelPassed && w.power_ups == 0 && w.unmutes == 0 && logged("3 changed by the safety filter"));
    // a damaged container
    preset[100] ^= 0xff;
    s = run(&sc, 0);
    CHECK(s->result[5] == AudioLevelFailed && logged("CRC16 mismatch"));
    memcpy(preset, keep, sizeof keep);
    preset_bytes = keep_bytes;
}

static void missing_amp(AudioSessionConfig *c, AudioSessionOps *o) {(void)c; (void)o; w.amp[2].present = 0;}
static void testMissingAmplifier(void)
{
    // one amplifier silent: level 5 says so and holds that one; level 6 still runs the graphs; 7 (all four or none) is skipped
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, 0};
    const AudioSession *s = run(&sc, missing_amp);
    CHECK(!w.violations && s->result[5] == AudioLevelFailed && s->result[6] == AudioLevelPassed && s->result[7] == AudioLevelSkipped);
    CHECK(w.power_ups == 0 && logged("amp Bottom Left 0x34 (slot 2): no answer within 100 ms") && strstr(s->why[7], "not all four"));
    CHECK(logged("level 5 FAILED: an amplifier did not answer; slots 0xb usable, slots 0x4 held in reset"));
}

static const char *g_fail;
static int g_drop;
static uint32_t g_status;
static void arm_failure(AudioSessionConfig *c, AudioSessionOps *o) {(void)c; (void)o; w.fail_match = g_fail; w.drop = g_drop; w.fail_status = g_status;}

static void testRefusedAndUnanswered(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 1, 300, 60000, 0};
    // the bit clock refused: level 4 fails at once (nothing to undo), no other DSP command; level 5 runs; 6 and 7 skipped
    g_fail = "PRM REQ 0x202 6144000"; g_drop = 0; g_status = 1;
    const AudioSession *s = run(&sc, arm_failure);
    CHECK(!w.violations && w.ncmd == 1 && s->result[4] == AudioLevelFailed && s->result[5] == AudioLevelPassed);
    CHECK(s->result[6] == AudioLevelSkipped && s->result[7] == AudioLevelSkipped && w.power_ups == 0 && s->failed_status[4] == 1);
    // the VA mclk unanswered: it may have run, so it is released too, then the votes
    g_fail = "PRM REQ 0x30c 19200000"; g_drop = 1;
    s = run(&sc, arm_failure);
    static const char *va_timeout[] = {"PRM REQ 0x202 6144000", "PRM REL 0x202", "PRM VOTE 1", "PRM VOTE 2", "PRM REQ 0x30c 19200000",
                                       "PRM REL 0x30c", "PRM UNVOTE 2", "PRM UNVOTE 1"};
    CHECK(expect(0, va_timeout, N(va_timeout)) == w.ncmd && s->result[4] == AudioLevelFailed && w.lpass_reads == 0 && s->timeouts == 1);
    // the stream graph's start refused at level 6: what was done undone in reverse, the amplifiers never on, 7 skipped
    g_fail = "START 0x4001"; g_drop = 0; g_status = 0x0b;
    s = run(&sc, arm_failure);
    static const char *undo6[] = {"STOP 0x4005", "UNMAP 0x55", "CLOSE 0x4001", "CLOSE 0x4005", "PRM REL 0x202"};
    unsigned at = expect(0, kL4, N(kL4));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    CHECK(expect(at, undo6, N(undo6)) == w.ncmd && s->result[6] == AudioLevelFailed && s->result[7] == AudioLevelSkipped);
    CHECK(!w.violations && w.writes == 0 && w.power_ups == 0 && !strcmp(s->failed_step[6], "start stream") && s->failed_status[6] == 0x0b);
    // the capture stream's open refused: the mic plan undone, level 6 failed (its speaker part passed), 7 skipped
    g_fail = "OPEN 0x4003"; g_status = 1;
    s = run(&sc, arm_failure);
    CHECK(!w.violations && s->result[6] == AudioLevelFailed && s->result[7] == AudioLevelSkipped && w.power_ups == 0);
    static const char *undo_mic[] = {"CLOSE 0x4008", "PRM REL 0x30c", "PRM UNVOTE 2", "PRM UNVOTE 1"};
    CHECK(!strcmp(w.cmd[w.ncmd - 5], "OPEN 0x4003") && expect(w.ncmd - 4, undo_mic, 4) == w.ncmd);
    g_fail = 0;
}

// Level 7's own command refused or unanswered: armed once level 7 starts (the first commands of level 6 look the same).
static const char *g_l7_fail;
static int g_l7_drop;
static void arm_at_l7(AudioSession *s, uint32_t now)
{
    (void)now;
    if (g_l7_fail && !w.fail_match && !strcmp(audio_session_phase(s->phase), "level 7 speaker plan")) {
        w.fail_match = g_l7_fail; w.drop = g_l7_drop; w.fail_status = 0x0c; w.fail_seen = 0;
    }
}
static void testLevel7Failures(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, arm_at_l7};
    // the device start unanswered: it may have run, so it is stopped; the amplifiers were never on
    g_l7_fail = "START 0x4005"; g_l7_drop = 1;
    const AudioSession *s = run(&sc, 0);
    static const char *undo[] = {"STOP 0x4005", "UNMAP 0x55", "CLOSE 0x4001", "CLOSE 0x4005", "PRM REL 0x202"};
    CHECK(!w.violations && s->result[7] == AudioLevelFailed && w.power_ups == 0 && expect(w.ncmd - N(undo), undo, N(undo)) == w.ncmd);
    // the stream start refused: the device graph stopped, the amplifiers never on
    g_l7_fail = "START 0x4001"; g_l7_drop = 0;
    s = run(&sc, 0);
    CHECK(!w.violations && s->result[7] == AudioLevelFailed && w.power_ups == 0 && !strcmp(w.cmd[w.ncmd - 6], "START 0x4001"));
    g_l7_fail = 0;
}

static int fail_reset, abort_tone;
static void fail_tone_shutdown(AudioSession *s, uint32_t now)
{
    if (!s->tone_stream || !s->unmuted || w.fail_shutdown) return;
    w.fail_shutdown = 1;
    w.fail_reset = fail_reset;
    w.dma[sizeof w.dma - 1] = 0x5a;
    if (abort_tone) audio_session_abort(s, abort_tone == 2, now);
}

static void testToneShutdown(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, fail_tone_shutdown};
    fail_reset = 1;
    for (abort_tone = 0; abort_tone <= 2; ++abort_tone) {
        const AudioSession *s = run(&sc, 0);
        CHECK(w.nacks && s->amps.reset_errors && s->result[7] == AudioLevelFailed);
        CHECK(!strcmp(w.cmd[w.ncmd - 1], "START 0x4001") && s->amps.started == 2);
    }
    fail_reset = abort_tone = 0;
    const AudioSession *s = run(&sc, 0);
    CHECK(w.nacks && !w.violations && !s->amps.reset_errors && !any_powered());
    CHECK(!w.clock_on && !w.mapped && expect(w.ncmd - N(kSpeakerDown), kSpeakerDown, N(kSpeakerDown)) == w.ncmd);
}

// ---- trouble while the tone plays: injected at a time into the walk
static uint32_t g_at;
static int g_kind;
enum {KFatal = 1, KLink, KQuiet, KAmp, KLate, KWriteError, KAbortSoft, KAbortHard, KCharger};
static uint32_t g_trip_ms, g_quiet_end;
static void trouble(AudioSession *s, uint32_t now)
{
    if (strcmp(audio_session_phase(s->phase), "level 7 tone stream") || !s->unmuted || g_trip_ms) {
        if (g_kind == KQuiet && g_trip_ms && now >= g_quiet_end) w.o.quiet = 0;
        return;
    }
    if (now < s->unmuted_at + g_at) return;
    g_trip_ms = now;
    switch (g_kind) {
    case KFatal: w.o.fatal_reports++; w.off = 1; break;
    case KLink: w.o.link_generation++; w.off = 1; break;
    case KCharger: w.o.charger_generation++; w.off = 1; break;
    case KQuiet: w.o.quiet = 1; g_quiet_end = now + 3000; break;
    case KAmp: w.amp[1].inject = 0x0100; break;   // OTWDS on the top right amplifier
    case KLate: w.drop_writes_after = (int)w.writes; break;
    case KWriteError: w.write_error_at = (int)w.writes + 1; break;
    case KAbortSoft: audio_session_abort(s, 0, now); break;
    case KAbortHard: audio_session_abort(s, 1, now); w.off = 1; break;
    }
}

static void testTrouble(void)
{
    static const struct {int kind; const char *why; int dsp_undo;} cases[] = {
        {KFatal, "the DSP link went off", 0}, {KLink, "the DSP link went off", 0}, {KCharger, "the DSP link went off", 0},
        {KAmp, "amplifier status", 1}, {KLate, "late period", 1},
        {KWriteError, "DSP error", 1}, {KAbortSoft, "stopped by the owner", 1}, {KAbortHard, "stopped by the owner", 0},
    };
    for (unsigned i = 0; i < N(cases); ++i) {
        g_kind = cases[i].kind; g_at = 700; g_trip_ms = 0; g_quiet_end = 0;
        const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, trouble};
        const AudioSession *s = run(&sc, 0);
        CHECK(g_trip_ms && !w.violations);
        CHECK(s->result[7] == AudioLevelFailed && s->why[7] && strstr(s->why[7], cases[i].why));
        // the amplifiers went down within one status period (plus the time the shut-down sequence takes) of the trouble
        CHECK(!any_powered());
        CHECK(w.tone_frames < (uint64_t)(g_at + 400) * 48);
        if (cases[i].dsp_undo) {
            // with the DSP still there, the plan is undone with its commands, the amplifiers first
            CHECK(expect(w.ncmd - N(kSpeakerDown), kSpeakerDown, N(kSpeakerDown)) == w.ncmd);
        } else {
            // without it (or told so), nothing goes to the DSP any more
            CHECK(w.sends_after_off == 0 && !strcmp(w.cmd[w.ncmd - 1], "START 0x4001"));
        }
    }
    // the charger configured meanwhile: the walk goes on to its end
    g_kind = KQuiet; g_at = 700; g_trip_ms = 0; g_quiet_end = 0;
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, trouble};
    const AudioSession *s = run(&sc, 0);
    CHECK(g_trip_ms && !w.violations && s->result[7] == AudioLevelPassed && !logged("asks for quiet"));
}

// The walk outlasting its 5 s watchdog (a DSP that plays slowly): stopped at 5 s.
static void slow(AudioSessionConfig *c, AudioSessionOps *o)
{
    (void)o;
    c->tone_ms = 700; c->gap_ms = 400;   // 2.8 s of tone, 4.0 s in all: the walk's limits
    w.period_us = 14000;                  // each 10 ms period takes 14 ms
}
static void testWatchdog(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, 0};
    const AudioSession *s = run(&sc, slow);
    CHECK(!w.violations && s->result[7] == AudioLevelFailed && !strcmp(s->why[7], "watchdog") &&
          (logged("STOPPED: watchdog after 5000 ms") || logged("STOPPED: watchdog after 5001 ms")));
    CHECK(expect(w.ncmd - N(kSpeakerDown), kSpeakerDown, N(kSpeakerDown)) == w.ncmd);
}

// The walk's limits refused at the start: level 7 does not play.
static void too_long(AudioSessionConfig *c, AudioSessionOps *o) {(void)o; c->tone_ms = 1000;}   // 4 s of tone
static void testRefusedWalk(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, 0};
    const AudioSession *s = run(&sc, too_long);
    CHECK(!w.violations && w.power_ups == 0 && s->result[7] == AudioLevelSkipped && logged("tone REFUSED"));
}

// The DSP's queue full now and then: every packet still goes out once, in order.
static void full_queue(AudioSessionConfig *c, AudioSessionOps *o) {(void)c; (void)o; w.queue_full_every = 3;}
static void testQueueFull(void)
{
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 1, 500, 60000, 0};
    const AudioSession *s = run(&sc, full_queue);
    CHECK(!w.violations && s->result[7] == AudioLevelPassed && s->queue_full > 10);
    unsigned at = expect(0, kL4, N(kL4));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    at = expect(at, kSpeakerDown, N(kSpeakerDown));
    at = expect(at, kMic, N(kMic));
    at = expect(at, kSpeakerUp, N(kSpeakerUp));
    CHECK(expect(at, kSpeakerDown, N(kSpeakerDown)) == w.ncmd);
}

// The DSP's health goes bad during level 6's silence: no amplifier was on; nothing more to the DSP.
static void link_in_silence(AudioSession *s, uint32_t now)
{
    if (!g_trip_ms && !strcmp(audio_session_phase(s->phase), "level 6 silent stream") && now >= s->stream_at + 200) {
        g_trip_ms = now; w.o.link_generation++; w.off = 1;
    }
}
static void testLinkInSilence(void)
{
    g_trip_ms = 0;
    const struct Scenario sc = {7, 1, AudioPortsUbuntu, 1, 1, 1, 1000, 60000, link_in_silence};
    const AudioSession *s = run(&sc, 0);
    CHECK(g_trip_ms && !w.violations && w.sends_after_off == 0 && w.power_ups == 0);
    CHECK(s->result[6] == AudioLevelFailed && s->result[7] == AudioLevelSkipped && logged("guard OFF"));
}

// Keep for levels 8-10 after a clean DSP undo, including a recoverable amplifier loss.
static void keep(AudioSessionConfig *c, AudioSessionOps *o) {(void)o; c->keep = 1;}
static void keep_missing(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); w.amp[1].present = 0;}
static void keep_no_amps(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); for (int i = 0; i < 4; ++i) w.amp[i].present = 0;}
static void keep_at_failure(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); arm_failure(c, o);}
static void retry_power(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); w.lost_power = 4;}
static void lose_power(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); w.lost_power = 8;}
static void lose_unmute(AudioSessionConfig *c, AudioSessionOps *o) {keep(c, o); w.lost_unmute = 4;}
static void testKeep(void)
{
    struct Scenario sc = {6, 1, AudioPortsUbuntu, 0, 1, 1, 300, 60000, 0};
    const AudioSession *s = run(&sc, keep);
    CHECK(!w.violations && s->kept && w.power_ups == 0 && logged("levels 8 and up take them over"));
    sc.level = 7; sc.tone = 1;   // after the walk too
    s = run(&sc, keep);
    CHECK(!w.violations && s->kept && s->result[7] == AudioLevelPassed && w.power_ups == 4);
    s = run(&sc, retry_power);
    CHECK(!w.violations && !w.lost_power && s->kept && s->result[7] == AudioLevelPassed && w.power_ups == 4);
    CHECK(s->amps.slot_recovered[1] && s->amps.slot_tries[1] == 3 && s->amps.amp[1].mismatches == 4);
    for (int unmute = 0; unmute <= 1; ++unmute) {
        s = run(&sc, unmute ? lose_unmute : lose_power);
        CHECK(!w.violations && !w.lost_power && !w.lost_unmute && !w.tone_frames && s->result[7] == AudioLevelFailed);
        CHECK(s->kept && s->amps.configured == 0xd && s->amps.slot_failed[1] == 1 && audio_amps_recover_due(&s->amps, 0) == 1);
    }
    sc.level = 6; sc.tone = 0;   // without keep: held in reset as always
    s = run(&sc, 0);
    CHECK(!s->kept);
    s = run(&sc, keep_missing);  // one amplifier silent at level 5: the DSP's levels passed, so the other three and the Mic go on
    CHECK(!w.violations && s->kept && s->result[5] == AudioLevelFailed && s->amps.configured == 0xd && s->amps.boot == 0xd);
    for (int i = 0; i < 4; ++i) CHECK(w.amp[i].released == (i != 1));
    s = run(&sc, keep_no_amps);  // none answers: the Mic still goes on
    CHECK(!w.violations && s->kept && s->result[5] == AudioLevelFailed && !s->amps.configured);
    sc.any = 0;                  // the preset refused: the same, and nothing to bring the amplifiers up with
    s = run(&sc, keep);
    CHECK(!w.violations && s->kept && !s->amps.configured && !s->amps.preset_data);
    sc.any = 1;
    sc.dsp = 0;                  // no DSP link: levels 4 and 6 skipped, nothing kept
    s = run(&sc, keep);
    CHECK(!s->kept && s->result[5] == AudioLevelPassed);
    g_trip_ms = 0;               // the guard off in level 6's silence: nothing kept
    sc = (struct Scenario){6, 1, AudioPortsUbuntu, 0, 1, 1, 1000, 60000, link_in_silence};
    s = run(&sc, keep);
    CHECK(!s->kept && logged("guard OFF"));
}

// ---- the amplifiers' status poll and the bus. A bit-banged transfer gets no acknowledge now and then while the amplifier is in
// no other state (pad1 r5u9z 2026-12-10 02:31; pad2 step2 22:26 and gap16 21:46: one in a level-6 poll failed the level).
static int g_up_slot, g_nack_slot;   // at the trouble: the amplifier that powers itself up; the one whose bus transfers get no
                                     // acknowledge (-1: neither)
static unsigned g_nack_count;        // how many of its transfers in a row
static uint32_t g_into, g_again;     // the trouble this long into level 6's silence; a second one, or level 7's flagging
static unsigned g_armed, g_reads_then;
static void amp_trouble(AudioSession *s, uint32_t now)
{
    if (strcmp(audio_session_phase(s->phase), "level 6 silent stream") || g_armed || now - s->stream_at < g_into) return;
    g_armed = 1;
    g_reads_then = w.status_reads;
    if (g_up_slot >= 0) w.amp[g_up_slot].reg[FS19XX_REG_PWRCTRL] &= (uint16_t)~FS19XX_PWRCTRL_PWDN;   // it answers: powered up
    if (g_nack_slot >= 0) {w.nack_address = w.amp[g_nack_slot].address; w.nack_count = g_nack_count;}
}
// Two single transfers with no acknowledge, the first at the silence's first poll, the bottom right amplifier both times.
static void nack_twice(AudioSession *s, uint32_t now)
{
    if (strcmp(audio_session_phase(s->phase), "level 6 silent stream")) return;
    const uint32_t into = now - s->stream_at;
    if (!g_armed && into >= g_into) {
        g_armed = 1;
        w.nack_address = w.amp[3].address;
        w.nack_count = 1;
    } else if (g_armed == 1 && w.nacks == 1 && !w.nack_count && into >= g_again) {
        g_armed = 2;
        w.nack_count = 1;
    }
}
static int silence_at(const AudioSession *s, uint32_t now, uint32_t at)
{
    return !strcmp(audio_session_phase(s->phase), "level 6 silent stream") && now - s->stream_at >= at;
}
// Tablet 1, 2026-12-26 14:09 (console: 55.562, 57.064, 57.304 s): which amplifiers missed in which poll of level 6.
static void boot1409(AudioSession *s, uint32_t now)
{
    if (g_armed == 0 && silence_at(s, now, 100)) {g_armed = 1; w.miss[1] = 1;}
    else if (g_armed == 1 && silence_at(s, now, 450)) {g_armed = 2; w.miss[1] = w.miss[2] = 1;}
    else if (g_armed == 2 && silence_at(s, now, 750)) {g_armed = 3; w.miss[3] = 7;}   // the poll's six reads and one of the next six
}
static void boot1345(AudioSession *s, uint32_t now)
{
    if (!g_armed && silence_at(s, now, 400)) {g_armed = 1; w.wrong[0] = 1;}
}
static void miss_in_undo(AudioSession *s, uint32_t now)
{
    if (!g_armed && silence_at(s, now, 0) && s->ending) {g_armed = 1; w.miss[0] = 1; w.miss[3] = 2;}
}
static void noisy(AudioSession *s, uint32_t now)
{
    static unsigned n;
    if (silence_at(s, now, 0) && !(++n % 13)) w.miss[n / 13 % 4] = 1;
}
// Level 7's walk: the first poll after the unmute gets no acknowledge from the bottom right amplifier; from g_again ms on every
// amplifier flags the same STATUS bit (OTWDS), all equal to each other, so only the first reading can tell them apart.
static void nack_in_walk(AudioSession *s, uint32_t now)
{
    if (strcmp(audio_session_phase(s->phase), "level 7 tone stream") || !s->unmuted) return;
    const uint32_t into = now - s->unmuted_at;
    if (!g_armed && into >= 50) {   // the poll comes at +100
        g_armed = 1;
        w.nack_address = w.amp[3].address;
        w.nack_count = 1;
    } else if (g_armed == 1 && w.nacks == 1 && !w.nack_count && g_again && into >= g_again) {
        g_armed = 2;
        for (int i = 0; i < 4; ++i) w.amp[i].inject = 0x0100;
    }
}
static void trouble_reset(void)
{
    g_up_slot = g_nack_slot = -1;
    g_nack_count = 0;
    g_into = g_again = 0;
    g_armed = 0;
}
static void up_and_reset_miss(AudioSession *s, uint32_t now)
{
    amp_trouble(s, now);
    if (g_armed && !s->amps.reset_errors) w.reset_once = w.ignore_pwdn = 1;
}
static void testStatusReadRetry(void)
{
    const struct Scenario silence = {6, 1, AudioPortsUbuntu, 0, 1, 1, 1000, 60000, amp_trouble};
    const struct Scenario walk = {7, 1, AudioPortsUbuntu, 1, 1, 0, 300, 60000, nack_in_walk};
    // One transfer with no acknowledge (pad2's step2: the bottom left amplifier, +203 ms): read again a few milliseconds later,
    // it answers, and level 6 passes
    trouble_reset();
    (void)run(&silence, 0);   // the same silence with nothing wrong on the bus
    const unsigned clean_transfers = w.transfers;
    trouble_reset();
    g_nack_slot = 2; g_nack_count = 1; g_into = 300;
    const AudioSession *s = run(&silence, 0);
    CHECK(!w.violations && w.nacks == 1 && s->result[6] == AudioLevelPassed && !s->amp_bad);
    CHECK(logged("slots 0x4 did not answer, slots 0 answered powered up: reading those again") && logged("answered on try 2"));
    CHECK(!logged("NOT powered down") && !logged("STOPPED: amplifier status"));
    CHECK(w.answer_us - w.nack_us >= 5000 && w.answer_us - w.nack_us < 50000);   // a few milliseconds, as the live path's next try
    CHECK(w.transfers == clean_transfers + 6);   // that amplifier alone is read again: its six registers, once
    // The stream's first poll is not special, and two separate ones (not consecutive) are each read again
    trouble_reset();
    g_nack_slot = 3; g_nack_count = 1; g_into = 0;
    s = run(&silence, 0);
    CHECK(!w.violations && s->result[6] == AudioLevelPassed && logged("amp Top Left: first STATUS") && !logged("STOPPED"));
    struct Scenario sc = silence;
    sc.hook = nack_twice;
    trouble_reset();
    g_into = 0; g_again = 500;
    s = run(&sc, 0);
    CHECK(!w.violations && w.nacks == 2 && s->result[6] == AudioLevelPassed);
    CHECK(count_logged("reading those again") == 2 && count_logged("answered on try 2") == 2);
    // The two boots of tablet 1 that ended without sound for the boot (2026-12-26).
    // 14:09: top right missed once; top right and bottom left missed in a later poll; bottom right missed, and missed again when it was
    // read again. All answered in the end: the level passes with the four of them.
    sc.hook = boot1409;
    trouble_reset();
    s = run(&sc, keep);
    CHECK(!w.violations && g_armed == 3 && w.nacks == 1 + 2 + 7 && s->result[6] == AudioLevelPassed && s->kept);
    CHECK(s->amps.configured == 0xf && !s->amps.losses && s->amps.retries == 1 + 2 + 2);
    CHECK(count_logged("reading those again") == 3 && count_logged("answered on try 2") == 2 && count_logged("answered on try 3") == 1);
    // 13:45: every read was answered, and one of them showed PWDN clear on an amplifier nobody had started: another register's value
    sc.hook = boot1345;
    trouble_reset();
    s = run(&sc, keep);
    CHECK(!w.violations && !w.nacks && s->result[6] == AudioLevelPassed && s->kept && s->amps.configured == 0xf && !s->amps.losses);
    CHECK(logged("slots 0 did not answer, slots 0x1 answered powered up: reading those again") && logged("answered on try 2"));
    // An amplifier that stays silent: four readings, then it alone is held in reset; level 6 passes, everything is kept
    trouble_reset();
    g_nack_slot = 2; g_nack_count = 100000; g_into = 300;
    s = run(&silence, keep);
    CHECK(!w.violations && w.nacks == 24 && s->result[6] == AudioLevelPassed && s->kept && s->amps.configured == 0xb && s->amps.lost_slot == 2);
    CHECK(logged("amp Bottom Left: no answer after 4 tries: held in reset, level 6 goes on without it"));
    CHECK(count_logged("reading those again") == 1 && count_logged("Bottom Left: no answer") == 1);   // reported once, not at each poll
    for (int i = 0; i < 4; ++i) CHECK(w.amp[i].released == (i != 2));
    // An amplifier that is up although it was told down (PWDN clear in every reading): rewritten and verified, the others stay
    trouble_reset();
    g_up_slot = 1; g_into = 300;
    s = run(&silence, keep);
    CHECK(!w.violations && w.nacks == 0 && s->result[6] == AudioLevelPassed && s->kept && s->amps.configured == 0xf && w.amp[1].released);
    CHECK(logged("amp Top Right: shutdown rewritten and verified"));
    // The first reset assertion fails and the second works. Preserve the loss and hand off the other three.
    trouble_reset();
    g_up_slot = 1; g_into = 300;
    sc.hook = up_and_reset_miss;
    s = run(&sc, keep);
    CHECK(!w.violations && s->amps.reset_errors == 1 && s->kept && s->amps.configured == 0xd && !w.amp[1].released);
    // Both at once
    trouble_reset();
    g_up_slot = 1; g_nack_slot = 2; g_nack_count = 100000; g_into = 300;
    s = run(&silence, keep);
    CHECK(!w.violations && s->result[6] == AudioLevelPassed && s->kept && s->amps.configured == 0xb && s->amps.losses == 1 && s->amps.slot_recovered[1] == 1);
    // The plan's undo powers the amplifiers down once more: a write that is missed there is sent again, too
    sc.hook = miss_in_undo;
    trouble_reset();
    s = run(&sc, keep);
    CHECK(!w.violations && w.nacks == 3 && s->result[6] == AudioLevelPassed && s->kept && s->amps.configured == 0xf);
    // A bus that misses one transfer in twenty for the whole of a long silence: at most eight lines about it
    sc.hook = noisy;
    sc.silence_ms = 30000;
    trouble_reset();
    s = run(&sc, keep);
    CHECK(!w.violations && w.nacks > 200 && s->result[6] == AudioLevelPassed && s->kept && count_logged("reading those again") == 8);
    // Level 7's walk survives one too ...
    trouble_reset();
    s = run(&walk, 0);
    CHECK(!w.violations && w.nacks == 1 && w.power_ups == 4 && s->result[7] == AudioLevelPassed && !s->amp_bad);
    CHECK(logged("answered on try 2") && !logged("STOPPED: amplifier status"));
    // ... and the first reading after the unmute is taken through it: the poll it was read in is the baseline. Every amplifier
    // flagging the same bit before the next poll (all equal to each other, so only that reading can tell them apart) still
    // stops the walk instead of becoming the baseline itself
    trouble_reset();
    g_again = 150;
    s = run(&walk, 0);
    CHECK(!w.violations && w.power_ups == 4 && s->result[7] == AudioLevelFailed && !strcmp(s->why[7], "amplifier status"));
    CHECK(logged("answered on try 2") && logged("the group check flags slots 0xf") && logged("STOPPED: amplifier status"));
    for (int i = 0; i < 4; ++i) w.amp[i].inject = 0;
    trouble_reset();
}

// --------------------------------------------------------------------------- the sleep gate once the levels are over
// What follows the session on a boot of level 8 or up is kext glue the host does not compile: piano_audio_levels (AudioDsp.cpp)
// and the readiness gate it releases (PianoAudio.cpp), so their text is read. The gate is a CPU assertion held from start() on
// every piano-audio-sleep=1 boot of level 8 or up ("com.unixnu.audio.sleep-not-ready"); until it is released the root domain
// cancels every sleep. A failed or abandoned bring-up must never block system sleep: on pad1 (r5u9z, 2026-12-10 02:31) level 6
// failed, the levels 8-10 were "not run", nothing released the gate, and no sleep of that boot reached the suspend driver.
static char gGlue[128 * 1024];

static const char *glue(const char *file)
{
    char path[1024];
    const char *slash = strrchr(__FILE__, '/');
    if (slash) snprintf(path, sizeof path, "%.*s/%s", (int)(slash - __FILE__), __FILE__, file);
    else snprintf(path, sizeof path, "%s", file);   // compiled by hand from this directory, as the line at the top says
    FILE *f = fopen(path, "rb");
    CHECK(f);
    const size_t n = fread(gGlue, 1, sizeof gGlue - 1, f);
    const int bad = ferror(f);
    fclose(f);
    CHECK(!bad && n < sizeof gGlue - 1);
    gGlue[n] = 0;
    return gGlue;
}

// Just past the brace that closes the one `open` points at (strings, characters and comments are skipped).
static const char *blockEnd(const char *open)
{
    int depth = 0;
    for (const char *p = open; *p;) {
        if (p[0] == '/' && p[1] == '/') {p = strchr(p, '\n'); CHECK(p); continue;}
        if (p[0] == '/' && p[1] == '*') {p = strstr(p + 2, "*/"); CHECK(p); p += 2; continue;}
        if (*p == '"' || *p == '\'') {
            const char quote = *p++;
            while (*p && *p != quote) p += *p == '\\' && p[1] ? 2 : 1;
            CHECK(*p == quote);
            ++p;
            continue;
        }
        if (*p == '{') ++depth;
        else if (*p == '}' && !--depth) return p + 1;
        ++p;
    }
    CHECK(!"a brace is never closed");
    return 0;
}
static int inBlock(const char *from, const char *to, const char *text)
{
    const char *hit = strstr(from, text);
    return hit && hit < to;
}

static uint64_t ownerNowUs(void *ctx) {(void)ctx; return w.now_us;}

static void testLiveOwnerReceiveLatency(void)
{
    // Idle and active slices both sleep for all their remaining time; a wake
    // event, not a short polling deadline, interrupts the kernel wait early.
    CHECK(audio_owner_remaining_us(2000000u, 0) == 2000000u);
    CHECK(audio_owner_remaining_us(2000000u, 500u) == 1999500u);
    CHECK(audio_owner_remaining_us(3000u, 100u) == 2900u);
    CHECK(audio_owner_remaining_us(2000000u, 2000000u) == 0u);
    CHECK(audio_owner_remaining_us(2000000u, 2000001u) == 0u);

    uint32_t events = AudioWakeRx | AudioWakeState;
    uint64_t rx_at_us = 10000, max_us = 0;
    w.now_us = 3510000;
    audio_owner_discard_boot_events(&events, &rx_at_us);
    audio_owner_service_rx(&rx_at_us, &max_us, ownerNowUs);
    CHECK(max_us == 0 && audio_owner_take(&events) == 0);

    rx_at_us = w.now_us;
    w.now_us += 1100;
    audio_owner_service_rx(&rx_at_us, &max_us, ownerNowUs);
    CHECK(max_us == 1100 && rx_at_us == 0);
    rx_at_us = w.now_us;
    w.now_us += 500;
    audio_owner_service_rx(&rx_at_us, &max_us, ownerNowUs);
    CHECK(max_us == 1100 && rx_at_us == 0);
    rx_at_us = w.now_us;
    w.now_us += 1400;
    audio_owner_service_rx(&rx_at_us, &max_us, ownerNowUs);
    CHECK(max_us == 1400 && rx_at_us == 0);

    // The host links the timing helpers. Check the kernel glue's handoff and exported readout here.
    const char *dsp = glue("../AudioDsp.cpp");
    const char *live = strstr(dsp, "void liveRun(");
    CHECK(live);
    const char *end = blockEnd(strchr(live, '{'));
    const char *loop = strstr(live, "while (!gLive->finished)");
    CHECK(loop && loop < end);
    CHECK(inBlock(live, loop, "audio_owner_discard_boot_events(&gOwnerEvents, &gRxAtUs);") &&
          inBlock(loop, end, "audio_owner_service_rx(&gRxAtUs, &gRxMaxUs, nowUs);"));
    const char *stats = strstr(dsp, "int ownerStats(");
    CHECK(stats);
    end = blockEnd(strchr(stats, '{'));
    CHECK(inBlock(stats, end, "rx_to_service_max_us %llu") && inBlock(stats, end, "__atomic_load_n(&gRxMaxUs, __ATOMIC_RELAXED)"));
}

static void testSleepGateAfterFailedLevels(void)
{
    const struct Scenario sc = {6, 1, AudioPortsUbuntu, 0, 1, 1, 1000, 60000, 0};
    const AudioSession *session;
    for (unsigned i = 0; i < 2; ++i) {
        g_fail = i ? "START 0x4001" : "OPEN 0x4001";
        g_status = 1; g_drop = 0;
        session = run(&sc, keep_at_failure);
        CHECK(session->result[6] == AudioLevelFailed && !session->kept && !session->seq.mapping_uncertain && !session->seq.mapping_live);
    }
    g_fail = 0;

    // Both the session refusal and a live-initialization failure reach the common release after board cleanup.
    const char *dsp = glue("../AudioDsp.cpp");
    const char *levels = strstr(dsp, "int piano_audio_levels(");
    CHECK(levels);
    const char *levelsEnd = blockEnd(strchr(levels, '{'));
    const char *runLive = strstr(levels, "liveRun(a);");
    const char *cleanup = strstr(levels, "pianoaudio::boardTeardown(");
    CHECK(runLive && cleanup && runLive < cleanup && inBlock(cleanup, levelsEnd, "piano_audio_power_finish();"));
    const char *finish = strstr(dsp, "void piano_audio_power_finish(void)");
    CHECK(finish);
    const char *finishEnd = blockEnd(strchr(finish, '{'));
    CHECK(inBlock(finish, finishEnd, "__atomic_store_n(&gPmInactive, 1, __ATOMIC_RELEASE);"));
    CHECK(inBlock(finish, finishEnd, "piano_audio_power_release();"));
    const char *request = strstr(dsp, "int piano_audio_power_request(int sleep)");
    CHECK(request && inBlock(request, blockEnd(strchr(request, '{')), "if (piano_audio_power_inactive()) return 0;"));

    const char *service = glue("../PianoAudio.cpp");
    const char *start = strstr(service, "bool PianoAudio::start(");
    CHECK(start);
    const char *noThread = strstr(start, "if (kernel_thread_start(&PianoAudio::thread");
    CHECK(noThread && inBlock(noThread, blockEnd(strchr(noThread, '{')), "piano_audio_power_finish();"));
    const char *join = strstr(start, "if (pianopower::join(this) != kIOReturnSuccess)");
    CHECK(join && inBlock(join, blockEnd(strchr(join, '{')), "root->releasePMAssertion(readyGate);"));
    const char *release = strstr(service, "int piano_audio_power_release(void)");
    CHECK(release && inBlock(release, blockEnd(strchr(release, '{')), "kIOPMDriverAssertionLevelOff"));

}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    CHECK(preset_bytes > 100 && fsm_check(preset, preset_bytes, 0) == FsmOk);
    testFullWalk(AudioPortsUbuntu);
    testFullWalk(AudioPortsSheng);
    testFullWalk(AudioPortsSun);
    testNoTone();
    testLevels();
    testSilentBus();
    testPreset();
    testMissingAmplifier();
    
    testRefusedAndUnanswered();
    testLevel7Failures();
    testToneShutdown();
    testTrouble();
    testWatchdog();
    testRefusedWalk();
    testQueueFull();
    testLinkInSilence();
    testKeep();
    testStatusReadRetry();
    testSleepGateAfterFailedLevels();
    testLiveOwnerReceiveLatency();
    printf("PASS session: %u checks\n", checks);
    return 0;
}
