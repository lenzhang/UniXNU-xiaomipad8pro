// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the AudioLive graph simulator and the real virtual input core from
// the same tap. Only the synthetic DSP replies and the clock are fixtures.
// Build through run-micns-host.sh with a counter at the RNNoise entry.
#define MicNs PianoMicNsCore
#include "MicNsCore.h"
#undef MicNs
#include "rnnoise.h"
#define main piano_audio_live_host_main
#include "../../PianoAudio/tests/live_host.c"
#undef main

float graph_real_frame(DenoiseState *, float *, const float *);
static unsigned calls;
float rnnoise_process_frame(DenoiseState *state, float *out, const float *in)
{
    ++calls;
    return graph_real_frame(state, out, in);
}

enum { Preferred, Disabled, Missing, Refused };
static PianoMicNsCore consumer;
static unsigned variant, completed, returned, delivered, before;

static unsigned expected_runs(void) {return variant >= Missing ? 1u : 3u;}

static void read_tap(uint32_t t)
{
    (void)t;
    if (!sh.tap) {
        sh.tap = (PianoTapHeader *)(void *)g_tap_mem;
        audio_tap_init(sh.tap);
        CHECK(!micns_init(&consumer, sh.tap, 0, NULL));
        CHECK(audio_live_tap_client(&sh, 1) == 1);
    }
    if (live.mic_state != LiveRunning || !sh.capturing || live.ns_restart ||
        live.ns_gen != sh.mic_ns_gen || completed == expected_runs() || live.cap.returned == returned) return;
    if (!returned) {
        before = calls;
        if (!completed) CHECK(!micns_start(&consumer, sh.tap));
        delivered = 0;
    }
    returned = live.cap.returned;
    float pcm[480];
    delivered += micns_read(&consumer, pcm, 480);
    if (returned < 64) return;

    const int hardware = variant == Preferred ? completed != 1 : variant == Disabled && completed == 1;
    CHECK(sh.mic_ns_active == hardware && !!(audio_tap_run(sh.tap) & PIANO_TAP_FLUENCE) == hardware);
    CHECK(delivered > 9600 && consumer.backend == (hardware ? MicNsAdsp : MicNsRnnoise));
    CHECK(hardware ? calls == before : calls > before);
    printf("graph %u request=%d starts=%u active=%d backend=%s rnnoise-calls=%u frames=%u\n",
           variant, sh.mic_ns, live.mic_starts, sh.mic_ns_active, micns_backend_name(consumer.backend), calls - before, delivered);
    ++completed;
    returned = 0;
    if (completed == expected_runs()) CHECK(audio_live_tap_client(&sh, -1) == 0);
    else CHECK(!audio_live_mic_ns_select(&sh, hardware ? MicNsCpu : MicNsFluence));
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    CHECK(preset_bytes > 100);
    g_in_channels = 2;
    g_dual_default = 1;
    ns_listener_state = 1;
    g_ns_listener = &ns_listener_state;
    const struct Scenario sc = {10, 0, 0, 300, 4800, AudioPortsUbuntu, 1, read_tap};
    for (variant = Preferred; variant <= Refused; ++variant) {
        ns_files();
        g_ns_on = variant != Missing;
        ns_case = variant == Disabled ? NsLive : NsBoot;
        g_setup = ns_installed_config;
        g_fail = variant == Refused ? "OPEN 0xb000003c" : NULL;
        completed = returned = 0;
        run(&sc);
        CHECK(completed == expected_runs());
        CHECK(!w.violations && !sh.mic_ns_active && !w.ns_open && !w.map_mic);
        micns_free(&consumer);
        ns_reset();
    }
    printf("PASS micns graph: %u checks across 8 capture runs\n", checks);
    return 0;
}
