/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The four amplifiers as a group: see AudioAmps.h. */
#include "AudioAmps.h"
#include "AudioSha256.h"
#include "PianoFwSets.h"

static const uint8_t kAddress[AUDIO_AMPS] = AUDIO_AMP_ADDRESSES;
static const char *const kName[AUDIO_AMPS] = {"Top Left", "Top Right", "Bottom Left", "Bottom Right"};

const char *audio_amp_name(unsigned slot) {return slot < AUDIO_AMPS ? kName[slot] : "?";}
uint8_t audio_amp_address(unsigned slot) {return slot < AUDIO_AMPS ? kAddress[slot] : 0;}

static void sleep_ms(AudioAmps *g, uint32_t ms) {if (g->io.bus->sleep_us) g->io.bus->sleep_us(g->io.bus->context, ms * 1000u);}
static void done(AudioAmps *g) {if (g->io.done) g->io.done(g->io.owner);}
static int reset_line(AudioAmps *g, unsigned slot, int release)
{
    const int r = g->io.reset ? g->io.reset(g->io.owner, slot, release) : -1;
    if (r) g->reset_errors++;
    return r;
}

static void hold_reset(AudioAmps *g)
{
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) reset_line(g, s, 0);
    g->released = 0;
    g->present = g->configured = g->started = 0;
}

void audio_amps_init(AudioAmps *g, const AudioAmpsIo *io)
{
    for (unsigned i = 0; i < sizeof *g; ++i) ((uint8_t *)g)[i] = 0;
    g->io = *io;
    g->preset = AudioPresetMissing;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        fs19xx_init_amp(&g->amp[s], g->io.bus, kAddress[s]);
        g->probe[s] = g->find[s] = g->config[s] = 1;   /* not tried */
    }
}

/* The preset last checked was taken because a known set pins it, not because it is the stock file this build pins
 * (piano-fwset, firmware/known-sets/README.md): the caller says so once, loudly, naming the file and the set. Every
 * audio_preset_check starts by clearing it; the stock file, a file taken with piano-audio-preset-any=1 (the owner asked
 * for it, so nothing needs saying) and every refusal leave it 0. */
static int gPresetKnownSet;

int audio_preset_known_set(void) {return gPresetKnownSet;}

int audio_preset_check(const uint8_t *data, uint32_t size, int any, int *fsm_error, int *stock)
{
    int st = 0, fe = FsmOk;
    int r = AudioPresetOk;
    gPresetKnownSet = 0;
    if (!data || !size) r = AudioPresetMissing;
    else if (size > AUDIO_PRESET_MAX_BYTES) r = AudioPresetTooBig;
    else {
        st = audio_preset_is_stock(data, size);
        fe = fsm_check(data, size, 0);
        if (fe != FsmOk) r = AudioPresetBadContainer;
        else if (!st && !any) {
            /* Not the file this build pins and the owner said nothing: the active known set's own row for it decides,
             * the way every driver consults the set when its pin misses. A digest no set carries stays refused. */
            uint8_t digest[32];
            audio_sha256(data, size, digest);
            if (piano_fwset_match(piano_fwset_active(), "fs19xx.fsm", size, digest)) gPresetKnownSet = 1;
            else r = AudioPresetNotStock;
        }
    }
    if (fsm_error) *fsm_error = fe;
    if (stock) *stock = st;
    return r;
}

const char *audio_preset_error(int error)
{
    switch (error) {
    case AudioPresetOk: return "ok";
    case AudioPresetMissing: return "no preset";
    case AudioPresetTooBig: return "larger than 64 KiB";
    case AudioPresetNotStock: return "not the stock fs19xx.fsm (size or SHA-256 differ; piano-audio-preset-any=1 takes it)";
    case AudioPresetBadContainer: return "not a valid fs19xx.fsm container";
    default: return "?";
    }
}

const char *audio_amps_error(int error)
{
    switch (error) {
    case AudioAmpsOk: return "ok";
    case AudioAmpsErrMissing: return "not all four amplifiers answered";
    case AudioAmpsErrPreset: return "the preset was refused";
    case AudioAmpsErrBlock: return "the preset has no usable block for an amplifier";
    case AudioAmpsErrConfigure: return "configuring an amplifier failed";
    case AudioAmpsErrState: return "the amplifiers are not in the state this needs";
    case AudioAmpsErrStart: return "starting an amplifier failed";
    case AudioAmpsErrBus: return "a bus error";
    default: return "?";
    }
}

