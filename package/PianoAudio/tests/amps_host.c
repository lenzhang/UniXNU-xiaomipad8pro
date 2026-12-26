// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the four-amplifier group (AudioAmps.c) against a register model of piano's amplifiers with their reset lines:
// the reset sequence, all four or none, the preset verdicts, the test gain cap at start, the mute-first way down, the group check;
// level 5's read-back on a slot whose I2C interface is gone (its own reset line brings it back), and no start before the read-back.
//   cc -std=c11 -Wall -Wextra -Werror amps_host.c ../AudioAmps.c ../Fs19xx.c ../AudioSha256.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioAmps.h"
#include "synthetic_fsm.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

// wedged: the amplifier's I2C interface is gone; nothing answers it until its reset line is asserted.
struct Amp {uint8_t address; int present, released, wedged; uint16_t devid; uint16_t reg[256];};
struct Event {char kind; uint8_t slot, reg; uint16_t value; uint64_t at;};   // 'W' write, 'R' reset line
static struct {
    struct Amp amp[4];
    struct Event ev[8192];
    unsigned events, notes, long_notes;   // notes: the owner's retry lines; long_notes: 200 bytes or more
    uint64_t now_us;
    int fail_after;   // transfers after this many fail (-1 none)
    int fail_once;
    unsigned transfers;
    unsigned transfer_us;
    unsigned reset_once;
    unsigned reset_dead;   // slots whose reset line does not move
} m;

static void defaults(struct Amp *a)
{
    memset(a->reg, 0, sizeof a->reg);
    a->reg[FS19XX_REG_DEVID] = a->devid; a->reg[FS19XX_REG_CHIPINI] = 0x0300; a->reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN;
    a->reg[FS19XX_REG_VOLCTRL] = 0xffc0; a->reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE;
}
static void derive(struct Amp *a)
{
    const int on = !(a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && a->reg[FS19XX_REG_SYSCTRL] == FS19XX_SYSCTRL_ON;
    a->reg[FS19XX_REG_DIGSTAT] = on && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE ? FS19XX_DIGSTAT_DACRUN : 0;
    a->reg[FS19XX_REG_STATUS] = (uint16_t)((a->reg[FS19XX_REG_STATUS] & 0x0100) | (on ? 0x0042 : 0));
}
static int slot_of(uint8_t address) {for (int i = 0; i < 4; ++i) if (m.amp[i].address == address) return i; return -1;}
static void event(char kind, int slot, uint8_t reg, uint16_t value)
{
    if (m.events < 8192) m.ev[m.events++] = (struct Event){kind, (uint8_t)slot, reg, value, m.now_us};
}
static int transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    (void)ctx;
    m.now_us += m.transfer_us;
    const int s = slot_of(address);
    ++m.transfers;
    if (s < 0 || !m.amp[s].present || !m.amp[s].released || m.amp[s].wedged) return -1;
    if (m.fail_after >= 0 && m.fail_after-- == 0) {
        m.fail_after = 0;
        if (m.fail_once) m.fail_after = -1;
        return -1;
    }
    struct Amp *a = &m.amp[s];
    if (out_len == 3 && !in_len) {
        const uint16_t v = (uint16_t)(out[1] << 8 | out[2]);
        event('W', s, out[0], v);
        if (out[0] == FS19XX_REG_PWRCTRL && (v & FS19XX_PWRCTRL_I2CR)) {defaults(a); return -1;}
        a->reg[out[0]] = v;
        derive(a);
        return 0;
    }
    if (out_len == 1 && in_len == 2) {in[0] = (uint8_t)(a->reg[out[0]] >> 8); in[1] = (uint8_t)a->reg[out[0]]; return 0;}
    return -1;
}
static void sleep_us(void *ctx, uint32_t us) {(void)ctx; m.now_us += us;}
static int reset(void *owner, unsigned slot, int release)
{
    (void)owner;
    if (m.reset_once >> slot & 1u) {m.reset_once &= ~(1u << slot); return -1;}
    if (m.reset_dead >> slot & 1u) return -1;
    event('R', (int)slot, 0, (uint16_t)release);
    if (!release || !m.amp[slot].released) {defaults(&m.amp[slot]); m.amp[slot].wedged = 0;}
    m.amp[slot].released = release;
    return 0;
}
// The same line by its bus address (Fs19xxBus reset_line): what the read-back's second attempt drives for one amplifier.
static int line(void *ctx, uint8_t address, int release) {(void)ctx; const int s = slot_of(address); return s < 0 ? -1 : reset(0, (unsigned)s, release);}
// The owner's note line (Fs19xxBus note): one per retry, never 200 bytes or more.
static void note(void *ctx, const char *text) {(void)ctx; m.notes++; m.long_notes += strlen(text) >= 200;}
static const Fs19xxBus bus = {0, transfer, sleep_us, line, note};
static uint64_t clock_us(void *ctx) {(void)ctx; return m.now_us;}
static const AudioAmpsIo io = {0, &bus, reset};

