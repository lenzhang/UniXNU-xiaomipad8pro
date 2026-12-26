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
static int reset_line(AudioAmps *g, unsigned slot, int release)
{
    const int r = g->io.reset ? g->io.reset(g->io.owner, slot, release) : -1;
    if (r) {
        g->reset_errors++;
        g->reset_pending |= 1u << slot;
    }
    return r;
}

static void init_slot(AudioAmps *g, unsigned slot)
{
    /* the core's counts go with its state */
    g->retries += g->amp[slot].retries;
    g->slot_tries[slot]++;
    g->old_mismatches[slot] += g->amp[slot].mismatches;
    g->old_transfers[slot] += g->amp[slot].reads + g->amp[slot].writes;
    g->old_errors[slot] += g->amp[slot].bus_errors - g->amp[slot].expected_errors;
    fs19xx_init_amp(&g->amp[slot], g->io.bus, kAddress[slot]);
}

int audio_amps_lose(AudioAmps *g, unsigned slot, int fault)
{
    const unsigned bit = 1u << slot;
    int r = reset_line(g, slot, 0);
    if (r && !(g->started & bit)) {
        /* Boot loss has no live rollback. Retry the assertion once. A chip reporting power despite PWDN
         * must keep the same clock guard as a chip we started if neither assertion worked. */
        r = reset_line(g, slot, 0);
        if (r && g->status[slot].ok && !fs19xx_status_down(&g->status[slot])) g->started |= bit;
    }
    g->losses++;
    g->slot_failed[slot]++;
    g->lost_ms = g->now_ms;
    g->lost_slot = (int)slot;
    if (fault) {
        g->fault |= bit;
        const uint16_t bits = g->differs[slot];
        g->fault_value[slot] = g->status[slot].status & bits;
        g->fault_bits[slot] = bits;
    }
    if (g->tries[slot] && (g->configured & bit) && g->now_ms - g->up_ms[slot] >= AUDIO_AMPS_STEADY_MS) g->tries[slot] = 0;
    uint32_t wait = 0;
    if (g->tries[slot]) {
        wait = AUDIO_AMPS_AGAIN_MS << (g->tries[slot] - 1u);
        if (wait > AUDIO_AMPS_AGAIN_MAX_MS) wait = AUDIO_AMPS_AGAIN_MAX_MS;
    }
    g->next_ms[slot] = g->now_ms + wait;
    g->status[slot].ok = 0;
    g->present &= ~bit;
    g->configured &= ~bit;
    if (!r) g->started &= ~bit;
    return r;
}

/* No healthy majority is needed to recognize a fault already seen on another slot. */
static uint16_t known_fault(const AudioAmps *g, uint16_t status)
{
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        const uint16_t bits = g->fault_bits[i];
        if (bits && (status & bits) == g->fault_value[i]) return bits;
    }
    return 0;
}

static unsigned recoverable(const AudioAmps *g)
{
    /* Never cycle lines under a possibly powered group. With the group down a failed reset can itself be retried. */
    if (!g->preset_data || g->started) return 0;
    return AUDIO_AMPS_ALL & ~(g->configured | g->fault);
}

int audio_amps_recover_due(const AudioAmps *g, unsigned fresh)
{
    const unsigned slots = recoverable(g);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(slots >> s & 1u)) continue;
        if ((int32_t)(g->now_ms - g->next_ms[s]) >= 0) return (int)s;
        if (fresh >> s & 1u) return (int)s;
    }
    return -1;
}

uint32_t audio_amps_recover_wait(const AudioAmps *g)
{
    const unsigned slots = recoverable(g);
    uint32_t wait = UINT32_MAX;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(slots >> s & 1u)) continue;
        const int32_t left = (int32_t)(g->next_ms[s] - g->now_ms);
        const uint32_t ms = left > 0 ? (uint32_t)left : 0;
        if (ms < wait) wait = ms;
    }
    return wait;
}

