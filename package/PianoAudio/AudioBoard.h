// SPDX-License-Identifier: GPL-2.0-or-later
// PianoAudio levels 4-6, the kext side: the hardware AudioSession.c drives through AudioSessionOps (AudioBoard.cpp): the amplifiers'
// bit-banged bus on gpio64/65 and their reset lines, the TDM pins, the apps SMMU's entries for the DSP's PCM streams, the DMA buffers
// in PianoAudio's slice of the DSP-addressable memory, the VA macro and LPI pin loads, and the preset read from the ESP.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "AudioLive.h"

// Called by the live owner after its PM and ADSP observations, before either
// path chooses a graph. Published storage stays pinned. Never rebuild a running
// speaker plan or reset an amplifier here. Endfire uses the normal listener
// transition, including drain, close and unmap on an already open direct Mic.
static inline void audio_board_refresh(AudioLive *l, int input)
{
  AudioCalibration *c = l->ops.late;
  if (!c) return;
  const int paused = l->sleeping || l->held || l->sleep_failed || l->aborting || l->off;
  audio_calibration_tick(c, l->now, l->ledger_epoch, input, paused);
  if (paused || !c->pending) return;
  const AudioSessionOps *f = &c->files;
  if (l->spk_state == LiveDown && !l->amp_transition.phase && !l->amps->started) {
    audio_calibration_attach(c, l->amps);
    if (c->pending & AudioProtectionFiles) {
      const char *why = 0;
      if (l->spk && !l->prot_ready) {
        const int ok = !spk_params_parse(&l->spk->prot, f->spk_params, f->spk_params_bytes, &why) &&
                       !spk_re25_parse(&l->spk->prot, f->spk_re25, f->spk_re25_bytes, &why);
        __atomic_store_n(&l->prot_why, why, __ATOMIC_RELEASE);
        __atomic_store_n(&l->prot_ready, ok, __ATOMIC_RELEASE);
      }
      c->pending &= ~AudioProtectionFiles;
    }
    if (c->pending & AudioDolbyFile) {
      const char *why = 0;
      if (l->spk && !l->mip_ready) {
        const int ok = !spk_mip_parse(&l->spk->mip, f->spk_dolby, f->spk_dolby_bytes, &why);
        __atomic_store_n(&l->mip_why, why, __ATOMIC_RELEASE);
        __atomic_store_n(&l->mip_ready, ok, __ATOMIC_RELEASE);
      }
      c->pending &= ~AudioDolbyFile;
    }
  }
  if (c->pending & (AudioNsFile | AudioPdFile)) {
    if ((c->pending & AudioNsFile) && l->nst && !l->ns_ready) {
      l->ns_why = 0;
      const int ok = !mic_ns_parse(&l->nst->ns, f->mic_ns, f->mic_ns_bytes, &l->ns_why);
      __atomic_store_n(&l->ns_ready, ok, __ATOMIC_RELEASE);
    }
    if (c->fluence && l->ns_ready && __atomic_load_n(&l->sh->mic_ns, __ATOMIC_ACQUIRE) == MicNsFluence)
      c->fluence();
    c->pending &= ~(AudioNsFile | AudioPdFile);
  }
  if (!c->missing && !c->pending) l->ops.late = 0;
}

#ifdef __cplusplus

namespace pianoaudio {

struct BoardArgs {
  uint32_t level;       // the highest level that runs: the bus and the preset from 5, the SMMU and the DMA slice from 6
  uint32_t i2cSwap;     // 0: SDA on gpio64 (the DT's lane order), 1: on gpio65, 2: gpio64, and gpio65 once when no amplifier answers
  uint32_t i2cHalfUs;   // the software bus's half bit time (kI2cHalfUs)
  uint32_t smmu;        // 0: the SMMU is left alone (the streams must bypass already)
  int micRoute;        // level 10: initial signed capture route
  uint32_t micGain;     // level 10: the VA decimators' gain (AudioVa.h: 0..124, 84 = 0 dB; 0 means the default 124)
  bool lpiPlayback;
  void (*wakeOwner)();  // first newly available data wakes an already open stream
  int presetAny;        // same legacy ESP policy as level 5
};

// Fills the hardware half of ops (what the level needs; the rest stays null and the session reports it).
void boardSetup(AudioSessionOps &ops, const BoardArgs &args);
// The longest register transfer on the amplifiers' bus since boardBusMeasure (the live owner's start), in microseconds.
void boardBusMeasure();
uint32_t boardBusMaxUs();
// One sample per Fs19xxBus call, including every repeat. Keep the reset subset
// visible: Linux fs19xx_soft_reset deliberately ignores I2CR and the next read.
struct BoardBusCounts {
  uint32_t transfers, errors, noAcks, resetTransfers, resetNoAcks, recoveries;
};
struct BusMeter {
  BoardBusCounts totals;
  unsigned resetAddress;   // sole writer is the audio owner

  void record(uint8_t address, const uint8_t *out, unsigned len, int rc, bool nack)
  {
    const bool reset = len == 3 && out[0] == FS19XX_REG_PWRCTRL && out[1] == 0 &&
                       out[2] == FS19XX_PWRCTRL_I2CR && rc != FS19XX_BUS_INCOMPLETE;
    const bool follow = len == 1 && address == resetAddress && out[0] == FS19XX_REG_PWRCTRL;
    resetAddress = reset ? address : 0;
    __atomic_fetch_add(&totals.transfers, 1, __ATOMIC_RELAXED);
    if (rc) __atomic_fetch_add(&totals.errors, 1, __ATOMIC_RELAXED);
    if (nack) __atomic_fetch_add(&totals.noAcks, 1, __ATOMIC_RELAXED);
    if (reset || follow) {
      __atomic_fetch_add(&totals.resetTransfers, 1, __ATOMIC_RELAXED);
      if (nack) __atomic_fetch_add(&totals.resetNoAcks, 1, __ATOMIC_RELAXED);
    }
  }
  BoardBusCounts counts() const
  {
    // The sysctl also reads these while playback runs.
    return {__atomic_load_n(&totals.transfers, __ATOMIC_RELAXED), __atomic_load_n(&totals.errors, __ATOMIC_RELAXED),
            __atomic_load_n(&totals.noAcks, __ATOMIC_RELAXED), __atomic_load_n(&totals.resetTransfers, __ATOMIC_RELAXED),
            __atomic_load_n(&totals.resetNoAcks, __ATOMIC_RELAXED), __atomic_load_n(&totals.recoveries, __ATOMIC_RELAXED)};
  }
};
BoardBusCounts boardBusCounts();
void boardRequestFluence();
void boardFluenceState(char *line, size_t size);
// Live owner, at a released input boundary. This sets policy only, with no MMIO.
void boardSetMicRoute(int route, uint32_t generation);
// mic-gain1 (machdep.piano_audio_mic_gain): the VA decimators' gain for the NEXT Mic start (1..124 on
// the UCM scale, 84 = 0 dB); 0 returns to the boot's gain. A running capture keeps its gain. Policy only, no MMIO.
int boardSetMicGain(uint32_t gain);
uint32_t boardMicGainRequest();
// "boot B request R applied A (+D dB) starts N": what the last Mic start applied.
void boardMicGainState(char *line, size_t size);
// Preserve uncertain DMA backing and leave the TDM pins muxed if a powered amplifier still needs BCLK.
void boardTeardown(bool dmaUncertain, bool retainTdm);
// One line for ioreg: the bus, the preset, the SMMU, the slice.
void boardSummary(char *line, size_t size);

}  // namespace pianoaudio
#endif