static void model(void)
{
    memset(&m, 0, sizeof m);
    const uint8_t addresses[4] = AUDIO_AMP_ADDRESSES;
    for (int i = 0; i < 4; ++i) {m.amp[i].address = addresses[i]; m.amp[i].present = 1; m.amp[i].devid = FS19XX_DEVID; defaults(&m.amp[i]);}
    m.fail_after = -1;
}

// One step of the live owner: at most one register transfer, none before its deadline.
static void step_once(AudioAmps *g, AudioAmpsTransition *t)
{
    if (m.now_us < t->step_us) {
        const unsigned before = m.transfers;
        m.now_us = t->step_us - 1;
        audio_amps_step(g, t, clock_us, 0);
        CHECK(m.transfers == before);
        ++m.now_us;
    }
    const unsigned before = m.transfers;
    const uint64_t at = m.now_us;
    audio_amps_step(g, t, clock_us, 0);
    CHECK(m.transfers == before + 1 && m.now_us - at == m.transfer_us);
}

static unsigned drive_transition(AudioAmps *g, AudioAmpsTransition *t)
{
    unsigned steps = 0;
    for (; t->phase; ++steps) {
        CHECK(steps < 160);
        step_once(g, t);
    }
    return steps;
}

static void live_group(AudioAmps *g, const uint8_t *fsm, unsigned bytes)
{
    model();
    audio_amps_init(g, &io);
    CHECK(audio_amps_probe(g) == 0xf && audio_amps_configure(g, fsm, bytes, 1) == AudioAmpsOk);
    CHECK(audio_amps_read(g) == 0);
    m.transfer_us = 740;   // the slowest write measured on piano (2026-12-23, before the bus had its strong pull)
}

// Down: powered down, muted, the blocks off and the OTP locked, whether by registers or by the reset line.
static void check_down(const AudioAmps *g)
{
    CHECK(!g->started);
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        CHECK(m.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
        CHECK(m.amp[i].reg[FS19XX_REG_SYSCTRL] == 0 && m.amp[i].reg[FS19XX_REG_OTPACC] == 0);
    }
}

static void live_transition(const uint8_t *fsm, unsigned bytes)
{
    // The start's registers in the reference's order (Linux fs19xx.c fs19xx_start_up).
    static const uint8_t order[] = {FS19XX_REG_I2SCTRL, FS19XX_REG_OTPACC, FS19XX_REG_PLLCTRL1, FS19XX_REG_PLLCTRL2, FS19XX_REG_PLLCTRL3,
                                    FS19XX_REG_OTPACC, FS19XX_REG_SYSCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_VOLCTRL};
    AudioAmps g;
    AudioAmpsTransition t;
    live_group(&g, fsm, bytes);
    const uint64_t bclk = m.now_us;
    const unsigned first = m.events;
    audio_amps_begin_start(&g, &t, 243, 243, bclk + AUDIO_AMPS_BCLK_SETTLE_US);
    CHECK(drive_transition(&g, &t) == 80 && t.transfers == 80);
    CHECK(!t.result && g.started == 0xf);
    CHECK(m.now_us - bclk == 5000 + 68 * 740 + 10001 + 3 * 740);    // 17 transfers per chip, then the last chip's dwell and TSCTRL
    CHECK(t.min_settle_us >= FS19XX_START_WAIT_US);
    unsigned at = first;
    uint64_t volume[AUDIO_AMPS] = {0};
    for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot)
        for (unsigned k = 0; k < sizeof order; ++k, ++at) {
            CHECK(m.ev[at].kind == 'W' && m.ev[at].slot == slot && m.ev[at].reg == order[k]);
            CHECK(m.ev[at].at - m.transfer_us - bclk >= AUDIO_AMPS_BCLK_SETTLE_US);
            volume[slot] = m.ev[at].at;
        }
    for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot, ++at) {
        const struct Event *e = &m.ev[at];
        CHECK(e->slot == slot && e->reg == FS19XX_REG_TSCTRL && (e->value & FS19XX_TSCTRL_TSEN));
        CHECK(e->at - 2 * m.transfer_us - volume[slot] >= FS19XX_START_WAIT_US);
        CHECK(m.amp[slot].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);   // muted all the way
    }
    CHECK(at == m.events);

    // Unmute and mute: a write and read-back per amplifier, in slot order.
    for (int mute = 0; mute <= 1; ++mute) {
        at = m.events;
        g.have_first = 1;
        if (mute) audio_amps_begin_mute(&g, &t);
        else audio_amps_begin_unmute(&g, &t);
        CHECK(!g.have_first && drive_transition(&g, &t) == 8 && !t.result && g.started == 0xf);
        for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot, ++at)
            CHECK(m.ev[at].slot == slot && m.ev[at].reg == FS19XX_REG_DACCTRL &&
                  m.ev[at].value == (mute ? FS19XX_DACCTRL_MUTE : FS19XX_DACCTRL_UNMUTE));
        CHECK(at == m.events);
    }

    const uint64_t stop = m.now_us;
    const unsigned first_stop = m.events;
    audio_amps_begin_stop(&g, &t);
    CHECK(drive_transition(&g, &t) == 24);
    CHECK(!t.result && g.released && m.now_us - stop == 35001 + 18 * 740 && t.min_settle_us >= FS19XX_STOP_WAIT_US);
    check_down(&g);
    for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot) {
        const struct Event *mute = &m.ev[first_stop + slot];
        const struct Event *pwdn = mute + AUDIO_AMPS;
        const struct Event *sys = pwdn + AUDIO_AMPS;
        CHECK(mute->slot == slot && mute->reg == FS19XX_REG_DACCTRL && mute->value == FS19XX_DACCTRL_MUTE);
        CHECK(pwdn->slot == slot && pwdn->reg == FS19XX_REG_PWRCTRL && pwdn->value == FS19XX_PWRCTRL_PWDN);
        CHECK(sys->slot == slot && sys->reg == FS19XX_REG_SYSCTRL && sys->value == 0);
        CHECK(sys->at - m.transfer_us - pwdn->at >= FS19XX_STOP_WAIT_US);
    }

    // Nothing started: no unmute, and a mute or a stop has nothing to do.
    audio_amps_begin_unmute(&g, &t);
    CHECK(!t.phase && t.result == AudioAmpsErrState);
    audio_amps_begin_mute(&g, &t);
    CHECK(!t.phase && !t.result);
    audio_amps_begin_stop(&g, &t);
    CHECK(!t.phase && !t.result);
}