int audio_amps_recover(AudioAmps *g, unsigned slot)
{
    if (slot >= AUDIO_AMPS || !(recoverable(g) >> slot & 1u)) return 0;
    Fs19xx *a = &g->amp[slot];
    Fs19xxPreset block;
    g->attempts++;
    if (g->tries[slot] < 7u) g->tries[slot]++;   /* 64 s is the seventh wait's cap */
    const int held = !reset_line(g, slot, 0);
    if (held) sleep_ms(g, FS19XX_RESET_HOLD_US / 1000u);
    const int released = held && !reset_line(g, slot, 1);
    if (released) sleep_ms(g, FS19XX_RESET_SETTLE_US / 1000u);
    init_slot(g, slot);
    a->quiet = 1;   /* reported when it was lost; the next line is the one that says it is back */
    int up = 0;
    if (released) {
        g->released = 1;
        up = !(g->probe[slot] = fs19xx_probe(a)) &&
             !(g->find[slot] = fsm_find(g->preset_data, g->preset_bytes, kAddress[slot], a->devid, &block)) &&
             !(g->config[slot] = fs19xx_configure(a, &block)) &&
             !fs19xx_read_status(a, &g->status[slot]) && fs19xx_status_down(&g->status[slot]);
    }
    a->quiet = 0;
    g->slot_tries[slot] += a->reconfigures;
    if (up) {
        g->reset_pending &= ~(1u << slot);
        g->present |= 1u << slot;
        g->configured |= 1u << slot;
        g->up_ms[slot] = g->now_ms;
        g->recoveries++;
        g->slot_recovered[slot]++;
        /* A bus answer says nothing about another slot's reset line. Preserve that line's backoff. */
        for (unsigned s = 0; s < AUDIO_AMPS; ++s)
            if (!(g->reset_pending >> s & 1u)) g->next_ms[s] = g->now_ms;
    } else {
        g->slot_failed[slot]++;
        (void)reset_line(g, slot, 0);
        g->status[slot].ok = 0;
        uint32_t wait = AUDIO_AMPS_AGAIN_MS << (g->tries[slot] - 1u);
        if (wait > AUDIO_AMPS_AGAIN_MAX_MS) wait = AUDIO_AMPS_AGAIN_MAX_MS;
        g->next_ms[slot] = g->now_ms + wait;
    }
    return up;
}

uint32_t audio_amps_retries(const AudioAmps *g)
{
    uint32_t n = g->retries;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) n += g->amp[s].retries;
    return n;
}

static void hold_reset(AudioAmps *g, int retry)
{
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (retry && (g->configured >> s & 1u)) (void)audio_amps_lose(g, s, 0);
        else if (!reset_line(g, s, 0)) g->started &= ~(1u << s);
    }
    g->released = 0;
    g->present = g->configured = 0;
}

void audio_amps_init(AudioAmps *g, const AudioAmpsIo *io)
{
    for (unsigned i = 0; i < sizeof *g; ++i) ((uint8_t *)g)[i] = 0;
    g->io = *io;
    g->lost_slot = -1;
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
    case AudioAmpsErrMissing: return "an amplifier did not answer";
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
    unsigned failed = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if (reset_line(g, s, 0)) failed |= 1u << s;
    sleep_ms(g, FS19XX_RESET_HOLD_US / 1000u);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if (!(failed >> s & 1u) && reset_line(g, s, 1)) failed |= 1u << s;
    g->released = 1;
    sleep_ms(g, FS19XX_RESET_SETTLE_US / 1000u);
    g->present = g->configured = g->started = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        init_slot(g, s);
        g->probe[s] = failed >> s & 1u ? Fs19xxErrBus : fs19xx_probe(&g->amp[s]);
        if (!g->probe[s]) g->present |= 1u << s;
    }
    return g->present;
}