unsigned audio_amps_probe(AudioAmps *g)
{
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) reset_line(g, s, 0);
    sleep_ms(g, FS19XX_RESET_HOLD_US / 1000u);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) reset_line(g, s, 1);
    g->released = 1;
    sleep_ms(g, FS19XX_RESET_SETTLE_US / 1000u);
    g->present = g->configured = g->started = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        fs19xx_init_amp(&g->amp[s], g->io.bus, kAddress[s]);
        g->probe[s] = fs19xx_probe(&g->amp[s]);
        if (!g->probe[s]) g->present |= 1u << s;
    }
    done(g);
    return g->present;
}

int audio_amps_configure(AudioAmps *g, const uint8_t *preset, uint32_t size, int any)
{
    g->preset_bytes = size;
    g->preset = audio_preset_check(preset, size, any, &g->preset_fsm, &g->stock);
    int r = AudioAmpsOk;
    if (g->present != (1u << AUDIO_AMPS) - 1u) r = AudioAmpsErrMissing;
    else if (g->preset != AudioPresetOk) r = AudioAmpsErrPreset;
    Fs19xxPreset blocks[AUDIO_AMPS];
    for (unsigned s = 0; !r && s < AUDIO_AMPS; ++s) {
        g->find[s] = fsm_find(preset, size, kAddress[s], g->amp[s].devid, &blocks[s]);
        if (g->find[s] != FsmOk) r = AudioAmpsErrBlock;
    }
    for (unsigned s = 0; !r && s < AUDIO_AMPS; ++s) {
        g->config[s] = fs19xx_configure(&g->amp[s], &blocks[s]);
        if (g->config[s]) r = AudioAmpsErrConfigure;
        else g->configured |= 1u << s;
    }
    done(g);
    if (r) audio_amps_hold(g);
    return r;
}

unsigned audio_amps_read(AudioAmps *g)
{
    unsigned failed = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(g->present >> s & 1u)) {g->status[s].ok = 0; continue;}
        if (fs19xx_read_status(&g->amp[s], &g->status[s])) failed |= 1u << s;
    }
    if (g->started && !g->have_first && !failed) {
        for (unsigned s = 0; s < AUDIO_AMPS; ++s) g->first[s] = g->status[s];
        g->have_first = 1;
    }
    done(g);
    return failed;
}

int audio_amps_poll(AudioAmps *g, AudioAmpsPoll *p)
{
    if (p->failed || p->next >= AUDIO_AMPS * FS19XX_STATUS_FIELDS) return -1;
    const unsigned slot = p->next / FS19XX_STATUS_FIELDS;
    const unsigned field = p->next % FS19XX_STATUS_FIELDS;
    if (!(g->present >> slot & 1u)) {
        p->failed |= 1u << slot;
        done(g);
        return -1;
    }
    if (fs19xx_read_status_field(&g->amp[slot], &p->status[slot], field)) {
        p->bus_slot = slot;
        p->bus_field = field;
        done(g);
        return AUDIO_AMPS_POLL_BUS;
    }
    done(g);
    if (++p->next != AUDIO_AMPS * FS19XX_STATUS_FIELDS) return 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        p->status[s].ok = 1;
        g->status[s] = p->status[s];
        if (g->started && !g->have_first) g->first[s] = p->status[s];
    }
    if (g->started) g->have_first = 1;
    return 1;
}

int audio_amps_all_down(const AudioAmps *g)
{
    if (!g->configured) return 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if ((g->configured >> s & 1u) && !fs19xx_status_down(&g->status[s])) return 0;
    return 1;
}

int audio_amps_start(AudioAmps *g, unsigned gain) {return audio_amps_start_capped(g, gain, AUDIO_AMPS_TEST_GAIN);}

int audio_amps_start_capped(AudioAmps *g, unsigned gain, unsigned cap)
{
    if (g->configured != (1u << AUDIO_AMPS) - 1u || g->started) return AudioAmpsErrState;
    if (cap > FS19XX_GAIN_HARD_LIMIT) cap = FS19XX_GAIN_HARD_LIMIT;
    if (gain > cap) gain = cap;
    g->have_first = 0;
    int r = AudioAmpsOk;
    for (unsigned s = 0; !r && s < AUDIO_AMPS; ++s) {
        if (fs19xx_start(&g->amp[s], 48000, 6144000, gain, 1)) r = AudioAmpsErrStart;
        else g->started |= 1u << s;
    }
    done(g);
    if (r) {audio_amps_off(g); return r;}
    return AudioAmpsOk;
}