// A stop that arrives after any transfer of a start: the group ends down with the OTP locked, no register but the relock comes between
// the mutes and the power-downs, and it starts again.
static void live_start_undone(const uint8_t *fsm, unsigned bytes)
{
    unsigned relocks = 0;
    for (unsigned at = 0; at < 80; ++at) {
        AudioAmps g;
        AudioAmpsTransition t;
        live_group(&g, fsm, bytes);
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us + AUDIO_AMPS_BCLK_SETTLE_US);
        for (unsigned k = 0; k < at; ++k) step_once(&g, &t);
        const unsigned amps = at >= 68 ? 4 : (at + 16) / 17;
        unsigned open = 0;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) open += g.amp[i].otp_open;
        CHECK(open <= 1);
        relocks += open;
        const unsigned first = m.events;
        audio_amps_begin_stop(&g, &t);
        CHECK(drive_transition(&g, &t) == 6 * amps + open && !t.result && g.released && !g.reset_errors);
        check_down(&g);
        for (unsigned i = 0; i < amps; ++i) CHECK(m.ev[first + i].reg == FS19XX_REG_DACCTRL);
        if (open) CHECK(m.ev[first + amps].reg == FS19XX_REG_OTPACC && m.ev[first + amps].value == 0);
        m.now_us += 1000;
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        CHECK(drive_transition(&g, &t) == 80 && !t.result && g.started == 0xf);
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(m.amp[i].reg[FS19XX_REG_OTPACC] == 0);
    }
    CHECK(relocks == 4 * 7);
}

// Every transfer of a start, a stop, a mute and an unmute not acknowledged `times` times in a row, then answered: sent again after 5 ms
// each time, nothing lost, and the chips see the same writes in the same order as without the misses (pad2 2026-12-26: one write of a
// live start missed once took the speaker for the boot).
static void live_misses(const uint8_t *fsm, unsigned bytes, unsigned times)
{
    static struct Event good[256];
    for (unsigned kind = 0; kind < 4; ++kind) {
        static const unsigned transfers[] = {80, 8, 8, 24};
        unsigned expected = 0;
        for (unsigned at = 0; at <= transfers[kind]; ++at) {   // the last pass (moved first below) misses nothing: the good sequence
            const unsigned miss = at ? at - 1 : transfers[kind];
            AudioAmps g;
            AudioAmpsTransition t;
            live_group(&g, fsm, bytes);
            audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
            if (kind) {drive_transition(&g, &t); CHECK(!t.result);}
            if (kind == 1) audio_amps_begin_unmute(&g, &t);
            if (kind == 2) audio_amps_begin_mute(&g, &t);
            if (kind == 3) audio_amps_begin_stop(&g, &t);
            const unsigned first = m.events;
            for (unsigned k = 0; k < miss; ++k) step_once(&g, &t);
            if (miss < transfers[kind]) {
                const unsigned slot = t.slot;
                for (unsigned k = 0; k < times; ++k) {
                    m.fail_once = 1;
                    m.fail_after = 0;
                    const uint64_t before = m.now_us;
                    step_once(&g, &t);
                    CHECK(t.phase && t.slot == slot && t.tries == k + 1 && (k == 0 || m.now_us - before >= 5000));
                }
                drive_transition(&g, &t);
                CHECK(t.transfers == transfers[kind] + times && audio_amps_retries(&g) == times);
            }
            CHECK(!t.phase && !t.result && !t.bad && !g.losses && g.configured == 0xf && g.started == (kind == 3 ? 0u : 0xfu));
            if (!at) {
                expected = m.events - first;
                memcpy(good, m.ev + first, expected * sizeof *good);
            }
            CHECK(m.events - first == expected);
            for (unsigned i = 0; i < expected; ++i)
                CHECK(m.ev[first + i].slot == good[i].slot && m.ev[first + i].reg == good[i].reg && m.ev[first + i].value == good[i].value);
        }
    }
}