int audio_amps_configure(AudioAmps *g, const uint8_t *preset, uint32_t size, int any)
{
    g->preset_bytes = size;
    g->preset = audio_preset_check(preset, size, any, &g->preset_fsm, &g->stock);
    if (g->preset != AudioPresetOk) {
        audio_amps_hold(g);
        return AudioAmpsErrPreset;
    }
    g->preset_data = preset;
    int first = AudioAmpsOk;
    Fs19xxPreset blocks[AUDIO_AMPS];
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        int r = AudioAmpsOk;
        if (!(g->present >> s & 1u)) r = AudioAmpsErrMissing;
        else if ((g->find[s] = fsm_find(preset, size, kAddress[s], g->amp[s].devid, &blocks[s])) != FsmOk) r = AudioAmpsErrBlock;
        if (r) (void)audio_amps_lose(g, s, 0);
        if (!first) first = r;
    }
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(g->present >> s & 1u)) continue;
        g->config[s] = fs19xx_configure(&g->amp[s], &blocks[s]);
        if (!g->config[s]) {
            g->configured |= 1u << s;
            g->up_ms[s] = g->now_ms;
            continue;
        }
        (void)audio_amps_lose(g, s, 0);
        if (!first) first = AudioAmpsErrConfigure;
    }
    return first;
}

unsigned audio_amps_read(AudioAmps *g)
{
    unsigned failed = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(g->present >> s & 1u)) {g->status[s].ok = 0; continue;}
        Fs19xx *a = &g->amp[s];
        const int initial = a->unchecked;
        if (fs19xx_read_status(a, &g->status[s])) failed |= 1u << s;
        else if ((g->configured >> s & 1u) && fs19xx_status_down(&g->status[s])) {
            g->reset_pending &= ~(1u << s);
            if (initial && (a->retries || a->reconfigures)) g->slot_recovered[s]++;
        }
        if (initial) g->slot_tries[s] += a->reconfigures;
    }
    return failed;
}

int audio_amps_poll(AudioAmps *g, AudioAmpsPoll *p)
{
    const unsigned slots = p->only ? g->started & p->only : g->started;
    while (p->next < AUDIO_AMPS * FS19XX_STATUS_FIELDS && !(slots >> p->next / FS19XX_STATUS_FIELDS & 1u))
        p->next += FS19XX_STATUS_FIELDS;
    if (p->next < AUDIO_AMPS * FS19XX_STATUS_FIELDS) {
        const unsigned slot = p->next / FS19XX_STATUS_FIELDS;
        const unsigned field = p->next % FS19XX_STATUS_FIELDS;
        const int r = fs19xx_read_status_field(&g->amp[slot], &p->status[slot], field);
        if (r) {
            p->bus_slot = slot;
            p->bus_field = field;
            return AUDIO_AMPS_POLL_BUS;
        }
        ++p->next;
        while (p->next < AUDIO_AMPS * FS19XX_STATUS_FIELDS && !(slots >> p->next / FS19XX_STATUS_FIELDS & 1u))
            p->next += FS19XX_STATUS_FIELDS;
        if (p->next < AUDIO_AMPS * FS19XX_STATUS_FIELDS) return 0;
    }
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(slots >> s & 1u)) continue;
        p->status[s].ok = 1;
        g->status[s] = p->status[s];
    }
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
    if (g->configured != AUDIO_AMPS_ALL || g->started) return AudioAmpsErrState;
    if (cap > FS19XX_GAIN_HARD_LIMIT) cap = FS19XX_GAIN_HARD_LIMIT;
    if (gain > cap) gain = cap;
    g->have_first = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        g->started |= 1u << s;   /* even an unacknowledged power-up may have landed */
        Fs19xx *a = &g->amp[s];
        const uint32_t retries = a->retries;
        const int r = fs19xx_start(a, 48000, 6144000, gain, 1);
        g->slot_tries[s] += 1u + a->restarted;
        if (r) {
            audio_amps_off(g);
            if (g->configured >> s & 1u) (void)audio_amps_lose(g, s, 0);
            return AudioAmpsErrStart;
        }
        if (a->retries != retries) g->slot_recovered[s]++;
    }
    return AudioAmpsOk;
}

