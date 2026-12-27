// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
#define main live_suite_main
#include <live_host.c>
#undef main

static unsigned phase, ready_count, pulls, stalled, before;
#if __has_include("AudioPeriod.h")
extern void bind_test_device(PianoOutputSink *, const uint32_t *);
extern void check_test_device(unsigned, unsigned);
static PianoOutputSink device_sink;
static uint64_t first, last;
static unsigned base_pulls;

static void ready(void *ctx, uint32_t epoch, uint64_t host)
{
    CHECK(!sh.out.data && live.pump.returned == AUDIO_LIVE_DEPTH && host <= live.rx_time);
    CHECK(!ready_count || host > last);
    ++ready_count;
    base_pulls = pulls;
    first = last = host;
    device_sink.ready(ctx, epoch, host);
}

static uint32_t pull(void *ctx, uint32_t epoch, int16_t *b, uint32_t n, uint64_t host)
{
    CHECK(n == AUDIO_PERIOD_FRAMES && ready_count && host >= last && host > first);
    CHECK(live.pump.returned > AUDIO_LIVE_DEPTH);
    last = host;
    ++pulls;
    return device_sink.pull(ctx, epoch, b, n, host);
}

static void setup(AudioLiveConfig *c)
{
    bind_test_device(&device_sink, &sh.epoch);
    c->output = device_sink;
    c->output.pull = pull;
    c->output.ready = ready;
    c->period_ticks = 10000;  // simulated host ticks are microseconds
}

static void receive_at(const uint8_t *bytes, uint32_t n)
{
    live.rx_time = w.now_us;
    audio_live_receive(&live, bytes, n, now_ms());
}
#endif

static void no_second_engine(void) {}

static void paced(uint32_t t)
{
    if (!phase) {
        CHECK(!w.amp[1].present && (live.amps->configured & 2u) == 0);
        device(1, 0);
        ++phase;
    } else if (phase == 1 && t >= 1000) {
        CHECK(ready_count == 1 && pulls > 32 && live.unmuted);
        CHECK(live.amps->configured == 13 && !w.chan_sound[1] && w.chan_sound[0]);
        audio_live_control(&sh, -1, 1);
        before = pulls;
        w.wake = 1;
        ++phase;
    } else if (phase == 2 && t >= 1400) {
        CHECK(!live.unmuted && pulls > before + 30 && ready_count == 1);
        audio_live_control(&sh, -1, 0);
        device(0, 0);
        w.amp[1].present = 1;
        device(1, 0);
        ++phase;
    } else if (phase == 3 && t >= 2500) {
        CHECK(ready_count == 2 && live.unmuted && live.amps->configured == AUDIO_AMPS_ALL && w.chan_sound[1]);
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
        stalled = pulls;
        ++phase;
    } else if (phase == 4 && t >= 2900) {
        // Playback.h permits a 500 ms completion. Do not retire an
        // outstanding period at the diagnostic 250 ms deadline.
        CHECK(live.spk_state == LiveRunning && ready_count == 2 && live.spk_starts == 2);
        ++phase;
    } else if (phase == 5 && t >= 3900) {
        CHECK(ready_count == 3 && live.unmuted && pulls > stalled + 50 && live.spk_starts == 3);
        CHECK(!live.drops && !live.repeats && !live.underruns && !w.map_overlaps);
#if __has_include("AudioPeriod.h")
        check_test_device(ready_count, pulls - base_pulls);
        device(0, 0);
#endif
        ++phase;
    }
}

static void ordinary_boot(AudioSessionConfig *c)
{
    life_boot(c);
    c->level = 9;
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    life = LifeDeadAtBoot;
    fixture_session_setup = ordinary_boot;
    fixture_engine = no_second_engine;
#if __has_include("AudioPeriod.h")
    g_setup = setup;
    fixture_receive = receive_at;
#endif
    const struct Scenario sc = {9, 160, 6, 600, 4300, AudioPortsUbuntu, 0, paced};
    run(&sc);
    CHECK(phase == 6 && !w.violations);
    printf("period: PASS (%u checks, %u pulls, %u seeds)\n", checks, pulls, ready_count);
}