// Exhaust one transfer's budget, including each verify and the post-dwell TS
// steps. Only this slot may be taken down or run through I2SCTRL again.
static void live_replays(const uint8_t *fsm, unsigned bytes)
{
    for (unsigned at = 0; at < 80; ++at) {
        AudioAmps g;
        AudioAmpsTransition t;
        live_group(&g, fsm, bytes);
        const unsigned first = m.events;
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        for (unsigned i = 0; i < at; ++i) step_once(&g, &t);
        const unsigned slot = t.slot;
        for (unsigned i = 0; i <= AUDIO_AMPS_RETRIES; ++i) {
            m.fail_once = 1;
            m.fail_after = 0;
            step_once(&g, &t);
        }
        CHECK(t.restart_phase && t.slot == slot);
        drive_transition(&g, &t);
        CHECK(!t.result && t.restarted == (1u << slot) && g.started == 15 && !g.losses);
        CHECK(t.min_settle_us >= FS19XX_START_WAIT_US && g.slot_recovered[slot] == 1);
        for (unsigned i = first; i < m.events; ++i) {
            CHECK(m.ev[i].kind == 'W');
            if (m.ev[i].reg == FS19XX_REG_PWRCTRL && m.ev[i].value == FS19XX_PWRCTRL_PWDN) CHECK(m.ev[i].slot == slot);
        }
        for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
            CHECK(g.slot_tries[s] == 2u + (s == slot) && !g.slot_failed[s] && !m.amp[s].reg[FS19XX_REG_OTPACC]);
            CHECK(g.amp[s].state == Fs19xxPlaying && g.amp[s].muted && (m.amp[s].reg[FS19XX_REG_TSCTRL] & FS19XX_TSCTRL_TSEN));
        }
    }
}

// An amplifier that goes silent at any transfer of a start, a mute, an unmute or a stop: its tries spent, it alone is in reset; the
// others are taken down in order; the next start plays on them; it comes back by its reset line once it answers.
static void live_losses(const uint8_t *fsm, unsigned bytes)
{
    for (unsigned at = 0; at < 80 + 8 + 8 + 24; ++at) {
        AudioAmps g;
        AudioAmpsTransition t;
        live_group(&g, fsm, bytes);
        const unsigned kind = at < 80 ? 0 : at < 88 ? 1 : at < 96 ? 2 : 3;
        const unsigned skip = kind == 0 ? at : kind == 1 ? at - 80 : kind == 2 ? at - 88 : at - 96;
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        if (kind) drive_transition(&g, &t);
        if (kind == 1) audio_amps_begin_unmute(&g, &t);
        if (kind == 2) audio_amps_begin_mute(&g, &t);
        if (kind == 3) audio_amps_begin_stop(&g, &t);
        for (unsigned k = 0; k < skip; ++k) step_once(&g, &t);
        const unsigned slot = t.slot, bit = 1u << slot;
        m.amp[slot].present = 0;
        const unsigned lost = m.events;
        drive_transition(&g, &t);
        CHECK(t.result == (kind ? AudioAmpsErrBus : AudioAmpsErrStart) && t.bad == bit && g.losses == 1 && audio_amps_retries(&g) == (kind ? 3u : 6u));
        CHECK(g.configured == (0xfu & ~bit) && !(g.started & bit) && !m.amp[slot].released && g.lost_slot == (int)slot);
        audio_amps_begin_stop(&g, &t);
        drive_transition(&g, &t);
        CHECK(!t.result && !g.started && !g.reset_errors);
        check_down(&g);
        for (unsigned i = lost; i < m.events; ++i) CHECK(m.ev[i].kind == 'R' ? m.ev[i].slot == slot && !m.ev[i].value : m.ev[i].slot != slot);
        // the next start: the three that answer, the lost one untouched and still in reset
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        CHECK(drive_transition(&g, &t) == 60 && !t.result && g.started == (0xfu & ~bit) && !m.amp[slot].released);
        audio_amps_begin_unmute(&g, &t);
        CHECK(drive_transition(&g, &t) == 6 && !t.result);
        AudioAmpsPoll poll = {0};
        unsigned reads = 0;
        int r;
        while (!(r = audio_amps_poll(&g, &poll))) ++reads;
        CHECK(r == 1 && reads == 17 && audio_amps_check(&g, 0) == 0);
        audio_amps_begin_stop(&g, &t);
        CHECK(drive_transition(&g, &t) == 18 && !t.result);
        // back
        g.now_ms = 10;
        CHECK(audio_amps_recover_due(&g, 0) == (int)slot && audio_amps_recover(&g, slot) == 0 && !m.amp[slot].released);
        CHECK(audio_amps_recover_due(&g, 0) == -1 && audio_amps_recover_wait(&g) == 2000 && m.notes == 0);
        m.amp[slot].present = 1;
        g.now_ms += 2000;
        CHECK(audio_amps_recover_due(&g, 0) == (int)slot && audio_amps_recover(&g, slot) == 1 && g.configured == 0xf);
        CHECK(g.attempts == 2 && g.recoveries == 1 && audio_amps_recover_due(&g, 1) == -1 && audio_amps_recover_wait(&g) == UINT32_MAX);
        check_down(&g);
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        CHECK(drive_transition(&g, &t) == 80 && !t.result && g.started == 0xf);
    }
}

