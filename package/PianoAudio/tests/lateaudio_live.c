// SPDX-License-Identifier: GPL-2.0-or-later
// Simulated time and storage. The owner, epoch handling, DSP undo, FS19xx
// bus, register verification and both HAL producers are the normal live fixture.
#define main piano_audio_live_host_main
#include "live_host.c"
#undef main

static AudioCalibration late;
static uint32_t bytes, stage, loads, since, tries, misses;
static int listener;
static void request(void) {++loads;}
static void available(unsigned mask)
{
    CHECK(late.state == AudioReading && !(mask & ~late.missing));
    if (mask & AudioPresetFile) CHECK(!audio_calibration_preset(&late, preset, bytes));
    if (mask & AudioProtectionFiles) {
        late.files.spk_params = g_spk_file;
        late.files.spk_params_bytes = g_spk_bytes;
        late.files.spk_re25 = g_spk_re25;
        late.files.spk_re25_bytes = g_re25_bytes;
    }
    if (mask & AudioDolbyFile) {
        late.files.spk_dolby = g_mip_file;
        late.files.spk_dolby_bytes = g_mip_bytes;
    }
    if (mask & AudioNsFile) {
        late.files.mic_ns = g_ns_file;
        late.files.mic_ns_bytes = g_ns_file_bytes;
        g_ns_on = 1;   // let the DSP model verify the staged model bytes
    }
    late.delivered = mask;
    __atomic_store_n(&late.state, AudioDelivered, __ATOMIC_RELEASE);
    w.wake = 1;
}
static void config(AudioLiveConfig *c)
{
    c->mic_route = 0;
    memset(&g_ns_state, 0, sizeof g_ns_state);
    c->mic_ns_state = &g_ns_state;
    session.ops.late = &late;
    session.ops.mic_ns_listener = late.missing & AudioPdFile ? &listener : 0;
}
static void setup(unsigned missing)
{
    bytes = sfsm_build(preset, sizeof preset, 1);
    preset_bytes = missing & AudioPresetFile ? 0 : bytes;
    stage = loads = since = tries = misses = listener = 0;
    spk_reset(); spk_files(); mip_files(); ns_reset(); ns_files();
    g_spk = 3; g_miplay = 1;
    g_spk_files = !(missing & AudioProtectionFiles);
    g_mip_files = !(missing & AudioDolbyFile);
    g_setup = config;
    g_in_channels = 2;
    g_dual_default = 1;
    late = (AudioCalibration){.missing = missing, .preset_any = 1, .wake = request};
}
static void play(int out, int in)
{
    if (out != w.out_running || in != w.in_running) device(out, in);
    w.amplitude = 12000;
    w.sound_on = out;
}
static void check_output(unsigned mask, int protection, int dolby)
{
    CHECK(live.spk_state == LiveRunning && live.unmuted && all_unmuted());
    CHECK(live.amps->started == mask && live.prot_active == protection && live.mip_active == dolby);
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        if (!(mask >> i & 1u)) {CHECK(!w.amp[i].released); continue;}
        const uint16_t *r = w.amp[i].reg;
        CHECK(w.chan_sound[i] && r[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE);
        CHECK(r[FS19XX_REG_DIGSTAT] & FS19XX_DIGSTAT_DACRUN);
        CHECK((r[FS19XX_REG_VOLCTRL] >> 8) == (protection ? FS19XX_GAIN_CAP_PROTECTED : FS19XX_GAIN_CAP));
    }
}
static void miss_once(void)
{
    if (live.amp_transition.phase == AudioAmpsStart && misses < live.spk_starts) {
        ++misses;
        w.miss[0] = 1;
    }
}