void audio_amps_begin_start(AudioAmps *g, AudioAmpsTransition *t, unsigned gain, unsigned cap, uint64_t bclk_ready_us)
{
    *t = (AudioAmpsTransition){0};
    if (g->configured != (1u << AUDIO_AMPS) - 1u || g->started) {
        t->result = AudioAmpsErrState;
        return;
    }
    g->have_first = 0;
    t->gain = fs19xx_gain_clamp(gain > cap ? cap : gain);
    t->step_us = bclk_ready_us;
    t->phase = AudioAmpsStart;
}

/* Whether the transition's phase has a register to write on its slot. */
static int slot_has_work(const AudioAmps *g, const AudioAmpsTransition *t)
{
    switch (t->phase) {
    case AudioAmpsStart:
    case AudioAmpsStartFinish: return 1;
    case AudioAmpsStopRelock: return (g->started >> t->slot & 1u) && g->amp[t->slot].otp_open;
    /* SYSCTRL may only clear after that chip acknowledged PWDN and discharged. */
    case AudioAmpsStopFinish: return t->ready_us[t->slot] != 0;
    default: return g->started >> t->slot & 1u;
    }
}

static void transition_end(AudioAmps *g, AudioAmpsTransition *t, int result)
{
    t->result = result;
    t->phase = AudioAmpsIdle;
    done(g);
}

/* On to the next slot with work, through the phases that have none. The bus is given back at the end, not after each transfer: its
 * lines stay on their pull-ups while the transition is under way. */
static void transition_next(AudioAmps *g, AudioAmpsTransition *t)
{
    for (;;) {
        while (t->slot < AUDIO_AMPS && !slot_has_work(g, t)) ++t->slot;
        if (t->slot < AUDIO_AMPS) break;
        t->slot = 0;
        switch (t->phase) {
        case AudioAmpsStart: t->phase = AudioAmpsStartFinish; break;
        case AudioAmpsStopMute: t->phase = AudioAmpsStopRelock; break;
        case AudioAmpsStopRelock: t->phase = AudioAmpsStopBegin; break;
        case AudioAmpsStopBegin: t->phase = AudioAmpsStopFinish; break;
        case AudioAmpsStopFinish:
            if (t->bad) {
                g->off_errors++;
                hold_reset(g);
            }
            g->started = 0;
            g->have_first = 0;
            transition_end(g, t, t->bad ? AudioAmpsErrBus : AudioAmpsOk);
            return;
        default:
            transition_end(g, t, AudioAmpsOk);
            return;
        }
    }
    t->step_us = t->phase == AudioAmpsStartFinish || t->phase == AudioAmpsStopFinish ? t->ready_us[t->slot] : 0;
}

static void begin_group(AudioAmps *g, AudioAmpsTransition *t, unsigned phase)
{
    *t = (AudioAmpsTransition){0};
    if (!g->started) return;
    g->have_first = 0;   /* the first reading of the stream: after an unmute */
    t->phase = phase;
    transition_next(g, t);
}

void audio_amps_begin_stop(AudioAmps *g, AudioAmpsTransition *t) {begin_group(g, t, AudioAmpsStopMute);}
void audio_amps_begin_mute(AudioAmps *g, AudioAmpsTransition *t) {begin_group(g, t, AudioAmpsMute);}
void audio_amps_begin_unmute(AudioAmps *g, AudioAmpsTransition *t)
{
    begin_group(g, t, AudioAmpsUnmute);
    if (g->started == (1u << AUDIO_AMPS) - 1u) return;
    t->phase = AudioAmpsIdle;
    t->result = AudioAmpsErrState;
}

static void note_settle(AudioAmpsTransition *t, uint64_t now, uint32_t minimum_us)
{
    const uint64_t settle = now - t->ready_us[t->slot] + minimum_us;
    if (!t->min_settle_us || settle < t->min_settle_us)
        t->min_settle_us = settle > UINT32_MAX ? UINT32_MAX : (uint32_t)settle;
}

