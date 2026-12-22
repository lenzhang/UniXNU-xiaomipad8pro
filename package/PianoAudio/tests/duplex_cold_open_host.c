/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Production live owner with independent modeled HAL and bus clocks. */
#include "../AudioLive.c"
#define main piano_audio_live_host_main
#include "live_host.c"
#undef main

static uint64_t next_in, next_out;
static unsigned hal_period;

static void cold_engine(void)
{
    int16_t pcm[960];
    const unsigned frames = hal_period * 48u;
    const unsigned us = hal_period * 1000u;
    if (w.in_running) {
        if (!next_in) next_in = w.now_us + us;
        while (next_in <= w.now_us) {
            (void)audio_live_capture(&sh, pcm, frames, 1);
            next_in += us;
        }
    } else next_in = 0;
    if (w.out_running) {
        if (!next_out) next_out = w.now_us + us;
        while (next_out <= w.now_us) {
            for (unsigned i = 0; i < 2 * frames; ++i) pcm[i] = i & 1u ? -1000 : 1000;
            int wake;
            (void)audio_live_play(&sh, pcm, frames, now_ms(), &wake);
            w.wake |= wake;
            next_out += us;
        }
    } else next_out = 0;
}

static int in_amp_start(void)
{
    return live.spk_state == LiveStarting && live.splan.seq.state == ArSeqIdle &&
        !strcmp(ar_seq_step_name(&live.splan.seq, (int)live.splan.seq.done), "amplifiers on");
}

static void cold_advance(uint32_t us)
{
    const uint64_t until = w.now_us + us;
    while (w.now_us < until) {
        const uint64_t left = until - w.now_us;
        w.now_us += left < 100u ? left : 100u;
        cold_engine();
    }
}

enum {ColdDuplex, StartNack, StopNack, RestartDuringStart, SleepDuringStart, QuietSleepDuringStart, FatalDuringStop,
      PassthroughCap, Level8Cap};
enum {TraceOn, TraceOff};
typedef struct {
    uint64_t at;
    uint8_t address, reg;
    uint16_t value;
    int write;
} AmpTransfer;
typedef struct {
    AmpTransfer bus[48];
    unsigned count, returns, max_poll_us;
    uint64_t first_us, last_us, missing_base, missing;
} AmpTrace;
static struct {
    AmpTrace trace[2];
    uint64_t previous_poll;
    uint32_t release_quiet_at;
    unsigned previous_dones;
    int scenario, phase, nacked, direction;
    unsigned reserve;
} ab;

static int tracing_stop(void)
{
    return live.spk_state == LiveStopping && live.splan.seq.state == ArSeqUnwinding;
}

static int ab_transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    const int starting = in_amp_start();
    const int stopping = tracing_stop();
    AmpTrace *trace = 0;
    const uint64_t at = w.now_us;
    if (ab.scenario == ColdDuplex && (starting || stopping)) {
        ab.direction = starting ? TraceOn : TraceOff;
        trace = &ab.trace[ab.direction];
        if (!trace->count) {
            CHECK(sh.input_primed && audio_ring_fill(&sh.in) >= ab.reserve);
            audio_ring_skip(&sh.in, audio_ring_fill(&sh.in) - ab.reserve);
            /* Drain just before a full HAL period elapses. */
            next_in = at + hal_period * 1000u - 100u;
            trace->first_us = at;
            trace->missing_base = sh.input_hal.missing;
            trace->returns = live.cap.returned;
        }
        CHECK(trace->count < sizeof trace->bus / sizeof trace->bus[0]);
        const uint16_t value = out_len == 3 ? (uint16_t)(out[1] << 8 | out[2]) : 0;
        trace->bus[trace->count++] = (AmpTransfer){at, address, out[0], value, out_len == 3};
    }
    /* Fail the third slot after power-up, or fail its PWDN write on teardown. */
    const int fail = out_len == 3 && address == audio_amp_address(2) &&
        ((ab.scenario == StartNack && starting && out[0] == FS19XX_REG_VOLCTRL) ||
         (ab.scenario == StopNack && stopping && out[0] == FS19XX_REG_PWRCTRL));
    int rc = -1;
    if (fail) {
        CHECK(any_powered());
        ab.nacked++;
    } else {
        rc = transfer(ctx, address, out, out_len, in, in_len);
        CHECK(w.now_us == at + 300);
        w.now_us = at;
    }
    cold_advance(300);
    if (trace) trace->last_us = w.now_us;
    return rc;
}

static void ab_sleep(void *ctx, uint32_t us)
{
    (void)ctx;
    (void)us;
    CHECK(!"live amp transition used a blocking sleep");
}

static const Fs19xxBus ab_bus = {0, ab_transfer, ab_sleep, 0, 0};

