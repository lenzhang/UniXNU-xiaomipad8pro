// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// AudioRecovery's unconfirmed close and next open on Piano's real graph owner.
#define main live_suite_main
#include <live_host.c>
#undef main

static unsigned stage;
static void reopen(uint32_t t)
{
    if (!stage && t >= 100) {
        device(1, 0);
        w.amplitude = 12000;
        w.sound_on = 1;
        stage++;
    } else if (stage == 1 && t >= 900) {
        CHECK(live.unmuted && w.map_spk);
        device(0, 0);
        stage++;
    } else if (stage == 2 && live.spk_state == LiveOff) {
        CHECK(!any_powered() && live.splan.seq.undo_errors && w.map_spk);
        device(1, 0);
        stage++;
    } else if (stage == 3 && live.unmuted && live.spk_starts == 2) {
        CHECK(!w.map_overlaps && w.map_spk == 1 && live.amps->configured == AUDIO_AMPS_ALL);
        CHECK(count_cmd("UNMAP 0x55", live_from()) == 2);
        CHECK(count_cmd("CLOSE 0x4001", live_from()) == 2);
        stage++;
    }
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    const struct Scenario sc = {9, 160, 6, 600, 8500, AudioPortsUbuntu, 0, reopen};
    g_fail = "UNMAP 0x55";
    g_drop = 1;
    run(&sc);
    CHECK(stage == 4 && !w.violations && !w.map_spk && live.amps->recoveries == 4);
    printf("reopen: PASS (%u checks)\n", checks);
}