// The tries of a dead amplifier over an hour, an electrical fault (never tried), and a reset line that fails.
static void recovery_schedule(const uint8_t *fsm, unsigned bytes)
{
    AudioAmps g;
    live_group(&g, fsm, bytes);
    m.transfer_us = 0;
    m.amp[1].present = 0;
    CHECK(!audio_amps_lose(&g, 1, 0) && g.configured == 0xd);
    unsigned tries = 0;
    uint32_t last = 0, gap = 0;
    for (g.now_ms = 0; g.now_ms < 3600000u; g.now_ms += 100) {
        const int slot = audio_amps_recover_due(&g, 0);
        if (slot < 0) continue;
        CHECK(slot == 1 && audio_amps_recover(&g, 1) == 0);
        if (tries) {CHECK(g.now_ms - last >= gap); gap = g.now_ms - last;}
        last = g.now_ms;
        ++tries;
        CHECK(audio_amps_recover_due(&g, 0) == -1 && audio_amps_recover_due(&g, 2) == 1);   // a fresh epoch bypasses backoff
    }
    CHECK(tries >= 55 && tries <= 65 && gap == 64000 && m.notes == 0 && g.attempts == tries && !g.recoveries);
    g.now_ms = last + 2000;
    CHECK(audio_amps_recover_due(&g, 0) == -1 && audio_amps_recover_due(&g, 2) == 1);   // a start does not wait for the slow timer
    m.amp[1].present = 1;
    CHECK(audio_amps_recover(&g, 1) == 1);
    g.now_ms += 1000;
    CHECK(!audio_amps_lose(&g, 1, 0) && audio_amps_recover_due(&g, 0) == -1);   // lost again at once: the wait goes on
    g.now_ms += 64000;
    CHECK(audio_amps_recover_due(&g, 0) == 1 && audio_amps_recover(&g, 1) == 1);
    g.now_ms += AUDIO_AMPS_STEADY_MS;
    CHECK(!audio_amps_lose(&g, 1, 0) && audio_amps_recover_due(&g, 0) == 1);    // steady for two minutes: at once again
    CHECK(audio_amps_recover(&g, 1) == 1);

    CHECK(!audio_amps_lose(&g, 3, 1) && g.fault == 0x8 && g.configured == 0x7 && !m.amp[3].released);
    const unsigned events = m.events;
    g.now_ms += 3600000u;
    CHECK(audio_amps_recover_due(&g, 1) == -1 && audio_amps_recover_wait(&g) == UINT32_MAX && !audio_amps_recover(&g, 3) && m.events == events);
    char line[400];
    g.boot = 0xf;
    audio_amps_text(&g, line, sizeof line);
    CHECK(strstr(line, "usable 0x7 lost 0x0 fault 0x8 boot tl:ok tr:ok bl:ok br:ok retries 0 losses 4 recoveries 3/"));
    CHECK(strstr(line, " last-loss Bottom Right at-ms ") && strstr(line, " reset-errors 0"));
    char tiny[8];
    audio_amps_text(&g, tiny, sizeof tiny);
    CHECK(!strcmp(tiny, "usable "));

    // the reset line of the amplifier that went silent fails too: every line is told, the stop says so, nothing is tried again
    AudioAmpsTransition t;
    live_group(&g, fsm, bytes);
    audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
    drive_transition(&g, &t);
    m.amp[2].present = 0;
    m.reset_dead = 1 << 2;
    audio_amps_begin_stop(&g, &t);
    drive_transition(&g, &t);
    CHECK(t.result == AudioAmpsErrBus && g.reset_errors && audio_amps_recover_due(&g, 1) == -1);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].released == (i == 2));
}