// Leave output continuously open across the old deadlines. A short copy
// cannot release any chip. Both this start and the next lose a register access.
static void late_preset(uint32_t t)
{
    play(t < 129000 || t >= 139000, 0);
    if (late.state == AudioReading && !stage) {
        CHECK(!live.amps->preset_data && !live.amps->attempts && !any_powered());
        if (t >= 121000) {
            CHECK(audio_calibration_preset(&late, preset, bytes - 1) == AudioPresetBadContainer);
            CHECK(!late.files.preset && !w.sound_periods);
            stage = 1;
        } else available(0);
    }
    if (stage == 1 && t >= 127000) {
        CHECK(!live.amps->attempts && w.out_running && !live.spk_starts && loads > 2);
        available(AudioPresetFile | AudioProtectionFiles | AudioDolbyFile);
        stage = 2;
    }
    miss_once();
    if (stage == 2 && t >= 128500) {
        check_output(15, 1, 1);
        CHECK(live.amps->recoveries == 4 && live.spk_starts == 1);
        stage = 3;
    }
    if (stage == 3 && t >= 140500) {
        check_output(15, 1, 1);
        CHECK(live.spk_starts == 2 && misses == 2 && audio_amps_retries(live.amps) >= 2);
        stage = 4;
    }
}

// A present preset but one missing amp. The current lower-cap graph stays
// untouched when protection arrives. Recover the fourth slot on reopen.
static void missing_amp(AudioSessionConfig *c) {(void)c; w.amp[1].present = 0;}
static void partial(uint32_t t)
{
    play(t < 33000 || (t >= 35000 && t < 37500) || t >= 39500, 0);
    if (!stage && t >= 32000) {
        check_output(13, 0, 0);
        CHECK(!live.prot_ready && w.out_running);
        available(AudioProtectionFiles);
        w.amp[1].present = 1;
        stage++;
    }
    if (stage == 1 && t >= 32600) {
        check_output(13, 0, 0);
        CHECK(live.spk_starts == 1 && !live.prot_starts);
        stage++;
    }
    if (stage == 2 && t >= 36500) {
        check_output(15, 1, 0);
        CHECK(live.amps->slot_recovered[1] && live.prot_starts == 1 && !live.mip_ready);
        available(AudioDolbyFile);
        stage++;
    }
    if (stage == 3 && t >= 37200) {check_output(15, 1, 0); stage++;}
    if (stage == 4 && t >= 41000) {check_output(15, 1, 1); stage++;}
}

// Data can finish while parked. Do not attach or touch the bus until wake.
// A running Mic excludes the sleeping amp reset/probe sequence. It can
// upgrade its own direct plan via a clean unmap without closing the client.
static void duplex(uint32_t t)
{
    play(1, t < 38000);
    if (!stage && t >= 31000) {
        CHECK(sh.capturing && !sh.mic_ns_active && !live.amps->attempts);
        audio_live_sleep(&live, 1);
        stage++;
    }
    if (stage == 1 && live.parked) {
        CHECK(!w.map_mic && !any_powered() && late.paused);
        available(AudioPresetFile | AudioNsFile);
        since = t; tries = w.transfers;
        stage++;
    }
    if (stage == 2 && t - since > 200) {
        CHECK(live.parked && !live.amps->preset_data && !live.ns_ready && w.transfers == tries);
        CHECK(!audio_live_rearm(&live));
        stage++;
    }
    if (stage == 3 && t >= 34000) {
        CHECK(sh.capturing && live.ns_ready && !sh.mic_ns_active && !live.amps->attempts);
        CHECK(live.amps->preset_data && w.transfers == tries);
        available(AudioPdFile);
        listener = 1;
        stage++;
    }
    if (stage == 4 && t >= 35000) {
        CHECK(sh.mic_ns_active && w.ns_opens == 1 && w.map_mic && w.mic_ok > 48000);
        CHECK(!live.amps->attempts && !w.violations && !w.map_overlaps);
        CHECK(count_cmd("UNMAP 0x77", live_from()) == 2);
        stage++;
    }
    if (stage == 5 && t >= 40500) {
        check_output(15, 1, 1);
        CHECK(!w.map_mic && !sh.mic_ns_active && !live.sleep_failed);
        stage++;
    }
}

