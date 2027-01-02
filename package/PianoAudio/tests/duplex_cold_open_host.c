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

enum {ColdDuplex, StartNack, StopNack, StopResetNack, RestartDuringStart, SleepDuringStart, QuietSleepDuringStart, FatalDuringStop,
      PassthroughCap, Level8Cap, CleanPhasedVa};
enum {TraceOn, TraceOff};
typedef struct {
    uint64_t at;
    uint8_t address, reg;
    uint16_t value;
    int write;
} AmpTransfer;
typedef struct {
    AmpTransfer bus[80];
    unsigned count, returns, max_poll_us;
    uint64_t first_us, last_us, missing_base, missing;
} AmpTrace;
static struct {
    AmpTrace trace[2];
    uint64_t previous_poll;
    uint64_t gain_at[AUDIO_AMPS], pwdn_at[AUDIO_AMPS];
    uint32_t release_quiet_at, stop_at;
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
         ((ab.scenario == StopNack || ab.scenario == StopResetNack) && stopping && out[0] == FS19XX_REG_PWRCTRL));
    int rc = -1;
    if (fail) {
        CHECK(any_powered());
        if (ab.scenario == StopResetNack) w.reset_fail_mask = 1u << 2;
        ab.nacked++;
    } else {
        rc = transfer(ctx, address, out, out_len, in, in_len);
        CHECK(w.now_us == at + bus_us(in_len));
        if (!rc && out_len == 3 && (starting || stopping)) {
            const unsigned slot = (unsigned)(amp_at(address) - w.amp);
            CHECK(slot < AUDIO_AMPS && speaker_clock());
            const uint16_t value = (uint16_t)(out[1] << 8 | out[2]);
            if (starting && out[0] == FS19XX_REG_PLLCTRL1)
                CHECK(at - live.amp_start_us >= AUDIO_AMPS_BCLK_SETTLE_US);
            if (starting && out[0] == FS19XX_REG_VOLCTRL) ab.gain_at[slot] = w.now_us;
            if (starting && out[0] == FS19XX_REG_TSCTRL)
                CHECK(ab.gain_at[slot] && at - ab.gain_at[slot] >= FS19XX_START_WAIT_US);
            if (stopping && out[0] == FS19XX_REG_PWRCTRL && value == FS19XX_PWRCTRL_PWDN)
                ab.pwdn_at[slot] = w.now_us;
            if (stopping && out[0] == FS19XX_REG_SYSCTRL && !value)
                CHECK(ab.pwdn_at[slot] && at - ab.pwdn_at[slot] >= FS19XX_STOP_WAIT_US);
        }
        w.now_us = at;
    }
    cold_advance(bus_us(in_len));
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
    const unsigned complete = ab.direction == TraceOn ? 80u : 24u;
    if (ab.scenario == ColdDuplex && trace->count == complete && trace->last_us > ab.previous_poll)
        trace->missing = sh.input_hal.missing - trace->missing_base;
    if (ab.scenario == ColdDuplex && live.splan.seq.local_pending) {
        const unsigned gap = (unsigned)(w.now_us - ab.previous_poll);
        if (gap > trace->max_poll_us) trace->max_poll_us = gap;
        CHECK(gap <= 12000);
        /* Before this tick's reposts, every freed slot has a DONE from this
         * poll. The previous tick already reposted its own completions. */
        CHECK(live.cap.in_flight + w.read_dones - ab.previous_dones == AUDIO_LIVE_MIC_DEPTH);
    }
    ab.previous_poll = w.now_us;
    ab.previous_dones = w.read_dones;
}