static void transient_reset(const uint8_t *fsm, unsigned bytes)
{
    AudioAmps g;
    AudioAmpsTransition t;
    live_group(&g, fsm, bytes);
    audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
    drive_transition(&g, &t);
    m.reset_once = 1;
    m.amp[0].present = 0;
    audio_amps_begin_stop(&g, &t);
    drive_transition(&g, &t);
    CHECK(g.reset_errors == 1 && !g.configured && !g.started);
    check_down(&g);
    CHECK(audio_amps_recover_wait(&g) == 0 && audio_amps_recover_due(&g, 0) == 0);
    CHECK(!audio_amps_recover(&g, 0) && !m.amp[0].released && g.reset_pending == 1);
    for (unsigned i = 1; i < 4; ++i) CHECK(audio_amps_recover(&g, i));
    CHECK(audio_amps_recover_wait(&g) == AUDIO_AMPS_AGAIN_MS && g.reset_pending == 1);
    CHECK(g.configured == 0xe && !audio_amps_lose(&g, 1, 0));
    g.now_ms += AUDIO_AMPS_AGAIN_MS;
    CHECK(audio_amps_recover(&g, 1) && g.configured == 0xe && g.reset_errors == 1);
    m.amp[0].present = 1;
    CHECK(audio_amps_recover(&g, 0) && g.configured == 0xf && fs19xx_status_down(&g.status[0]) && !g.reset_pending);
}

static int gain_slot(AudioAmps *g, unsigned slot, unsigned gain, unsigned cap)
{
    const int r = audio_amps_try_gain_slot(g, slot, gain, cap);
    if (r < 0) return r;
    CHECK(r == AudioAmpsVerify);
    return audio_amps_try_gain_slot(g, slot, gain, cap);
}