void audio_amps_step(AudioAmps *g, AudioAmpsTransition *t, uint64_t (*clock_us)(void *), void *ctx)
{
    if (!t->phase) return;
    const uint64_t now = clock_us(ctx);
    if (now < t->step_us) return;
    Fs19xx *a = &g->amp[t->slot];
    int r;
    ++t->transfers;
    switch (t->phase) {
    case AudioAmpsStart:
        /* Include the possibly touched amp in rollback even on a NACK. */
        g->started |= 1u << t->slot;
        r = fs19xx_start_step(a, t->gain, 1);
        if (r < 0) {transition_end(g, t, AudioAmpsErrStart); return;}
        t->step_us = 0;
        if (r != Fs19xxSettle) return;
        /* Each chip settles while the next chip uses the bus. The extra
         * microsecond rounds the sampled clock up for a minimum dwell. */
        t->ready_us[t->slot] = clock_us(ctx) + 1u + FS19XX_START_WAIT_US;
        break;
    case AudioAmpsStartFinish:
        if (!t->settled) note_settle(t, now, FS19XX_START_WAIT_US);
        r = fs19xx_start_step(a, t->gain, 1);
        if (r < 0) {transition_end(g, t, AudioAmpsErrStart); return;}
        t->settled = r != Fs19xxOk;
        if (r != Fs19xxOk) return;
        break;
    case AudioAmpsUnmute:
    case AudioAmpsMute:
        if (fs19xx_mute(a, t->phase == AudioAmpsMute)) {transition_end(g, t, AudioAmpsErrBus); return;}
        break;
    case AudioAmpsStopMute:
        if (!fs19xx_mute(a, 1)) break;
        /* An unacknowledged mute makes a register-driven shutdown unsafe. */
        g->off_errors++;
        hold_reset(g);
        transition_end(g, t, AudioAmpsErrBus);
        return;
    case AudioAmpsStopRelock:
        if (fs19xx_otp_relock(a)) t->bad |= 1u << t->slot;
        break;
    case AudioAmpsStopBegin:
        if (fs19xx_power_down(a)) t->bad |= 1u << t->slot;
        else t->ready_us[t->slot] = clock_us(ctx) + 1u + FS19XX_STOP_WAIT_US;
        break;
    case AudioAmpsStopFinish:
        /* BCLK still runs during the entire local undo. */
        note_settle(t, now, FS19XX_STOP_WAIT_US);
        if (fs19xx_shutdown_finish(a, 0)) t->bad |= 1u << t->slot;
        break;
    }
    ++t->slot;
    transition_next(g, t);
}

int audio_amps_try_gain_slot(AudioAmps *g, unsigned slot, unsigned gain, unsigned cap)
{
    if (slot >= AUDIO_AMPS || g->started != (1u << AUDIO_AMPS) - 1u) return AudioAmpsErrState;
    if (cap > FS19XX_GAIN_HARD_LIMIT) cap = FS19XX_GAIN_HARD_LIMIT;
    if (gain > cap) gain = cap;
    const int r = fs19xx_write(&g->amp[slot], FS19XX_REG_VOLCTRL, (uint16_t)(gain << 8 | 0x00c0u));
    done(g);
    if (r) return AudioAmpsErrBus;
    g->amp[slot].gain = (uint8_t)gain;
    return AudioAmpsOk;
}

int audio_amps_unmute(AudioAmps *g)
{
    if (g->started != (1u << AUDIO_AMPS) - 1u) return AudioAmpsErrState;
    int r = AudioAmpsOk;
    for (unsigned s = 0; !r && s < AUDIO_AMPS; ++s)
        if (fs19xx_mute(&g->amp[s], 0)) r = AudioAmpsErrBus;
    g->have_first = 0;   /* the first reading of the stream: after this */
    done(g);
    if (r) audio_amps_off(g);
    return r;
}

unsigned audio_amps_check(AudioAmps *g)
{
    if (!g->started) return 0;
    return fs19xx_group_check(g->status, g->have_first ? g->first : 0, AUDIO_AMPS);
}

unsigned audio_amps_off(AudioAmps *g)
{
    unsigned bad = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)   /* every DAC muted first, then each powered down (35 ms each) */
        if (g->present >> s & 1u) (void)fs19xx_mute(&g->amp[s], 1);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if ((g->present >> s & 1u) && fs19xx_shutdown(&g->amp[s])) bad |= 1u << s;
    if (bad) {
        g->off_errors++;
        /* A NACK can leave an amp powered. Assert hardware reset before
         * callers tear down the DSP graph and its clock. */
        hold_reset(g);
    }
    g->started = 0;
    g->have_first = 0;
    done(g);
    return bad;
}

void audio_amps_hold(AudioAmps *g)
{
    if (g->present && audio_amps_off(g)) return;   /* already held in reset */
    audio_amps_reset(g);
}

void audio_amps_reset(AudioAmps *g)
{
    hold_reset(g);
    done(g);
}