void audio_amps_begin_start(AudioAmps *g, AudioAmpsTransition *t, unsigned gain, unsigned cap, uint64_t bclk_ready_us)
{
    *t = (AudioAmpsTransition){0};
    if (!g->configured || g->started) {
        t->result = AudioAmpsErrState;
        return;
    }
    g->have_first = 0;
    t->gain = fs19xx_gain_clamp(gain > cap ? cap : gain);
    t->phase = AudioAmpsStart;
    g->starts++;
    while (!(g->configured >> t->slot & 1u)) ++t->slot;
    t->step_us = bclk_ready_us;
}

/* Whether the transition's phase has a register to write on its slot. */
static int slot_has_work(const AudioAmps *g, const AudioAmpsTransition *t)
{
    switch (t->phase) {
    case AudioAmpsStart:
    case AudioAmpsStartFinish: return g->configured >> t->slot & 1u;
    case AudioAmpsStopRelock: return (g->started >> t->slot & 1u) && g->amp[t->slot].otp_open;
    /* SYSCTRL may only clear after that chip acknowledged PWDN and discharged. */
    case AudioAmpsStopFinish: return t->ready_us[t->slot] != 0;
    default: return g->started >> t->slot & 1u;
    }
}

static void transition_end(AudioAmps *g, AudioAmpsTransition *t, int result)
{
    if (result && (t->phase <= AudioAmpsStartFinish || t->restart_phase)) g->failed_starts++;
    t->result = result;
    t->phase = AudioAmpsIdle;
}