static void check_down_amps_but(int released, unsigned held)
{
    CHECK(!any_powered() && live.amp_transition.phase == AudioAmpsIdle && !live.amps->started);
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        CHECK(w.amp[i].released == (released && !(held >> i & 1u)));
        CHECK(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(w.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
        CHECK(!w.amp[i].reg[FS19XX_REG_SYSCTRL]);
    }
}

static void check_down_amps(int released) {check_down_amps_but(released, 0);}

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
        CHECK(ab.phase >= 4);   /* drained, parked and armed again while the charger was configured */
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
        ab.stop_at = t;
        ab.phase = 5;
    }
    if (ab.phase == 5 && ab.scenario == ColdDuplex && live.spk_state == LiveStopping)
        CHECK(t - ab.stop_at >= AUDIO_LIVE_IDLE_MS && t - ab.stop_at < AUDIO_LIVE_IDLE_MS + 180u);
    if (ab.phase == 5 && ab.scenario == FatalDuringStop && live.amp_transition.phase == AudioAmpsStopFinish) {
        w.off = 1;
        w.o.fatal = 1;
        w.o.fatal_reports = 1;
        CHECK(audio_live_tick(&live, &w.o, now_ms()) == 0 && live.finished);
        check_down_amps(0);
        CHECK(w.sends_after_off == 0 && w.va_on);  /* fatal DSP owns the VA clock state */
        ab.phase = 6;
    }
    /* Four tries per write, with one full replay on start, then that amplifier alone is in reset: the plan undone, the path down, never off. */
    if ((ab.scenario == StartNack || ab.scenario == StopNack) && ab.nacked && live.spk_state == LiveDown && ab.phase != 6) {
        CHECK(ab.nacked == (ab.scenario == StartNack ? 8 : 4) && live.amps->losses == 1 && live.amps->configured == 0xb && live.mic_state == LiveRunning && !sh.input_hal.missing);
        if (ab.scenario == StartNack) CHECK(w.power_ups == 4 && !w.unmutes && live.splan.seq.error == ArSeqErrLocal);
        check_down_amps_but(1, 1u << 2);
        ab.phase = 6;
    }
    if (ab.scenario == StopResetNack && live.spk_state == LiveOff && ab.phase != 6) {
        CHECK(ab.nacked == 4 && live.mic_state == LiveRunning && !sh.input_hal.missing);
        CHECK(live.amp_reset_unconfirmed && live.splan.seq.mapping_uncertain && w.map_spk && speaker_clock());
        CHECK(live.amps->off_errors == 1 && live.amps->reset_errors == 2);   /* its own line, then all four told again */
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
    const struct Scenario sc = {scenario == Level8Cap ? 8u : 10u, FS19XX_GAIN_CAP_PROTECTED, 1, scenario == ColdDuplex ? 0u : 100u, 4800, AudioPortsUbuntu, 0, ab_hook};
    run(&sc);
    CHECK(ab.phase == 6 && !w.violations && !live.timeouts && !live.cap.errors && !live.cap.late);
    CHECK(!sh.input_hal.missing);
    fixture_engine = 0;
    fixture_poll = 0;
}

static void check_amp_traces(void)
{
    // Every programming write except the two OTP key commands has a matching read-back.
    static const uint8_t start_regs[] = {
        FS19XX_REG_I2SCTRL, FS19XX_REG_I2SCTRL, FS19XX_REG_I2SCTRL, FS19XX_REG_OTPACC,
        FS19XX_REG_PLLCTRL1, FS19XX_REG_PLLCTRL1, FS19XX_REG_PLLCTRL2, FS19XX_REG_PLLCTRL2,
        FS19XX_REG_PLLCTRL3, FS19XX_REG_PLLCTRL3, FS19XX_REG_OTPACC,
        FS19XX_REG_SYSCTRL, FS19XX_REG_SYSCTRL, FS19XX_REG_PWRCTRL, FS19XX_REG_PWRCTRL,
        FS19XX_REG_VOLCTRL, FS19XX_REG_VOLCTRL, FS19XX_REG_TSCTRL, FS19XX_REG_TSCTRL, FS19XX_REG_TSCTRL
    };
    static const uint8_t stop_regs[] = {FS19XX_REG_DACCTRL, FS19XX_REG_DACCTRL, FS19XX_REG_PWRCTRL,
                                        FS19XX_REG_PWRCTRL, FS19XX_REG_SYSCTRL, FS19XX_REG_SYSCTRL};
    for (unsigned direction = TraceOn; direction <= TraceOff; ++direction) {
        const AmpTrace *trace = &ab.trace[direction];
        const uint8_t *regs = direction == TraceOn ? start_regs : stop_regs;
        const unsigned count = direction == TraceOn ? sizeof start_regs : sizeof stop_regs;
        CHECK(trace->count == count * AUDIO_AMPS && !trace->missing && trace->max_poll_us <= 12000);
        for (unsigned slot = 0; slot < AUDIO_AMPS; ++slot) {
            uint64_t settled_from = 0;
            unsigned next = 0;
            for (unsigned i = 0; i < trace->count; ++i) {
                const AmpTransfer *op = &trace->bus[i];
                if (op->address != audio_amp_address(slot)) continue;
                CHECK(next < count && op->reg == regs[next]);
                CHECK(op->write == (direction == TraceOn ? "RWRWWRWRWRWWRWRWRRWR"[next] == 'W' : !(next & 1)));
                if (op->reg == FS19XX_REG_PWRCTRL && op->write)
                    CHECK(op->value == (direction == TraceOn ? 0 : FS19XX_PWRCTRL_PWDN));
                if (op->write && op->reg == (direction == TraceOn ? FS19XX_REG_VOLCTRL : FS19XX_REG_PWRCTRL)) settled_from = op->at + BUS_WRITE_US;
                if (next == count - (direction == TraceOn ? 3u : 2u))
                    CHECK(op->at - settled_from >= (direction == TraceOn ? FS19XX_START_WAIT_US : FS19XX_STOP_WAIT_US));
                ++next;
            }
            CHECK(next == count);
        }
    }
}