int main(void)
{
    static uint8_t fsm[4096];
    const unsigned fsm_bytes = sfsm_build(fsm, sizeof fsm, 0);
    AudioAmps g;
    CHECK(audio_amp_address(0) == 0x35 && audio_amp_address(1) == 0x37 && audio_amp_address(2) == 0x34 && audio_amp_address(3) == 0x36);
    CHECK(!strcmp(audio_amp_name(3), "Bottom Right") && audio_amp_address(4) == 0);

    // the reset sequence: all four held low, 10 ms, all four released, 5 ms, then the probes
    model();
    audio_amps_init(&g, &io);
    CHECK(audio_amps_probe(&g) == 0xf && g.released);
    for (int i = 0; i < 4; ++i) CHECK(m.ev[i].kind == 'R' && m.ev[i].slot == i && m.ev[i].value == 0 && m.ev[i].at == 0);
    for (int i = 4; i < 8; ++i) CHECK(m.ev[i].kind == 'R' && m.ev[i].value == 1 && m.ev[i].at == 10000);
    CHECK(g.amp[0].devid == FS19XX_DEVID && g.amp[3].state == Fs19xxIdentified);
    // starting before configuring is refused, nothing written
    const unsigned before = m.events;
    CHECK(audio_amps_start(&g, 160) == AudioAmpsErrState && m.events == before);

    // each stands alone: one silent, one foreign; the other two are configured, those two held in reset
    model();
    m.amp[1].present = 0;
    m.amp[3].devid = 0x1700;
    audio_amps_init(&g, &io);
    CHECK(audio_amps_probe(&g) == 0x5 && g.probe[1] == Fs19xxErrTimeout && g.probe[3] == Fs19xxErrId);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsErrMissing && g.present == 0x5 && g.configured == 0x5 && g.losses == 2);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].released == !(i & 1));

    // the preset refused: not the stock file without "any"; nothing configured, all held
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 0) == AudioAmpsErrPreset && g.preset == AudioPresetNotStock && !g.configured);
    for (int i = 0; i < 4; ++i) CHECK(!m.amp[i].released);
    // no block for an amplifier: an address the container lacks
    model();
    m.amp[2].address = 0x34;
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    static uint8_t three[4096];
    memcpy(three, fsm, sizeof three);
    three[28 + 4 * 0 + 2] = 7;   // the first descriptor (0x34's block) of another kind
    sfsm_put16(three + 24, fsm_crc16(three + 26, fsm_bytes - 26));
    CHECK(audio_amps_configure(&g, three, fsm_bytes, 1) == AudioAmpsErrBlock && g.find[2] == FsmNoBlock && g.configured == 0xb);
    CHECK(!m.amp[2].released);
    // the bus gone while configuring: what is not configured is held
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    m.fail_after = 40;
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsErrConfigure && g.configured != 0xf);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].released == (int)(g.configured >> i & 1u));

    // the happy path: configured, all down, started muted at a gain capped to 160, unmuted, checked, off (mutes first), held
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk && g.configured == 0xf);
    CHECK(audio_amps_read(&g) == 0 && audio_amps_all_down(&g));
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && (m.amp[i].reg[FS19XX_REG_PWRCTRL] & 1));
    CHECK(audio_amps_start(&g, 200) == AudioAmpsOk && g.started == 0xf);
    for (int i = 0; i < 4; ++i) {
        CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == AUDIO_AMPS_TEST_GAIN && m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
        CHECK(!(m.amp[i].reg[FS19XX_REG_PWRCTRL] & 1));
    }
    CHECK(audio_amps_read(&g) == 0 && !audio_amps_all_down(&g));
    CHECK(audio_amps_check(&g, 0) == 0xf);   // muted, the DACs do not run: not "playing" (the session checks only after the unmute)
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE);
    CHECK(audio_amps_read(&g) == 0 && !g.have_first && audio_amps_check(&g, 0) == 0 && g.have_first);
    m.amp[1].reg[FS19XX_REG_STATUS] |= 0x0100;   // OTWDS on the top right one
    unsigned electrical = 0;
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g, &electrical) == 0x2 && electrical == 0x2);
    const unsigned at = m.events;
    CHECK(audio_amps_off(&g) == 0 && !g.started);
    for (unsigned i = 0; i < 4; ++i) CHECK(m.ev[at + i].kind == 'W' && m.ev[at + i].reg == FS19XX_REG_DACCTRL && m.ev[at + i].value == FS19XX_DACCTRL_MUTE);
    for (unsigned i = at + 4; i < m.events; ++i) CHECK(m.ev[i].reg != FS19XX_REG_DACCTRL || m.ev[i].value == FS19XX_DACCTRL_MUTE);
    for (int i = 0; i < 4; ++i) CHECK((m.amp[i].reg[FS19XX_REG_PWRCTRL] & 1) && m.amp[i].reg[FS19XX_REG_SYSCTRL] == 0);
    audio_amps_hold(&g);
    for (int i = 0; i < 4; ++i) CHECK(!m.amp[i].released);
    CHECK(!g.present && !g.configured && audio_amps_start(&g, 160) == AudioAmpsErrState);
    // a failed start (the bus gone mid-way): every amplifier shut down again
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk);
    CHECK(audio_amps_read(&g) == 0);   // read back first: a start needs it
    m.fail_after = 20;
    CHECK(audio_amps_start(&g, 160) == AudioAmpsErrStart && !g.started);
    m.fail_after = -1;
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
    // levels 8-10: the playing gain at most the cap asked for and never above the core's hard limit 243; muted and unmuted while powered;
    // off and started again without a new configuration (the reset lines stay released)
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk);
    CHECK(audio_amps_read(&g) == 0);
    CHECK(audio_amps_start_capped(&g, 255, UINT32_MAX) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == FS19XX_GAIN_HARD_LIMIT && m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    for (unsigned s = 0; s < 4; ++s) CHECK(gain_slot(&g, s, 192, 231) == AudioAmpsOk);
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g, 0) == 0);
    for (unsigned s = 0; s < 4; ++s) {
        CHECK(g.amp[s].gain == 192 && g.status[s].volctrl == 0xc0c0);
        const unsigned writes = m.events;
        CHECK(gain_slot(&g, s, UINT32_MAX, 231) == AudioAmpsOk);   // the caller's cap (passthrough): 231
        CHECK(m.events == writes + 1 && g.amp[s].gain == 231 && m.amp[s].reg[FS19XX_REG_VOLCTRL] == 0xe7c0);
    }
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g, 0) == 0);   // active 231 is healthy
    for (unsigned s = 0; s < 4; ++s) {   // no cap from the caller: the core's hard limit 243 (protected), healthy too
        CHECK(gain_slot(&g, s, UINT32_MAX, UINT32_MAX) == AudioAmpsOk);
        CHECK(g.amp[s].gain == 243 && m.amp[s].reg[FS19XX_REG_VOLCTRL] == 0xf3c0);
    }
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g, 0) == 0);
    for (unsigned s = 0; s < 4; ++s) CHECK(gain_slot(&g, s, 231, 231) == AudioAmpsOk);
    CHECK(gain_slot(&g, 4, 231, 231) == AudioAmpsErrState);
    m.transfer_us = 0;
    AudioAmpsTransition boot;
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    audio_amps_begin_mute(&g, &boot);
    CHECK(drive_transition(&g, &boot) == 8 && !boot.result);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && !(m.amp[i].reg[FS19XX_REG_PWRCTRL] & 1));
    CHECK(!g.have_first && audio_amps_unmute(&g) == AudioAmpsOk && audio_amps_off(&g) == 0 && !g.started && g.configured == 0xf);
    CHECK(audio_amps_start_capped(&g, 176, 192) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == 176 && m.amp[i].released);
    CHECK(audio_amps_off(&g) == 0 && audio_amps_start_capped(&g, 176, 160) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == 160);
    for (unsigned s = 0; s < 4; ++s) {
        CHECK(gain_slot(&g, s, 231, 160) == AudioAmpsOk);
        CHECK(g.amp[s].gain == 160);
    }
    // A single failed runtime write: all four DACs muted before any power-down, all four off.
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    const unsigned fail_at = m.events;
    m.fail_after = 0; m.fail_once = 1;
    CHECK(gain_slot(&g, 2, 231, 231) == AudioAmpsErrBus && g.started == 0xf);
    AudioAmpsTransition gain_stop;
    audio_amps_begin_stop(&g, &gain_stop);
    drive_transition(&g, &gain_stop);
    CHECK(!gain_stop.result && !g.started);
    for (unsigned s = 0; s < 4; ++s) {
        CHECK(m.ev[fail_at + s].slot == s && m.ev[fail_at + s].reg == FS19XX_REG_DACCTRL && m.ev[fail_at + s].value == FS19XX_DACCTRL_MUTE);
        CHECK(m.amp[s].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(m.amp[s].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && m.amp[s].reg[FS19XX_REG_SYSCTRL] == 0);
    }
    audio_amps_hold(&g);
    CHECK(audio_amps_start_capped(&g, 160, 160) == AudioAmpsErrState);

    // level 5's read-back on a slot whose I2C interface is gone (wedged: nothing answers it, and a soft reset over I2C cannot reach
    // it): the slot is brought up again on its OWN reset line (asserted 10 ms, released, 5 ms: the group's probe timings), probed,
    // configured once more and read: the group passes, all four down and released, and the slot starts with the others
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk);
    m.amp[2].wedged = 1;
    const unsigned wedged = m.events, notes = m.notes;
    CHECK(audio_amps_read(&g) == 0 && audio_amps_all_down(&g) && g.configured == 0xf && g.released && g.amp[2].state == Fs19xxReady);
    CHECK(m.ev[wedged].kind == 'R' && m.ev[wedged].slot == 2 && m.ev[wedged].value == 0);
    CHECK(m.ev[wedged + 1].kind == 'R' && m.ev[wedged + 1].slot == 2 && m.ev[wedged + 1].value == 1);
    CHECK(m.ev[wedged + 1].at - m.ev[wedged].at == FS19XX_RESET_HOLD_US && !m.amp[2].wedged);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].released);   // the other three lines were not touched
    unsigned lines = 0, others = 0;
    for (unsigned i = wedged; i < m.events; ++i) {   // its line alone, once: then this slot's configure again and nothing of the others
        if (m.ev[i].kind == 'R') lines++;
        else others += m.ev[i].slot != 2;
    }
    CHECK(lines == 2 && others == 0);
    CHECK(m.notes == notes + 19);   // the first reading's six budgets, one line per retry, and the budget's own: logged through the bus's note
    CHECK(audio_amps_start(&g, 160) == AudioAmpsOk && g.started == 0xf);
    audio_amps_hold(&g);

    // a start before the read-back: refused (the amplifiers are still unchecked), nothing powered up; the amplifier asked first
    // is Failed until the next level 5, and all four are left down
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk);
    CHECK(audio_amps_start(&g, 160) == AudioAmpsErrStart && !g.started && g.amp[0].state == Fs19xxFailed);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
    // the stepped start refuses the same way: the transition fails at its first step, nothing written
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsOk);
    const unsigned quiet = m.events;
    AudioAmpsTransition t;
    audio_amps_begin_start(&g, &t, 160, 160, m.now_us);
    CHECK(t.phase == AudioAmpsStart);
    audio_amps_step(&g, &t, clock_us, 0);
    CHECK(t.result == AudioAmpsErrStart && t.phase == AudioAmpsIdle && m.events == quiet + 1);
    CHECK(m.ev[quiet].kind == 'R' && m.ev[quiet].slot == 0 && !m.ev[quiet].value && g.configured == 0xe);   // lost: held in reset
    CHECK(m.long_notes == 0);
    live_transition(fsm, fsm_bytes);
    live_start_undone(fsm, fsm_bytes);
    for (unsigned times = 1; times <= AUDIO_AMPS_RETRIES; ++times) live_misses(fsm, fsm_bytes, times);
    live_replays(fsm, fsm_bytes);
    live_losses(fsm, fsm_bytes);
    recovery_schedule(fsm, fsm_bytes);
    transient_reset(fsm, fsm_bytes);
    printf("PASS amps: %u checks\n", checks);
    return 0;
}
