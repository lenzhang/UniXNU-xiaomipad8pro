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
    unsigned events, dones, notes, long_notes;   // notes: the owner's retry lines; long_notes: 200 bytes or more
    uint64_t now_us;
    int fail_after;   // transfers after this many fail (-1 none)
    int fail_once;
    unsigned transfers;
    unsigned transfer_us;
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
static void done(void *owner) {(void)owner; m.dones++;}
static const AudioAmpsIo io = {0, &bus, reset, done};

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
        CHECK(steps < 64);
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
    const unsigned first = m.events, dones = m.dones;
    audio_amps_begin_start(&g, &t, 243, 243, bclk + AUDIO_AMPS_BCLK_SETTLE_US);
    CHECK(drive_transition(&g, &t) == 48 && t.transfers == 48);
    CHECK(!t.result && g.started == 0xf && m.dones == dones + 1);   // the bus given back once, at the end
    CHECK(m.now_us - bclk == 5000 + 40 * 740 + 10001 + 2 * 740);    // the tablet's 47 ms at 740 us a transfer: the bus has to be faster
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

    // Unmute and mute: a transfer per amplifier, in slot order.
    for (int mute = 0; mute <= 1; ++mute) {
        at = m.events;
        g.have_first = 1;
        if (mute) audio_amps_begin_mute(&g, &t);
        else audio_amps_begin_unmute(&g, &t);
        CHECK(!g.have_first && drive_transition(&g, &t) == 4 && !t.result && g.started == 0xf);
        for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot, ++at)
            CHECK(m.ev[at].slot == slot && m.ev[at].reg == FS19XX_REG_DACCTRL &&
                  m.ev[at].value == (mute ? FS19XX_DACCTRL_MUTE : FS19XX_DACCTRL_UNMUTE));
        CHECK(at == m.events);
    }

    const uint64_t stop = m.now_us;
    const unsigned first_stop = m.events;
    audio_amps_begin_stop(&g, &t);
    CHECK(drive_transition(&g, &t) == 12);
    CHECK(!t.result && g.released && m.now_us - stop < 45000 && t.min_settle_us >= FS19XX_STOP_WAIT_US);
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

// A stop that arrives after any transfer of a start, and a transfer of the start that is not acknowledged at any place (fail): the
// group ends down with the OTP locked, no register but the relock comes between the mutes and the power-downs, and it starts again.
static void live_start_undone(const uint8_t *fsm, unsigned bytes, int fail)
{
    unsigned relocks = 0;
    for (unsigned at = 0; at < 48; ++at) {
        AudioAmps g;
        AudioAmpsTransition t;
        live_group(&g, fsm, bytes);
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us + AUDIO_AMPS_BCLK_SETTLE_US);
        for (unsigned k = 0; k < at; ++k) step_once(&g, &t);
        if (fail) {
            m.fail_once = 1;
            m.fail_after = 0;
            step_once(&g, &t);
            CHECK(t.result == AudioAmpsErrStart && !t.phase && m.fail_after == -1);
        }
        const unsigned touched = at + (fail ? 1u : 0u);
        const unsigned amps = touched >= 40 ? 4 : (touched + 9) / 10;
        unsigned open = 0;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) open += g.amp[i].otp_open;
        CHECK(open <= 1);
        relocks += open;
        const unsigned first = m.events;
        audio_amps_begin_stop(&g, &t);
        CHECK(drive_transition(&g, &t) == 3 * amps + open && !t.result && g.released && !g.reset_errors);
        check_down(&g);
        for (unsigned i = 0; i < amps; ++i) CHECK(m.ev[first + i].reg == FS19XX_REG_DACCTRL);
        if (open) CHECK(m.ev[first + amps].reg == FS19XX_REG_OTPACC && m.ev[first + amps].value == 0);
        m.now_us += 1000;
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        CHECK(drive_transition(&g, &t) == 48 && !t.result && g.started == 0xf);
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(m.amp[i].reg[FS19XX_REG_OTPACC] == 0);
    }
    CHECK(relocks == 4 * (fail ? 5 : 4));   // the unlock itself may have landed although it was not acknowledged
}