enum {PlayStart, PlayStop, RecordStart, RecordStop};
static const unsigned orders[][4] = {
    {PlayStart, PlayStop, RecordStart, RecordStop},
    {PlayStart, RecordStart, PlayStop, RecordStop},
    {PlayStart, RecordStart, RecordStop, PlayStop},
    {RecordStart, RecordStop, PlayStart, PlayStop},
    {RecordStart, PlayStart, RecordStop, PlayStop},
    {RecordStart, PlayStart, PlayStop, RecordStop},
};
static unsigned order, action, spacing, simultaneous_delay, va_cancel_phase, va_cancel_action;
static unsigned idle_seen, idle_polls, rx_seen, replay_underruns;
static uint32_t old_route_generation;
static int replay_phase;

static void verify_released(void)
{
    CHECK(live.spk_state == LiveDown && live.mic_state == LiveDown && !w.map_mic && !w.map_spk);
    CHECK(!live.va_on && !va_transition.phase && !va_regs[VA_MCLK_CONTROL / 4] && !w.va_votes && !w.va_mclk);
    CHECK(!w.map_overlaps && !w.outstanding && !live.amp_transition.phase && !any_powered());
}

static void play_record_order(uint32_t t)
{
    if (action < 4 && t >= 100 + action * spacing) {
        switch (orders[order][action++]) {
        case PlayStart: device(1, w.in_running); break;
        case PlayStop: device(0, w.in_running); break;
        case RecordStart: device(w.out_running, 1); break;
        case RecordStop: device(w.out_running, 0); break;
        }
    }
    if (t >= 3850 + 3 * spacing && !idle_seen) {verify_released(); idle_seen = 1;}
}

static void reciprocal(uint32_t t)
{
    if (!replay_phase && t >= 100) {
        device(1, 0);
        replay_phase = 1;
    }
    if (replay_phase == 1 && t >= 800) {
        CHECK(live.unmuted && !live.cap.in_flight && live.spk_state == LiveRunning);
        replay_underruns = live.underruns;
        device(1, 1);
        replay_phase = 2;
    }
    if (replay_phase == 2 && t >= 1400) {
        CHECK(live.mic_state == LiveRunning && live.spk_state == LiveRunning && live.unmuted);
        CHECK(live.underruns == replay_underruns && !w.queue_gaps && !sh.input_hal.missing);
        CHECK(va_finished_at - va_started_at >= 9000 && va_finished_at - va_started_at < 11000);
        device(1, 0);
        replay_phase = 3;
    }
    if (replay_phase == 3 && t >= 1850) {
        CHECK(live.mic_state == LiveRunning && live.mic_idle);
        replay_phase = 4;
    }
    if (replay_phase == 4 && t >= 2010) {
        CHECK(live.mic_state == LiveDown && !w.map_mic && !live.va_on);
        CHECK(audio_live_mic_route_status(&sh).stopped);
        replay_phase = 5;
    }
}

static void simultaneous(uint32_t t)
{
    if (!replay_phase && t >= 100) {
        device(1, 0);
        replay_phase = 1;
    }
    if (replay_phase == 1 && t >= 100 + simultaneous_delay) {
        device(1, 1);
        replay_phase = 2;
    }
    if (replay_phase == 2 && t >= 700) {
        CHECK(live.spk_state == LiveRunning && live.mic_state == LiveRunning && w.map_mic && w.map_spk);
        CHECK(!w.map_overlaps && !sh.input_hal.missing && live.unmuted);
        replay_phase = 3;
    }
}

