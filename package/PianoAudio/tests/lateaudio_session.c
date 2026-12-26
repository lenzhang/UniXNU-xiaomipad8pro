/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Late FS19xx handoff, without a bus transfer or real tuning. */
#include <stdio.h>
#include "AudioSession.h"
#include "PianoFwSets.h"
#include "synthetic_fsm.h"

static unsigned checks, wakes;
#define CHECK(x) do { if (!(x)) {fprintf(stderr, "failed at %d: %s\n", __LINE__, #x); return 1;} ++checks; } while (0)
static void wake(void) {++wakes;}

int main(void)
{
    AudioCalibration c = {.missing = AudioPresetFile | AudioProtectionFiles, .wake = wake};
    const uint32_t t = UINT32_MAX - 100;
    audio_calibration_tick(&c, t, 0, 0, 0);
    CHECK(wakes == 1 && c.state == AudioReading);
    audio_calibration_tick(&c, t + 1, 0, 0, 0);
    CHECK(wakes == 1);
    __atomic_store_n(&c.state, AudioDelivered, __ATOMIC_RELEASE);
    audio_calibration_tick(&c, t + 1999, 0, 0, 0);
    CHECK(wakes == 1 && c.state == AudioWaiting);
    audio_calibration_tick(&c, t + 2000, 0, 0, 0);
    CHECK(wakes == 2);
    __atomic_store_n(&c.state, AudioDelivered, __ATOMIC_RELEASE);
    audio_calibration_tick(&c, t + 2100, 1, 0, 0);
    CHECK(wakes == 3);
    __atomic_store_n(&c.state, AudioDelivered, __ATOMIC_RELEASE);
    audio_calibration_tick(&c, t + 2200, 1, 1, 0);
    CHECK(wakes == 4);
    uint8_t data[1024];
    const uint32_t size = sfsm_build(data, sizeof data, 0);
    piano_fwset_use(0);
    CHECK(audio_calibration_preset(&c, data, size) == AudioPresetNotStock);
    CHECK(!c.files.preset);
    piano_fwset_use("test");
    CHECK(audio_calibration_preset(&c, data, size - 1) == AudioPresetBadContainer);
    data[size-1] ^= 1;
    c.preset_any = 1;
    CHECK(audio_calibration_preset(&c, data, size) == AudioPresetBadContainer);
    CHECK(!c.files.preset);
    data[size-1] ^= 1;
    c.preset_any = 0;
    CHECK(!audio_calibration_preset(&c, data, size) && audio_preset_known_set());
    c.delivered = AudioPresetFile;
    __atomic_store_n(&c.state, AudioDelivered, __ATOMIC_RELEASE);
    audio_calibration_tick(&c, 130000, 2, 1, 1);
    CHECK(wakes == 4 && c.paused && !c.pending);
    audio_calibration_tick(&c, 131000, 2, 1, 0);
    CHECK(wakes == 5 && c.missing == AudioProtectionFiles && c.pending == AudioPresetFile);
    static const Fs19xxBus bus = {0};
    AudioAmps amps = {.io.bus = &bus, .fault = 1, .fault_bits = {8}, .started = 2, .losses = 3};
    audio_calibration_attach(&c, &amps);
    CHECK(!amps.preset_data);
    amps.started = 0;
    audio_calibration_attach(&c, &amps);
    CHECK(amps.preset_data == data && amps.preset_bytes == size && !c.pending);
    CHECK(amps.fault == 1 && amps.fault_bits[0] == 8 && amps.losses == 3 && audio_amps_recover_due(&amps, 15) == 1);
    c.delivered = AudioProtectionFiles;
    __atomic_store_n(&c.state, AudioDelivered, __ATOMIC_RELEASE);
    audio_calibration_tick(&c, 132000, 3, 1, 0);
    CHECK(!c.missing && wakes == 5 && c.pending == AudioProtectionFiles);
    printf("PASS lateaudio session: %u checks\n", checks);
    return 0;
}
