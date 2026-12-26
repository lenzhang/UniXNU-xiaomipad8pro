// SPDX-License-Identifier: GPL-2.0-or-later
// Run the actual cold session, live owner, graph undo and HAL producer.
// A successful WRITE_DONE alone is not sound. Check the chip model at playback.
#define main piano_audio_live_host_main
#include "live_host.c"
#undef main

static uint32_t seed = 248;
static unsigned random_word(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static struct {
    unsigned percent, reads, writes, read_lost, write_lost, silent, bursts;
    unsigned at, left, played, slots, stream, started, cold_ok, retries, mismatches;
} noise;

static void arm_burst(unsigned range)
{
    noise.at = 1 + random_word() % range;
    noise.left = 4 + random_word() % 11;
}

static int loss(uint8_t reg, int write)
{
    if (write) ++noise.writes;
    else ++noise.reads;
    if (noise.percent) {
        if (random_word() % 100 >= noise.percent) return 0;
    } else {
        if (noise.at && !--noise.at) ++noise.bursts;
        if (noise.at || !noise.left) return 0;
        --noise.left;
    }
    if (!write) {++noise.read_lost; return -1;}
    ++noise.write_lost;
    // Command ports can NACK. Split ordinary write losses between a NACK and
    // an ACK whose register never changed (including power, volume and mute).
    if (reg == FS19XX_REG_OTPACC || (random_word() & 1)) return -1;
    ++noise.silent;
    return 1;
}

static void playback(uint32_t t)
{
    if (!noise.stream) {
        noise.stream = 1;
        noise.cold_ok += session.result[5] == AudioLevelPassed;
        device(1, 0);
        w.sound_on = 1;
        w.amplitude = 12000;
    }
    if (!noise.started && live.amp_transition.phase == AudioAmpsStart) {
        noise.started = 1;
        if (!noise.percent) arm_burst(88);   // first I2S read through last unmute read-back
    }
    // Leave a clean observation interval after a full second under load.
    if (t >= 1000) fixture_bus_loss = 0;
}

static void played(uint64_t due, int32_t peak)
{
    (void)due;
    if (!peak || live.aborting || now_ms() - g_t0 < 1700) return;
    CHECK(live.unmuted && speaker_clock() && live.amps->started && all_unmuted());
    for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
        if (!(live.amps->started >> s & 1u)) continue;
        const struct Amp *a = &w.amp[s];
        const uint16_t *r = a->reg;
        CHECK(w.chan_sound[s] && a->released && r[FS19XX_REG_DIGSTAT] & FS19XX_DIGSTAT_DACRUN);
        CHECK(r[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE && r[FS19XX_REG_SYSCTRL] == FS19XX_SYSCTRL_ON);
        CHECK((r[FS19XX_REG_VOLCTRL] >> 8) == live.cfg.gain && !r[FS19XX_REG_OTPACC]);
        CHECK((r[FS19XX_REG_I2SCTRL] & 0xf800u) == 0x9800u && (r[FS19XX_REG_TSCTRL] & FS19XX_TSCTRL_TSEN));
        CHECK(r[FS19XX_REG_PLLCTRL1] == FS19XX_PLL1_6M144 && r[FS19XX_REG_PLLCTRL2] == FS19XX_PLL2_6M144 &&
              r[FS19XX_REG_PLLCTRL3] == FS19XX_PLL3_6M144);
        CHECK(r[FS19XX_REG_SPKCOEF] == 0xaa && r[0x1a] == a->address - 0x34 && r[0x1c] == a->address - 0x34 + 8 && r[0xbd] == 0x50);
    }
    ++noise.played;
    noise.slots = live.amps->started;
}

// Acknowledged power writes disappear for an entire stream. Once all four
// slots are waiting on the slow timer, reopen before any timer can expire.
static unsigned closed_at;
static int power_gone(uint8_t reg, int write)
{
    return write && reg == FS19XX_REG_PWRCTRL && live.amp_transition.phase == AudioAmpsStart;
}

static void reopen(uint32_t t)
{
    if (!closed_at && !live.amps->configured && live.spk_state == LiveDown && !live.amp_epoch_pending &&
        audio_amps_recover_wait(live.amps) > 500) {
        CHECK(!w.sound_periods && !live.amps->fault && live.amps->failed_starts >= AUDIO_AMPS);
        closed_at = t;
    }
    const int on = !closed_at || t >= closed_at + 100;
    fixture_bus_loss = !closed_at ? power_gone : 0;
    if (on != w.out_running) device(on, 0);
    w.sound_on = on;
    w.amplitude = 12000;
    if (closed_at && t >= closed_at + 900) CHECK(w.sound_periods && live.amps->started == AUDIO_AMPS_ALL);
}

static void next_stream(void)
{
    const struct Scenario sc = {10, 243, 1, 0, 4500, AudioPortsUbuntu, 0, reopen};
    run(&sc);
    CHECK(closed_at && closed_at < 3500 && !w.violations && !off_for_boot());
    for (unsigned s = 0; s < AUDIO_AMPS; ++s)
        CHECK(w.chan_sound[s] && session.amps.slot_failed[s] && session.amps.slot_recovered[s] && session.amps.old_mismatches[s] >= 8);
    printf("ACKed power losses: %u failed starts, four channels heard after reopen at %u ms\n", session.amps.failed_starts, closed_at + 100);
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 1);
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    const struct Scenario sc = {10, 243, 1, 0, 2000, AudioPortsUbuntu, 0, playback};
    next_stream();
    fixture_played = played;
    const unsigned rates[] = {2, 10, 0};
    for (unsigned k = 0; k < N(rates); ++k) {
        memset(&noise, 0, sizeof noise);
        noise.percent = rates[k];
        unsigned all = 0;
        for (unsigned i = 0; i < 1000; ++i) {
            noise.stream = noise.started = noise.played = noise.slots = 0;
            fixture_bus_loss = loss;
            if (!noise.percent) arm_burst(160);
            run(&sc);
            CHECK(noise.started && noise.played && !w.violations && !off_for_boot() && !session.amps.fault);
            all += noise.slots == AUDIO_AMPS_ALL;
            noise.retries += audio_amps_retries(&session.amps);
            for (unsigned s = 0; s < AUDIO_AMPS; ++s) {
                CHECK(session.amps.slot_tries[s]);
                noise.mismatches += session.amps.old_mismatches[s] + session.amps.amp[s].mismatches;
            }
        }
        CHECK(noise.cold_ok == 1000 && all == 1000);
        CHECK(noise.percent || noise.bursts == 2000);
        CHECK(noise.read_lost && noise.write_lost > noise.silent && noise.silent && noise.retries && noise.mismatches);
        printf("%s: 1000 cold (%u level 5 full), 1000 audible (%u all four), reads lost %u/%u writes lost %u/%u "
               "(%u silent) retries %u mismatches %u\n", noise.percent == 2 ? "loss 2%" : noise.percent ? "loss 10%" : "2000 bursts", noise.cold_ok, all, noise.read_lost, noise.reads,
               noise.write_lost, noise.writes, noise.silent, noise.retries, noise.mismatches);
    }
    printf("PASS amp loss: %u checks\n", checks);
    return 0;
}