// Any transfer of a stop, a mute or an unmute not acknowledged. The stop ends in reset; the others are followed by a stop.
static void live_down_failures(const uint8_t *fsm, unsigned bytes)
{
    for (unsigned at = 0; at < 13 + 8; ++at) {
        AudioAmps g;
        AudioAmpsTransition t;
        live_group(&g, fsm, bytes);
        audio_amps_begin_start(&g, &t, 231, 231, m.now_us);
        if (at == 12) for (unsigned k = 0; k < 4; ++k) step_once(&g, &t);   // the relock of a cancelled start
        else drive_transition(&g, &t);
        const unsigned first = m.events, mutes = at >= 13;
        if (!mutes) audio_amps_begin_stop(&g, &t);
        else if (at < 17) audio_amps_begin_unmute(&g, &t);
        else audio_amps_begin_mute(&g, &t);
        const unsigned skip = at == 12 ? 1 : mutes ? (at - 13) % 4 : at;
        for (unsigned k = 0; k < skip; ++k) step_once(&g, &t);
        const unsigned slot = t.slot;
        m.fail_once = 1;
        m.fail_after = 0;
        step_once(&g, &t);
        CHECK(m.fail_after == -1);
        if (mutes) {
            CHECK(!t.phase && t.result == AudioAmpsErrBus && g.started == 0xf && g.released);
            audio_amps_begin_stop(&g, &t);
            drive_transition(&g, &t);
            CHECK(!t.result && g.released);
        } else {
            if (at < 4) CHECK(!t.phase);   // a mute that is not acknowledged: reset at once
            drive_transition(&g, &t);
            CHECK(t.result == AudioAmpsErrBus && !g.released && !g.present && g.off_errors == 1);
            if (at < 8)   // SYSCTRL never cleared on a chip that did not acknowledge its mute or its power-down
                for (unsigned i = first; i < m.events; ++i)
                    CHECK(m.ev[i].kind == 'R' || m.ev[i].slot != slot || m.ev[i].reg != FS19XX_REG_SYSCTRL);
        }
        check_down(&g);
    }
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
    CHECK(audio_amps_probe(&g) == 0xf && g.released && m.dones == 1);
    for (int i = 0; i < 4; ++i) CHECK(m.ev[i].kind == 'R' && m.ev[i].slot == i && m.ev[i].value == 0 && m.ev[i].at == 0);
    for (int i = 4; i < 8; ++i) CHECK(m.ev[i].kind == 'R' && m.ev[i].value == 1 && m.ev[i].at == 10000);
    CHECK(g.amp[0].devid == FS19XX_DEVID && g.amp[3].state == Fs19xxIdentified);
    // starting before configuring is refused, nothing written
    const unsigned before = m.events;
    CHECK(audio_amps_start(&g, 160) == AudioAmpsErrState && m.events == before);

    // all four or none: one silent, one foreign
    model();
    m.amp[1].present = 0;
    m.amp[3].devid = 0x1700;
    audio_amps_init(&g, &io);
    CHECK(audio_amps_probe(&g) == 0x5 && g.probe[1] == Fs19xxErrTimeout && g.probe[3] == Fs19xxErrId);
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsErrMissing && !g.present && !g.released);
    for (int i = 0; i < 4; ++i) CHECK(!m.amp[i].released);   // held in reset again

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
    CHECK(audio_amps_configure(&g, three, fsm_bytes, 1) == AudioAmpsErrBlock && g.find[2] == FsmNoBlock);
    // a bus error while configuring the third: all four shut down and held
    model();
    audio_amps_init(&g, &io);
    audio_amps_probe(&g);
    m.fail_after = 40;
    CHECK(audio_amps_configure(&g, fsm, fsm_bytes, 1) == AudioAmpsErrConfigure && !g.configured && !g.released);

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
    CHECK(audio_amps_check(&g) == 0xf);   // muted, the DACs do not run: not "playing" (the session checks only after the unmute)
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE);
    CHECK(audio_amps_read(&g) == 0 && g.have_first && audio_amps_check(&g) == 0);
    m.amp[1].reg[FS19XX_REG_STATUS] |= 0x0100;   // OTWDS on the top right one
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g) == 0x2);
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
    for (unsigned s = 0; s < 4; ++s) CHECK(audio_amps_try_gain_slot(&g, s, 192, 231) == AudioAmpsOk);
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g) == 0);
    for (unsigned s = 0; s < 4; ++s) {
        CHECK(g.amp[s].gain == 192 && g.status[s].volctrl == 0xc0c0);
        const unsigned writes = m.events;
        CHECK(audio_amps_try_gain_slot(&g, s, UINT32_MAX, 231) == AudioAmpsOk);   // the caller's cap (passthrough): 231
        CHECK(m.events == writes + 1 && g.amp[s].gain == 231 && m.amp[s].reg[FS19XX_REG_VOLCTRL] == 0xe7c0);
    }
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g) == 0);   // active 231 is healthy
    for (unsigned s = 0; s < 4; ++s) {   // no cap from the caller: the core's hard limit 243 (protected), healthy too
        CHECK(audio_amps_try_gain_slot(&g, s, UINT32_MAX, UINT32_MAX) == AudioAmpsOk);
        CHECK(g.amp[s].gain == 243 && m.amp[s].reg[FS19XX_REG_VOLCTRL] == 0xf3c0);
    }
    CHECK(audio_amps_read(&g) == 0 && audio_amps_check(&g) == 0);
    for (unsigned s = 0; s < 4; ++s) CHECK(audio_amps_try_gain_slot(&g, s, 231, 231) == AudioAmpsOk);
    CHECK(audio_amps_try_gain_slot(&g, 4, 231, 231) == AudioAmpsErrState);
    m.transfer_us = 0;
    AudioAmpsTransition boot;
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    audio_amps_begin_mute(&g, &boot);
    CHECK(drive_transition(&g, &boot) == 4 && !boot.result);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && !(m.amp[i].reg[FS19XX_REG_PWRCTRL] & 1));
    CHECK(!g.have_first && audio_amps_unmute(&g) == AudioAmpsOk && audio_amps_off(&g) == 0 && !g.started && g.configured == 0xf);
    CHECK(audio_amps_start_capped(&g, 176, 192) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == 176 && m.amp[i].released);
    CHECK(audio_amps_off(&g) == 0 && audio_amps_start_capped(&g, 176, 160) == AudioAmpsOk);
    for (int i = 0; i < 4; ++i) CHECK(m.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == 160);
    for (unsigned s = 0; s < 4; ++s) {
        CHECK(audio_amps_try_gain_slot(&g, s, 231, 160) == AudioAmpsOk);
        CHECK(g.amp[s].gain == 160);
    }
    // A single failed runtime write: all four DACs muted before any power-down, all four off.
    CHECK(audio_amps_unmute(&g) == AudioAmpsOk);
    const unsigned fail_at = m.events;
    m.fail_after = 0; m.fail_once = 1;
    CHECK(audio_amps_try_gain_slot(&g, 2, 231, 231) == AudioAmpsErrBus && g.started == 0xf);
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
    CHECK(t.result == AudioAmpsErrStart && t.phase == AudioAmpsIdle && g.amp[0].state == Fs19xxFailed && m.events == quiet);
    CHECK(m.long_notes == 0);
    live_transition(fsm, fsm_bytes);
    live_start_undone(fsm, fsm_bytes, 0);
    live_start_undone(fsm, fsm_bytes, 1);
    live_down_failures(fsm, fsm_bytes);
    printf("PASS amps: %u checks\n", checks);
    return 0;
}