/* On to the next slot with work, through the phases that have none. */
static void transition_next(AudioAmps *g, AudioAmpsTransition *t)
{
    for (;;) {
        while (t->slot < AUDIO_AMPS && !slot_has_work(g, t)) ++t->slot;
        if (t->slot < AUDIO_AMPS) break;
        t->slot = 0;
        switch (t->phase) {
        case AudioAmpsStart: t->phase = AudioAmpsStartFinish; break;
        case AudioAmpsCheckMuted:
            if (t->bad) {transition_end(g, t, AudioAmpsErrState); return;}
            t->phase = AudioAmpsUnmute;
            break;
        case AudioAmpsStopMute: t->phase = AudioAmpsStopRelock; break;
        case AudioAmpsStopRelock: t->phase = AudioAmpsStopBegin; break;
        case AudioAmpsStopBegin: t->phase = AudioAmpsStopFinish; break;
        case AudioAmpsStopFinish:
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
    /* A stop or mute may cancel a start, gain or unmute between write and read. */
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) g->amp[s].verifying = 0;
    t->phase = phase;
    transition_next(g, t);
}

void audio_amps_begin_stop(AudioAmps *g, AudioAmpsTransition *t) {begin_group(g, t, AudioAmpsStopMute);}
void audio_amps_begin_mute(AudioAmps *g, AudioAmpsTransition *t) {begin_group(g, t, AudioAmpsMute);}
void audio_amps_begin_unmute(AudioAmps *g, AudioAmpsTransition *t)
{
    begin_group(g, t, g->fault ? AudioAmpsCheckMuted : AudioAmpsUnmute);
    if (!g->started) t->result = AudioAmpsErrState;
}

static void note_settle(AudioAmpsTransition *t, uint64_t now, uint32_t minimum_us)
{
    const uint64_t settle = now - t->ready_us[t->slot] + minimum_us;
    if (!t->min_settle_us || settle < t->min_settle_us)
        t->min_settle_us = settle > UINT32_MAX ? UINT32_MAX : (uint32_t)settle;
}

/* A transfer failed. 1: it is sent again after the pause. 0: its tries are spent and the amplifier is lost. -1: and its reset line
 * failed as well, so every line was asserted and the transition is over. */
static int step_failed(AudioAmps *g, AudioAmpsTransition *t, int r, uint64_t now)
{
    if (r == Fs19xxErrBus && t->tries < AUDIO_AMPS_RETRIES) {
        t->tries++;
        t->retried |= 1u << t->slot;
        g->retries++;
        t->step_us = now + 1000u * AUDIO_AMPS_RETRY_MS;
        return 1;
    }
    t->tries = 0;
    if (r == Fs19xxErrBus && t->phase <= AudioAmpsStartFinish && !(t->restarted >> t->slot & 1u)) {
        /* The other chips are still muted. Keep their programming and deadlines,
         * shut down just this chip (including an uncertain OTP unlock), then
         * repeat from I2SCTRL. Never sleep on the live owner or cycle a reset
         * line under the group. A real stop replaces this transition as usual. */
        t->restarted |= 1u << t->slot;
        t->restart_phase = t->phase;
        t->phase = AudioAmpsStopMute;
        g->amp[t->slot].verifying = 0;
        t->step_us = now + 1000u * AUDIO_AMPS_RETRY_MS;
        return 1;
    }
    t->bad |= 1u << t->slot;
    t->ready_us[t->slot] = 0;
    if (!audio_amps_lose(g, t->slot, 0)) return 0;
    g->off_errors++;
    hold_reset(g, 1);
    transition_end(g, t, AudioAmpsErrBus);
    return -1;
}

void audio_amps_step(AudioAmps *g, AudioAmpsTransition *t, uint64_t (*clock_us)(void *), void *ctx)
{
    if (!t->phase) return;
    const uint64_t now = clock_us(ctx);
    if (now < t->step_us) return;
    Fs19xx *a = &g->amp[t->slot];
    int r = 0;
    ++t->transfers;
    switch (t->phase) {
    case AudioAmpsStart:
    case AudioAmpsStartFinish:
        /* Include the possibly touched amp in rollback even on a NACK. */
        if (!(g->started >> t->slot & 1u)) g->slot_tries[t->slot]++;
        g->started |= 1u << t->slot;
        if (t->phase == AudioAmpsStartFinish && !t->settled) note_settle(t, now, FS19XX_START_WAIT_US);
        r = fs19xx_start_step(a, t->gain, 1);
        break;
    case AudioAmpsCheckMuted: {
        /* DACRUN is only meaningful after unmute. Check known STATUS signatures first, while still sending silence. */
        uint16_t status;
        r = fs19xx_read(a, FS19XX_REG_STATUS, &status);
        if (r) break;
        const uint16_t bits = known_fault(g, status);
        if (bits && !t->confirming) {
            t->confirming = 1;
            t->tries = 0;
            return;
        }
        t->confirming = 0;
        if (bits) {
            g->status[t->slot].status = status;
            g->differs[t->slot] = bits;
            t->bad |= 1u << t->slot;
            (void)audio_amps_lose(g, t->slot, 1);
        }
        break;
    }
    case AudioAmpsUnmute:
    case AudioAmpsMute: r = fs19xx_mute_step(a, t->phase == AudioAmpsMute); break;
    case AudioAmpsStopMute: r = fs19xx_mute_step(a, 1); break;
    case AudioAmpsStopRelock: r = fs19xx_otp_relock(a); break;
    case AudioAmpsStopBegin: r = fs19xx_power_down(a); break;
    case AudioAmpsStopFinish:
        /* BCLK still runs during the entire local undo. */
        if (!t->restart_phase) note_settle(t, now, FS19XX_STOP_WAIT_US);
        r = fs19xx_shutdown_finish(a);
        break;
    }
    if (r == Fs19xxVerify) {
        t->step_us = 0;   /* keep tries until the value, too, is confirmed */
        return;
    }
    if (r < 0) {
        const int again = step_failed(g, t, r, clock_us(ctx));
        if (again) return;
        /* A start, a mute or an unmute ends here: the owner undoes the plan and comes back with the amplifiers that answer. An
         * unacknowledged stop is safe already (that chip is in hardware reset): the others are still taken down in order. */
        if (t->restart_phase) {
            transition_end(g, t, AudioAmpsErrStart);
            return;
        }
        if (t->phase < AudioAmpsStopMute) {
            transition_end(g, t, t->phase <= AudioAmpsStartFinish ? AudioAmpsErrStart : AudioAmpsErrBus);
            return;
        }
    } else {
        t->tries = 0;
        if (t->restart_phase && t->phase >= AudioAmpsStopMute) {
            t->step_us = 0;
            switch (t->phase) {
            case AudioAmpsStopMute: t->phase = a->otp_open ? AudioAmpsStopRelock : AudioAmpsStopBegin; break;
            case AudioAmpsStopRelock: t->phase = AudioAmpsStopBegin; break;
            case AudioAmpsStopBegin:
                t->phase = AudioAmpsStopFinish;
                t->step_us = clock_us(ctx) + 1u + FS19XX_STOP_WAIT_US;
                break;
            default:
                t->phase = AudioAmpsStart;
                g->slot_tries[t->slot]++;
                break;
            }
            return;
        }
        if (t->phase == AudioAmpsStart) {
            t->step_us = 0;
            if (r != Fs19xxSettle) return;
            /* Each chip settles while the next chip uses the bus. The extra
             * microsecond rounds the sampled clock up for a minimum dwell. */
            t->ready_us[t->slot] = clock_us(ctx) + 1u + FS19XX_START_WAIT_US;
            if (t->restart_phase) {
                const unsigned resume = t->restart_phase;
                t->restart_phase = 0;
                if (resume == AudioAmpsStartFinish) {
                    t->settled = 0;
                    t->phase = resume;
                    t->step_us = t->ready_us[t->slot];
                    return;
                }
            }
        } else if (t->phase == AudioAmpsStartFinish) {
            t->settled = r != Fs19xxOk;
            if (r != Fs19xxOk) {t->step_us = 0; return;}
            if (t->retried >> t->slot & 1u) g->slot_recovered[t->slot]++;
        } else if (t->phase == AudioAmpsUnmute && (t->retried >> t->slot & 1u)) {
            g->slot_recovered[t->slot]++;
        } else if (t->phase == AudioAmpsStopBegin) {
            t->ready_us[t->slot] = clock_us(ctx) + 1u + FS19XX_STOP_WAIT_US;
        }
    }
    ++t->slot;
    transition_next(g, t);
}

int audio_amps_try_gain_slot(AudioAmps *g, unsigned slot, unsigned gain, unsigned cap)
{
    if (slot >= AUDIO_AMPS || !g->started) return AudioAmpsErrState;
    if (!(g->started >> slot & 1u)) return AudioAmpsOk;
    if (cap > FS19XX_GAIN_HARD_LIMIT) cap = FS19XX_GAIN_HARD_LIMIT;
    if (gain > cap) gain = cap;
    const int r = fs19xx_write_step(&g->amp[slot], FS19XX_REG_VOLCTRL, (uint16_t)(gain << 8 | 0x00c0u));
    if (r == Fs19xxVerify) return AudioAmpsVerify;
    if (r) return AudioAmpsErrBus;
    g->amp[slot].gain = (uint8_t)gain;
    return AudioAmpsOk;
}

int audio_amps_unmute(AudioAmps *g)
{
    if (g->started != AUDIO_AMPS_ALL) return AudioAmpsErrState;
    g->have_first = 0;   /* the first reading of the stream: after this */
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        const uint32_t retries = g->amp[s].retries;
        if (fs19xx_mute(&g->amp[s], 0)) {
            audio_amps_off(g);
            if (g->configured >> s & 1u) (void)audio_amps_lose(g, s, 0);
            return AudioAmpsErrBus;
        }
        if (g->amp[s].retries != retries) g->slot_recovered[s]++;
    }
    return AudioAmpsOk;
}

