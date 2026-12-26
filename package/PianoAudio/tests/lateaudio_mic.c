// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real graph selector and HAL reader with synthetic PMNS, PCM and FS19xx data.
#define main piano_audio_live_host_main
#include "live_host.c"
#undef main

static int route;
static void select_route(AudioLiveConfig *c) {c->mic_route = route;}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 1);
    ns_files();
    g_ns_on = g_dual_default = 1;
    g_in_channels = 2;
    const struct Scenario va = {10, 0, 0, 0, 3500, AudioPortsUbuntu, 1, mic_only};
    for (route = -1; route <= 6; route += route < 0 ? 1 : 2) {
        g_setup = select_route;
        run(&va);
        printf("VA route %d: %u Endfire opens\n", route, w.ns_opens);
        CHECK(!w.violations && !w.map_overlaps && w.mic_ok > 48000 && !w.mic_bad);
        CHECK(live.ns_ready && w.ns_opens == (unsigned)(route == -1 || route == 0));
    }
    // A dual HAL connection can outlive a change to quad at a new graph start.
    // Both samples of every frame must come from that frame, including the zero tail.
    g_quad = 1;
    g_dual_ok = g_dual_bad = 0;
    const struct Scenario tx = {10, 0, 0, 0, 3500, AudioPortsUbuntu, 1, quad_boot};
    run(&tx);
    printf("TX quad to dual HAL: %u pairs, %u bad frames\n", g_dual_ok, g_dual_bad);
    CHECK(!w.violations && !w.ns_opens && !live.ns_starts && live.ns_ready);
    CHECK(g_dual_ok > 48000 && !g_dual_bad && !w.mic_bad);
    const int16_t src[8] = {11, 12, 13, 14, 21, 22, 23, 24};
    for (int mute = 0; mute <= 1; ++mute) {
        audio_live_shared_init(&sh, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
        CHECK(!audio_ring_init(&sh.in, g_in_ring, AUDIO_LIVE_MIC_RING, 4));
        audio_live_input_control(&sh, 100, mute);
        sh.input_primed = sh.capturing = 1;
        CHECK(audio_ring_write(&sh.in, src, 2) == 2);
        int16_t dst[7] = {-1, -1, -1, -1, -1, -1, -1};
        CHECK(audio_live_capture(&sh, dst, 3, 2) == 2);
        for (unsigned i = 0; i < 6; ++i) CHECK(dst[i] == (mute || i >= 4 ? 0 : src[4 * (i / 2) + i % 2]));
        CHECK(dst[6] == -1 && !sh.input_hal.mute_nonzero);
    }
    printf("PASS lateaudio mic: %u checks\n", checks);
    return 0;
}
