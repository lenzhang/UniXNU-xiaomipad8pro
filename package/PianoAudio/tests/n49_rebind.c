// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
#define main live_suite_main
#include <live_host.c>
#undef main
#include "n49_stream.h"

static AudioLink link;
static AudioInbox inbox;
static unsigned stage, probes, input_first;
static unsigned stopped;
static void on_stop(void *ctx, uint32_t epoch)
{
    (void)ctx;
    CHECK(epoch == sh.epoch);
    ++stopped;
}

static int spf(void *ctx, const uint8_t *data, uint32_t length)
{
    (void)ctx;
    GprPacket q;
    CHECK(gpr_decode(data, length, &q) == GprOk && q.opcode == GPR_OP_APM_GET_SPF_STATE);
    ++probes;
    GprPacket r = {.dst_domain = q.src_domain, .src_domain = q.dst_domain, .src_port = q.dst_port,
                   .dst_port = q.src_port, .opcode = GPR_OP_APM_SPF_STATE, .token = q.token};
    uint8_t b[GPR_MAX_PACKET];
    uint32_t ready = 1;
    CHECK(!audio_inbox_put(&inbox, b, gpr_encode(b, sizeof b, &r, &ready, sizeof ready)));
    return 0;
}

static void duplex(uint32_t t)
{
    if (!stage) {
        audio_link_init_ports(&link, AudioPortsUbuntu, 0, 0, 0);
        link.guard = guard;
        link.state = AlReady;
        live.guard = &link.guard;
        CHECK(audio_link_observe(&link, 1, &w.o) == AudioLinkBack);
        live.cfg.output.stopped = on_stop;
        device(1, 1);
        w.sound_on = 1;
        w.amplitude = 12000;
        ++stage;
    } else if (stage == 1 && t >= 1200) {
        CHECK(live.unmuted && sh.capturing && w.map_mic && w.map_spk);
        const uint32_t down = audio_channel_state(1, 0);
        ++w.o.link_generation;
        w.o.dsp_up = 0;
        CHECK(audio_live_channel(&live, &link, &inbox, down, &w.o, now_ms()) == AudioLinkLost);
        CHECK(!any_powered() && !sh.capturing && !sh.accepting && !live.finished && va_abandons == 1);
        CHECK(!audio_live_channel(&live, &link, &inbox, down, &w.o, now_ms()));
        CHECK(stopped == 1);
        CHECK(live.splan.seq.mapping_uncertain && live.mplan.seq.mapping_uncertain);
        // The DSP reset discards maps, queued replies and clock votes.
        w.nq = w.outstanding = w.va_votes = w.va_mclk = w.va_on = w.clock_on = 0;
        w.mic_started = w.cap_started = w.mic_prepared = w.cap_prepared = 0;
        w.str_open = w.str_started = w.dev_started = w.map_mic = w.map_spk = 0;
        memset(w.vote_on, 0, sizeof w.vote_on);
        memset(w.slot_busy, 0, sizeof w.slot_busy);
        w.cap_until_us = w.play_until_us = w.now_us;
        if (input_first) device(0, 1);
        live.ops.send = spf;
        w.o.dsp_up = 1;
        const uint32_t up = audio_channel_state(down, 1);
        CHECK(audio_live_channel(&live, &link, &inbox, up, &w.o, now_ms()) == AudioLinkBack);
        CHECK(probes == 1 && link.state == AlQuerying && !live.splan.active && !live.mplan.active);
        CHECK(!audio_live_channel(&live, &link, &inbox, up, &w.o, now_ms()));
        CHECK(link.state == AlReady && !live.splan.seq.mapping_uncertain && !live.mplan.seq.mapping_uncertain);
        live.ops.send = dsp_send;
        w.wake = 1;
        ++stage;
    } else if (stage == 2 && input_first && t >= 1900 && !w.out_running) {
        CHECK(sh.capturing && live.amps->configured == AUDIO_AMPS_ALL && !any_powered());
        device(1, 1);
    } else if (stage == 2 && t >= 2600) {
        CHECK(live.unmuted && sh.capturing && live.mic_starts == 2 && live.spk_starts == 2);
        CHECK(live.pump.returned > 20 && live.cap.returned > 20 && live.amps->configured == AUDIO_AMPS_ALL);
        ++stage;
    }
}

int main(void)
{
    fixture_session_setup = normal_boot;
    g_setup = paced_config;
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    const struct Scenario sc = {10, 160, 6, 600, 3000, AudioPortsUbuntu, 0, duplex};
    for (input_first = 0; input_first <= 1; ++input_first) {
        stage = probes = stopped = 0;
        run(&sc);
        CHECK(anchors == 2 && stage == 3 && !w.violations && !w.map_spk && !w.map_mic);
    }
    printf("rebind: PASS (%u checks)\n", checks);
}