// A valid file wrapper does not make an out-of-range Re25 safe. Late
// PMNS on a DSP with its own module still needs a readiness transition.
static void external_module(uint32_t t)
{
    play(t >= 2000, 1);
    if (!stage && t >= 1000) {
        CHECK(sh.capturing && !sh.mic_ns_active && !live.ops.mic_ns_listener);
        put32(g_spk_re25, SPK_RE25_MIN - 1);
        available(AudioProtectionFiles | AudioNsFile);
        stage++;
    }
    if (stage == 1 && t >= 1800) {
        CHECK(sh.mic_ns_active && live.ns_starts == 1 && live.mic_starts == 2);
        CHECK(count_cmd("UNMAP 0x77", live_from()) == 1);
        CHECK(!live.prot_ready && live.prot_why && live.mip_ready);
        stage++;
    }
    if (stage == 2 && t >= 3000) {
        check_output(15, 0, 0);
        CHECK(!live.prot_starts && !live.mip_starts && sh.mic_ns_active);
        stage++;
    }
}

// Storage answers, and has no data for this tablet: the reason is kept, nothing is read again, and the speaker plays on the passthrough
// graph under its lower cap for as long as it is asked to, whatever gain is requested.
static void nothing(uint32_t t)
{
    play(1, 0);
    if (!stage && t >= 2500) {
        check_output(15, 0, 0);
        late.files.spk_why = late.files.spk_dolby_why = "nothing of this tablet";
        late.delivered = AudioProtectionFiles | AudioDolbyFile;
        __atomic_store_n(&late.state, AudioDelivered, __ATOMIC_RELEASE);
        w.out_running = 1;
        w.wake = 1;
        stage++;
    }
    if (stage == 1 && t >= 6000) {
        device(0, 0);
        w.sound_on = 0;
        stage++;
    }
    if (stage == 2 && t < 9000) {device(0, 0); w.sound_on = 0;}
    if (stage == 2 && t >= 12000) {
        check_output(15, 0, 0);
        CHECK(live.spk_starts == 2 && !live.prot_starts && !live.mip_starts && !live.prot_ready && !live.mip_ready);
        CHECK(!strcmp(live.prot_why, "nothing of this tablet") && !strcmp(live.mip_why, "nothing of this tablet"));
        tries = loads;
        CHECK(!audio_live_gain_select(&sh, FS19XX_GAIN_CAP_PROTECTED));
        stage++;
    }
    if (stage == 3 && t >= 140000) {
        check_output(15, 0, 0);
        CHECK(loads == tries && !live.ops.late);
        stage++;
    }
}

static void exercise(unsigned end, void (*hook)(uint32_t), unsigned expected)
{
    const struct Scenario sc = {10, 243, 1, 600, end, AudioPortsUbuntu, 1, hook};
    run(&sc);
    CHECK(stage == expected && !w.violations && !w.map_overlaps && !off_for_boot());
    CHECK(!live.amps->fault && !late.missing && !late.pending);
    printf("stages %u reads %u speaker starts %u protected %u Dolby %u Endfire %u sound periods %llu\n",
           stage, loads, live.spk_starts, live.prot_starts, live.mip_starts, live.ns_starts, (unsigned long long)w.sound_periods);
}

int main(void)
{
    setup(AudioPresetFile | AudioProtectionFiles | AudioDolbyFile);
    exercise(141000, late_preset, 4);
    setup(AudioProtectionFiles | AudioDolbyFile);
    fixture_session_setup = missing_amp;
    exercise(42000, partial, 5);
    fixture_session_setup = 0;
    setup(AudioPresetFile | AudioNsFile | AudioPdFile);
    exercise(41000, duplex, 6);
    setup(AudioProtectionFiles | AudioNsFile);
    exercise(4000, external_module, 3);
    setup(AudioProtectionFiles | AudioDolbyFile);
    exercise(141000, nothing, 4);
    printf("PASS lateaudio live: %u checks\n", checks);
    return 0;
}