static void ab_config(AudioLiveConfig *c)
{
    c->duplex_hold = g_hold;
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) session.amps.amp[i].bus = &ab_bus;
}

static void ab_poll(void)
{
    AmpTrace *trace = &ab.trace[ab.direction];
    const unsigned complete = ab.direction == TraceOn ? 48u : 12u;
    if (ab.scenario == ColdDuplex && trace->count == complete && trace->last_us > ab.previous_poll)
        trace->missing = sh.input_hal.missing - trace->missing_base;
    if (ab.scenario == ColdDuplex && live.splan.seq.local_pending) {
        const unsigned gap = (unsigned)(w.now_us - ab.previous_poll);
        if (gap > trace->max_poll_us) trace->max_poll_us = gap;
        CHECK(gap <= 5000);
        /* Before this tick's reposts, every freed slot has a DONE from this
         * poll. The previous tick already reposted its own completions. */
        CHECK(live.cap.in_flight + w.read_dones - ab.previous_dones == AUDIO_LIVE_MIC_DEPTH);
    }
    ab.previous_poll = w.now_us;
    ab.previous_dones = w.read_dones;
}

static void check_down_amps(int released)
{
    CHECK(!any_powered() && live.amp_transition.phase == AudioAmpsIdle && !live.amps->started);
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        CHECK(w.amp[i].released == released);
        CHECK(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(w.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
        CHECK(!w.amp[i].reg[FS19XX_REG_SYSCTRL]);
    }
}

static void ab_hook(uint32_t t)
{
    const int sleep = ab.scenario == SleepDuringStart || ab.scenario == QuietSleepDuringStart;
    if (!ab.phase && t >= 5) {
        device(0, ab.scenario != Level8Cap);
        ab.phase = 1;
    }
    if (ab.phase == 1 && t >= 700) {
        CHECK(ab.scenario == Level8Cap || (live.mic_state == LiveRunning && sh.input_primed && !sh.input_hal.missing));
        device(1, ab.scenario != Level8Cap);
        ab.phase = 2;
    }
    if (ab.phase == 2 && live.amp_transition.phase == AudioAmpsStartFinish && live.amp_transition.slot == 0) {
        CHECK(!live.unmuted && !load(&sh.accepting));
        if (ab.scenario == RestartDuringStart) {
            device(0, 1);
            device(1, 1);    /* The worker sees a new epoch even if it missed want_out=0. */
            ab.phase = 3;
        }
        if (sleep) {
            device(0, 0);
            audio_live_sleep(&live, 1);
            if (ab.scenario == QuietSleepDuringStart) {
                w.o.quiet = 1;
                ab.release_quiet_at = t + 250;
            }
            ab.phase = 3;
        }
    }
    if (ab.release_quiet_at && t >= ab.release_quiet_at) {
        check_down_amps(1);
        CHECK(w.map_spk && w.map_mic && !live.parked);
        w.o.quiet = 0;
        ab.release_quiet_at = 0;
    }
    if (ab.phase == 3 && sleep && live.parked) {
        CHECK(!live.sleep_failed && !w.map_spk && !w.map_mic && !w.pins_on);
        check_down_amps(1);
        CHECK(w.power_ups == 4 && w.unmutes == 0);
        CHECK(audio_live_rearm(&live) == 0);
        device(1, 1);
        ab.phase = 4;
    }
    if (ab.phase >= 2 && ab.phase < 5 && live.unmuted) {
        if (ab.scenario == RestartDuringStart) CHECK(ab.phase == 3 && live.spk_starts == 2 && w.power_ups == 8);
        if (sleep) CHECK(ab.phase == 4 && live.spk_starts == 2);
        CHECK(ab.scenario != StartNack && all_unmuted());
        const unsigned cap = ab.scenario == Level8Cap ? AUDIO_AMPS_TEST_GAIN :
                             ab.scenario == PassthroughCap ? FS19XX_GAIN_CAP : FS19XX_GAIN_CAP_PROTECTED;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(w.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == cap);
        if (ab.scenario == ColdDuplex) {
            CHECK(live.prot_active && live.mip_active);
            CHECK((live.cap.returned > ab.trace[TraceOn].returns) &&
                  !sh.input_hal.missing);
        }
        device(0, ab.scenario != Level8Cap);
        ab.phase = 5;
    }
    if (ab.phase == 5 && ab.scenario == FatalDuringStop && live.amp_transition.phase == AudioAmpsStopFinish) {
        w.off = 1;
        w.o.fatal = 1;
        w.o.fatal_reports = 1;
        CHECK(audio_live_tick(&live, &w.o, now_ms()) == 0 && live.finished);
        check_down_amps(0);
        CHECK(w.sends_after_off == 0 && w.va_on);  /* fatal DSP owns the VA clock state */
        ab.phase = 6;
    }
    if ((ab.scenario == StartNack || ab.scenario == StopNack) && live.spk_state == LiveOff && ab.phase != 6) {
        CHECK(ab.nacked == 1 && live.mic_state == LiveRunning && !sh.input_hal.missing);
        CHECK(live.amps->off_errors == (unsigned)(ab.scenario == StopNack));
        if (ab.scenario == StartNack) CHECK(w.power_ups == 3 && !w.unmutes && live.splan.seq.error == ArSeqErrLocal);
        check_down_amps(0);
        ab.phase = 6;
    }
    if (ab.phase == 5 && live.spk_state == LiveDown) {
        check_down_amps(1);
        if (ab.scenario == ColdDuplex) CHECK(!sh.input_hal.missing);
        ab.phase = 6;
    }
}

static void ab_run(int scenario, unsigned period, unsigned reserve, int hold)
{
    memset(&ab, 0, sizeof ab);
    next_in = next_out = 0;
    hal_period = period;
    ab.scenario = scenario;
    ab.reserve = reserve;
    spk_reset(); spk_files(); mip_files();
    if (scenario != PassthroughCap && scenario != Level8Cap) {g_spk = 3; g_miplay = 1;}
    g_hold = hold;
    g_setup = ab_config;
    fixture_engine = cold_engine;
    fixture_poll = ab_poll;
    fixture_worker_poll = 1;
    const struct Scenario sc = {scenario == Level8Cap ? 8u : 10u, FS19XX_GAIN_CAP_PROTECTED, 1, scenario == ColdDuplex ? 0u : 100u, 4800, AudioPortsUbuntu, 0, ab_hook};
    run(&sc);
    CHECK(ab.phase == 6 && !w.violations && !live.timeouts && !live.cap.errors && !live.cap.late);
    CHECK(!sh.input_hal.missing);
    fixture_engine = 0;
    fixture_poll = 0;
    fixture_worker_poll = 0;
}

static void check_amp_traces(void)
{
    static const uint8_t start_regs[] = {
        FS19XX_REG_I2SCTRL, FS19XX_REG_I2SCTRL, FS19XX_REG_OTPACC,
        FS19XX_REG_PLLCTRL1, FS19XX_REG_PLLCTRL2, FS19XX_REG_PLLCTRL3,
        FS19XX_REG_OTPACC, FS19XX_REG_SYSCTRL, FS19XX_REG_PWRCTRL,
        FS19XX_REG_VOLCTRL, FS19XX_REG_TSCTRL, FS19XX_REG_TSCTRL
    };
    static const uint8_t stop_regs[] = {FS19XX_REG_DACCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_SYSCTRL};
    for (unsigned direction = TraceOn; direction <= TraceOff; ++direction) {
        const AmpTrace *trace = &ab.trace[direction];
        const uint8_t *regs = direction == TraceOn ? start_regs : stop_regs;
        const unsigned count = direction == TraceOn ? sizeof start_regs : sizeof stop_regs;
        CHECK(trace->count == count * AUDIO_AMPS && !trace->missing && trace->max_poll_us <= 5000);
        for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot) {
            uint64_t settled_from = 0;
            unsigned next = 0;
            for (unsigned i = 0; i < trace->count; ++i) {
                const AmpTransfer *op = &trace->bus[i];
                if (op->address != audio_amp_address(slot)) continue;
                CHECK(next < count && op->reg == regs[next]);
                if (op->reg == FS19XX_REG_PWRCTRL)
                    CHECK(op->write && op->value == (direction == TraceOn ? 0 : FS19XX_PWRCTRL_PWDN));
                if (next == count - 3u + (direction == TraceOff)) settled_from = op->at + 300u;
                if (next == count - (direction == TraceOn ? 2u : 1u))
                    CHECK(op->at - settled_from >= (direction == TraceOn ? FS19XX_START_WAIT_US : FS19XX_STOP_WAIT_US));
                ++next;
            }
            CHECK(next == count);
        }
    }
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    CHECK(preset_bytes > 100);
    static const int holds[] = {0, 1, 3};
    for (unsigned i = 0; i < sizeof holds / sizeof holds[0]; ++i) {
        ab_run(ColdDuplex, 5, 864, holds[i]);
        check_amp_traces();
        ab_run(ColdDuplex, 10, 960, holds[i]);
        check_amp_traces();
    }
    for (int scenario = StartNack; scenario <= Level8Cap; ++scenario) ab_run(scenario, 5, 960, 0);
    printf("PASS duplex cold open: %u checks\n", checks);
    return 0;
}