unsigned audio_amps_check(AudioAmps *g, unsigned *electrical)
{
    if (electrical) *electrical = 0;
    if (!g->started) return 0;
    unsigned bad = fs19xx_group_check(g->status, g->have_first ? g->first : 0, g->started, g->differs), fault = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(g->started >> s & 1u)) continue;
        if (g->status[s].ok) g->differs[s] |= known_fault(g, g->status[s].status);
        if (g->differs[s]) fault |= 1u << s;
    }
    bad |= fault;
    if (electrical) *electrical = fault;
    if (!bad && !g->have_first) {
        for (unsigned s = 0; s < AUDIO_AMPS; ++s) g->first[s] = g->status[s];
        g->have_first = 1;
    }
    return bad;
}

unsigned audio_amps_off(AudioAmps *g)
{
    unsigned bad = 0;
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)   /* every DAC muted first, then each powered down (35 ms each) */
        if (g->present >> s & 1u) (void)fs19xx_mute(&g->amp[s], 1);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if ((g->present >> s & 1u) && fs19xx_shutdown(&g->amp[s])) bad |= 1u << s;
    /* A NACK can leave an amp powered. Assert its hardware reset before
     * callers tear down the DSP graph and its clock. */
    if (bad) g->off_errors++;
    /* Keep possibly powered slots until shutdown or reset succeeds, even across a second call after loss. */
    g->started &= ~(g->present & ~bad);
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        if (bad >> s & 1u) (void)audio_amps_lose(g, s, 0);
    g->have_first = 0;
    return bad;
}