enum {VaStop, VaSleep, VaQuiet, VaFatal, VaRoute};
static void cancel_va(uint32_t t)
{
    if (!replay_phase && t >= 100) {
        device(1, 1);
        old_route_generation = live.mic_route_generation;
        replay_phase = 1;
    }
    if (replay_phase == 1 && va_transition.phase == va_cancel_phase) {
        CHECK(!sh.capturing && w.va_votes == 2 && w.va_mclk);
        replay_phase = 2;
        if (va_cancel_action == VaFatal) {
            w.off = 1;
            w.o.fatal = w.o.fatal_reports = 1;
            w.wake = 1;
            return;
        }
        if (va_cancel_action == VaSleep) audio_live_sleep(&live, 1);
        if (va_cancel_action == VaQuiet) w.o.quiet = 1;
        device(va_cancel_action != VaSleep, 0);
    }
    if (replay_phase == 2 && va_cancel_action == VaQuiet && t >= 250) w.o.quiet = 0;
    if (replay_phase == 2 && va_cancel_action == VaSleep && live.parked) {
        verify_released();
        CHECK(audio_live_rearm(&live) == 0);
        replay_phase = 3;
        device(1, 1);
    }
    if (replay_phase == 2 && va_cancel_action != VaSleep && !w.o.quiet && live.mic_state == LiveDown) {
        CHECK(!live.va_on && !va_transition.phase && !va_regs[VA_MCLK_CONTROL / 4] && !w.map_mic);
        if (va_cancel_action == VaRoute) {
            CHECK(audio_live_mic_request(&sh, 0, 4) == 0);
            w.wake = 1;
            replay_phase = 5;
        } else {
            replay_phase = 3;
            device(1, 1);
        }
    }
    if (replay_phase == 5 && live.mic_route_generation != old_route_generation) {
        replay_phase = 3;
        device(1, 1);
    }
    if (replay_phase == 3 && t >= 500) {
        CHECK(live.mic_state == LiveRunning && live.spk_state == LiveRunning);
        if (va_cancel_action == VaRoute) {
            CHECK(live.mic_route_generation == old_route_generation + 1 && live.mic_route == 4);
            CHECK((va_regs[VA_ADC_MUX0_CFG0 / 4] & 0xf0u) == 0x50);
        }
        replay_phase = 4;
    }
}

static void run_phased_va(uint32_t end, unsigned period, void (*hook)(uint32_t))
{
    replay_phase = 0;
    memset(&ab, 0, sizeof ab);
    ab.scenario = CleanPhasedVa;
    next_in = next_out = 0;
    hal_period = period;
    spk_reset();
    spk_files();
    mip_files();
    g_spk = 3;
    g_miplay = 1;
    g_hold = 0;
    g_setup = ab_config;
    fixture_phased_va = 1;
    fixture_engine = cold_engine;
    const struct Scenario sc = {10, 243, 1, 0, end, AudioPortsUbuntu, 0, hook};
    run(&sc);
    CHECK(!w.violations && !w.map_overlaps && !sh.input_hal.missing);
    fixture_engine = 0;
    fixture_phased_va = 0;
}

static void wake_window(uint32_t t)
{
    if (!replay_phase) {
        device(order == 1, order == 2);
        replay_phase = 1;
    }
    if (replay_phase == 1 && t >= 1000) {
        rx_seen = w.owner_rx;
        idle_polls = w.owner_deadline;
        replay_phase = 2;
    }
    if (replay_phase == 2 && t >= 11000) {
        const unsigned rx = w.owner_rx - rx_seen;
        const unsigned timers = w.owner_deadline - idle_polls;
        if (!order) CHECK(!rx && timers <= 6);
        else {
            CHECK(rx >= 990 && rx <= 1030 && timers <= (order == 1 ? 30u : 1u));
            CHECK(!live.underruns && !live.cap.late && !sh.input_hal.missing);
            if (order == 1) CHECK(live.status_polls >= 19 && live.live_reads >= 5);
        }
        printf("owner wake model, %s, 10 s: %u RX passes, %u deadline-only passes\n",
               order == 0 ? "idle" : order == 1 ? "playback" : "capture", rx, timers);
        replay_phase = 3;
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
    for (order = 0; order < sizeof orders / sizeof orders[0]; ++order) {
        for (spacing = 5; spacing <= 180; spacing += 175) {
            action = idle_seen = 0;
            run_phased_va(4500, spacing == 5 ? 5 : 10, play_record_order);
            CHECK(action == 4 && idle_seen);
        }
    }
    for (unsigned period = 5; period <= 10; period += 5) {
        run_phased_va(2200, period, reciprocal);
        CHECK(replay_phase == 5);
    }
    unsigned overlapping = 0;
    for (simultaneous_delay = 0; simultaneous_delay <= 30; simultaneous_delay += 5) {
        run_phased_va(1000, 5, simultaneous);
        CHECK(replay_phase == 3);
        overlapping += va_steps_while_amp;
    }
    CHECK(overlapping > 0);
    for (va_cancel_action = VaStop; va_cancel_action <= VaRoute; ++va_cancel_action) {
        for (va_cancel_phase = 1; va_cancel_phase <= 4; ++va_cancel_phase) {
            run_phased_va(1100, 5, cancel_va);
            if (va_cancel_action == VaFatal) CHECK(live.finished && live.off && va_abandons == 1);
            else CHECK(replay_phase == 4 && !va_abandons);
        }
    }
    for (order = 0; order < 3; ++order) {
        run_phased_va(11200, 10, wake_window);
        CHECK(replay_phase == 3);
    }
    printf("PASS duplex cold open: %u checks\n", checks);
    return 0;
}