void audio_amps_hold(AudioAmps *g)
{
    if (g->present) (void)audio_amps_off(g);
    audio_amps_reset(g);
}

void audio_amps_reset(AudioAmps *g)
{
    hold_reset(g, 0);
}

/* Text into a fixed line (the core has no libc): always terminated. */
struct Line {char *out; size_t size, n;};

static void put(struct Line *l, const char *s)
{
    for (; *s; ++s) if (l->n + 1 < l->size) l->out[l->n++] = *s;
    l->out[l->n] = 0;
}

static void put_u(struct Line *l, const char *name, uint32_t v, unsigned base)
{
    char digits[12];
    unsigned k = sizeof digits;
    digits[--k] = 0;
    do {digits[--k] = "0123456789abcdef"[v % base]; v /= base;} while (v);
    put(l, name);
    put(l, base == 16 ? "0x" : "");
    put(l, digits + k);
}

void audio_amps_text(const AudioAmps *g, char *line, size_t size)
{
    if (!size) return;
    struct Line l = {line, size, 0};
    line[0] = 0;
    put_u(&l, "usable ", g->configured, 16);
    put_u(&l, " lost ", AUDIO_AMPS_ALL & ~(g->configured | g->fault), 16);
    put_u(&l, " fault ", g->fault, 16);
    put(&l, " boot");
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        static const char *const names[AUDIO_AMPS] = {" tl:", " tr:", " bl:", " br:"};
        put(&l, names[s]);
        put(&l, g->boot >> s & 1u ? "ok" : g->probe[s] == 1 ? "not-tried" : g->probe[s] ? "no-answer" : !g->preset_data ? "no-preset" : "failed");
    }
    put_u(&l, " retries ", audio_amps_retries(g), 10);
    put_u(&l, " losses ", g->losses, 10);
    put_u(&l, " recoveries ", g->recoveries, 10);
    put_u(&l, "/", g->attempts, 10);
    put(&l, " last-loss ");
    if (g->lost_slot < 0) put(&l, "none");
    else {
        put(&l, audio_amp_name((unsigned)g->lost_slot));
        put_u(&l, " at-ms ", g->lost_ms, 10);
    }
    put_u(&l, " reset-errors ", g->reset_errors, 10);
    put_u(&l, " starts ", g->starts, 10);
    put_u(&l, " failed ", g->failed_starts, 10);
    put(&l, " tries/recoveries/final-failures/mismatches");
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        static const char *const names[AUDIO_AMPS] = {" tl:", " tr:", " bl:", " br:"};
        put_u(&l, names[s], g->slot_tries[s], 10);
        put_u(&l, "/", g->slot_recovered[s], 10);
        put_u(&l, "/", g->slot_failed[s], 10);
        put_u(&l, "/", g->old_mismatches[s] + g->amp[s].mismatches, 10);
    }
    put(&l, " misses/transfers");
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        static const char *const names[AUDIO_AMPS] = {" tl:", " tr:", " bl:", " br:"};
        const Fs19xx *a = &g->amp[s];
        put_u(&l, names[s], g->old_errors[s] + a->bus_errors - a->expected_errors, 10);
        put_u(&l, "/", g->old_transfers[s] + a->reads + a->writes, 10);
    }
}
