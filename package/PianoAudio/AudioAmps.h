/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Level 5: piano's four FS19xx amplifiers as one group, on Fs19xx.h's core: out of reset, probed, the vendor preset checked and each
 * amplifier configured from its block, powered down and muted; their status; and for the test tone (level 7) the start at a test gain,
 * the unmute, the group check and the way back: muted, powered down, held in reset.
 *
 * The preset (foursemi/piano/fs19xx.fsm, odm_a) is data read at run time from the owner's own copy on the ESP (AudioPreset.h): never
 * committed, never disassembled. It is taken only when it is the stock file Ubuntu runs (size and SHA-256, AudioSha256.h), unless the
 * owner says otherwise; whatever it holds, Fs19xx.c's filter keeps every amplifier powered down, muted and capped while it is applied.
 *
 * The rules of this file: each amplifier stands alone, as each has its own driver instance in the reference (Linux fs19xx.c). One that
 * does not answer after the bounded retries, or whose state is not what it was told, is LOST: held in reset (silent) at once, the
 * others go on, and audio_amps_recover brings it up again later from its reset line. One whose STATUS shows an electrical fault is held
 * in reset for the rest of the boot. Only an amplifier that answered, took its preset and read back powered down (`configured`) is
 * ever started. No amplifier is powered up except by the group start paths, which leave the DACs muted. The test gain is FS19XX_GAIN_TEST
 * (160, -35.6 dB). Live gain is capped at 231 without protection and at the core's hard limit of 243 with protection.
 * at the end they are held in reset (hardware shutdown), as Ubuntu leaves them unbound.
 * Portable C, new code for PianoAudio: the bus, the reset lines and the sleeps are the owner's. */
#ifndef PIANO_AUDIO_AMPS_H
#define PIANO_AUDIO_AMPS_H
#include <stddef.h>
#include <stdint.h>
#include "Fs19xx.h"
#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_AMPS 4u
#define AUDIO_AMPS_ALL ((1u << AUDIO_AMPS) - 1u)
/* In TDM slot order: top left, top right, bottom left, bottom right (landscape, camera up): AudioHw.h kAmps, the DT's codec order. */
#define AUDIO_AMP_ADDRESSES {0x35u, 0x37u, 0x34u, 0x36u}
#define AUDIO_AMPS_TEST_GAIN FS19XX_GAIN_TEST
#define AUDIO_PRESET_MAX_BYTES 65536u     /* the stock file is 4348 bytes */

enum {AudioPresetOk = 0, AudioPresetMissing = 1, AudioPresetTooBig = 2, AudioPresetNotStock = 3, AudioPresetBadContainer = 4};
/* The bounded retry of the single transfers (status, gain, transitions): the first try, then this many more, this far apart. */
#define AUDIO_AMPS_RETRIES 3u
#define AUDIO_AMPS_RETRY_MS 5u
/* A lost amplifier is tried again at once, then after 2, 4, ... 64 s; once extra on each new speaker epoch. One that
 * then stayed up this long begins again at once when it is lost once more. */
#define AUDIO_AMPS_AGAIN_MS 2000u
#define AUDIO_AMPS_AGAIN_MAX_MS 64000u
#define AUDIO_AMPS_STEADY_MS 120000u
enum {AudioAmpsVerify = 1, AudioAmpsOk = 0, AudioAmpsErrMissing = -1, AudioAmpsErrPreset = -2, AudioAmpsErrBlock = -3, AudioAmpsErrConfigure = -4,
      AudioAmpsErrState = -5, AudioAmpsErrStart = -6, AudioAmpsErrBus = -7};

typedef struct {
    void *owner;
    const Fs19xxBus *bus;
    /* The reset line of the amplifier in this slot (active low): release 1 drives it high (out of shutdown), 0 low (held in
     * shutdown). 0, or an error. */
    int (*reset)(void *owner, unsigned slot, int release);
} AudioAmpsIo;

typedef struct {
    AudioAmpsIo io;
    Fs19xx amp[AUDIO_AMPS];
    int probe[AUDIO_AMPS], find[AUDIO_AMPS], config[AUDIO_AMPS];   /* each amplifier's last result (Fs19xx*, Fsm*) */
    unsigned present, configured, started;  /* bit per slot; includes partially started slots until a stepped transition settles */
    unsigned fault;                         /* held in reset for the boot: an electrical fault */
    uint16_t differs[AUDIO_AMPS];           /* the last check: STATUS bits in which each differed (not the clock's) */
    uint16_t fault_bits[AUDIO_AMPS], fault_value[AUDIO_AMPS];  /* independent electrical signatures, one per latched slot */
    unsigned boot;                          /* the slots level 5 configured and read back powered down */
    int released;                                                    /* the reset lines were driven high */
    int preset, preset_fsm, stock;                                   /* the preset's verdict (AudioPreset*), fsm_check's, stock 1/0 */
    uint32_t preset_bytes;
    const uint8_t *preset_data;             /* the checked preset (null: refused or none; nothing can be brought up again) */
    Fs19xxStatus status[AUDIO_AMPS], first[AUDIO_AMPS];
    int have_first;
    unsigned reset_errors, off_errors;      /* cumulative diagnostics */
    unsigned reset_pending;                 /* failed reset, awaiting a complete bring-up and powered-down read-back */
    uint32_t now_ms;                        /* the owner's clock, set before it calls (losses and recovery times) */
    uint32_t retries, losses, attempts, recoveries;   /* this boot; audio_amps_retries adds the core's own */
    uint32_t starts, failed_starts;         /* the live path's power-ups; those that lost an amplifier */
    /* Cumulative per-slot configuration and power-up attempts, rescues, exhausted losses. */
    uint32_t slot_tries[AUDIO_AMPS], slot_recovered[AUDIO_AMPS], slot_failed[AUDIO_AMPS];
    uint32_t old_mismatches[AUDIO_AMPS];
    uint32_t old_transfers[AUDIO_AMPS], old_errors[AUDIO_AMPS];   /* the core's counts before each amplifier was last brought up */
    uint32_t lost_ms;                       /* the last loss */
    int lost_slot;                          /* its slot, -1: none this boot */
    uint32_t next_ms[AUDIO_AMPS], up_ms[AUDIO_AMPS];
    uint8_t tries[AUDIO_AMPS];              /* recovery attempts since it last stayed up */
} AudioAmps;

void audio_amps_init(AudioAmps *g, const AudioAmpsIo *io);
const char *audio_amp_name(unsigned slot);
uint8_t audio_amp_address(unsigned slot);

/* The preset as read: AudioPresetOk, or why it is refused. any: a valid container that is not the stock file is taken. */
int audio_preset_check(const uint8_t *data, uint32_t size, int any, int *fsm_error, int *stock);
const char *audio_preset_error(int error);
/* 1 when the preset checked last was taken because the active known set pins it (piano-fwset, firmware/known-sets/
 * README.md) rather than because it is the stock file this build pins; the caller names the file and the set once.
 * 0 for the stock file, for piano-audio-preset-any=1 and for every refusal. */
int audio_preset_known_set(void);
const char *audio_amps_error(int error);

/* The reset lines held low 10 ms, then released; 5 ms later each amplifier probed (DEVID polled for up to 100 ms). Returns the slots
 * that answered as an FS19xx (bit per slot). */
unsigned audio_amps_probe(AudioAmps *g);
/* The preset checked, then the block of each amplifier that answered found and applied (soft reset, coefficient, common table, music
 * scene, shut down). AudioAmpsOk when all four are configured, otherwise the first error; the ones that were configured stay
 * (`configured`), the others are lost. A refused preset holds all four in reset. preset stays in use: audio_amps_recover. */
int audio_amps_configure(AudioAmps *g, const uint8_t *preset, uint32_t size, int any);
/* The status of the amplifiers that are present (into g->status). Returns the slots whose reads failed. The first read after audio_amps_configure is the read-back (Fs19xx.h fs19xx_read_status): an amplifier
 * that stays silent is brought up again on its reset line (the bus's reset_line: the owner's GPIO) and read once more. */
unsigned audio_amps_read(AudioAmps *g);
/* Private snapshot of the started amplifiers (of `only`, when not 0), one transaction per call. 0: more,
 * 1: complete and published, AUDIO_AMPS_POLL_BUS: a read failed on the bus (transport only: NACK, line held low, stretch
 * timeout); nothing advanced or published, bus_slot/bus_field name it and the next call reads the same field again. Zero before
 * starting/restarting. */
#define AUDIO_AMPS_POLL_BUS (-2)
typedef struct {
    Fs19xxStatus status[AUDIO_AMPS];
    unsigned next, only;
    unsigned bus_slot, bus_field;
} AudioAmpsPoll;
int audio_amps_poll(AudioAmps *g, AudioAmpsPoll *poll);
/* After audio_amps_read: every configured amplifier powered down (PWDN set). */
int audio_amps_all_down(const AudioAmps *g);
/* The boot test's: power all four configured amplifiers up, muted, at min(gain, AUDIO_AMPS_TEST_GAIN). 0; or all of them shut down again. */
int audio_amps_start(AudioAmps *g, unsigned gain);
/* The boot test's group start with an explicit cap. Runtime power uses
 * the transition below so it can keep servicing PCM. */
int audio_amps_start_capped(AudioAmps *g, unsigned gain, unsigned cap);
/* The live path's transitions. Every step sends at most ONE register transfer (the bus is bit-banged: the caller spins for all of it),
 * so the owner sees PCM, a stop, a sleep and the guard between any two registers. begin_* replaces a transition that is under way: a
 * stop may arrive after any transfer of a start, and locks the OTP again first when the start had it open. The register order and
 * the three waits are fs19xx_start's and fs19xx_shutdown's. phase is AudioAmpsIdle when the transition is over; result says how.
 * The clock is monotonic microseconds and is sampled again after each transfer that a wait follows. */
#define AUDIO_AMPS_BCLK_SETTLE_US 5000u
enum {AudioAmpsIdle, AudioAmpsStart, AudioAmpsStartFinish, AudioAmpsCheckMuted, AudioAmpsUnmute, AudioAmpsMute, AudioAmpsStopMute, AudioAmpsStopRelock,
      AudioAmpsStopBegin, AudioAmpsStopFinish};
typedef struct {
    uint64_t step_us;
    uint64_t ready_us[AUDIO_AMPS];
    unsigned phase, slot, gain, bad, transfers;
    unsigned tries;               /* failed tries of the transfer that is next */
    unsigned retried, restarted;  /* slots with a transport retry, slots with a full power-up replay */
    unsigned restart_phase;       /* single-chip shutdown in progress, resume this start phase */
    int confirming;               /* repeat a known electrical signature before unmuting */
    int settled;                  /* this slot's settle time was noted already */
    uint32_t min_settle_us;
    int result;
} AudioAmpsTransition;
/* The transitions run on the configured amplifiers (start) or the started ones. A transfer that fails is sent again AUDIO_AMPS_RETRIES
 * times, AUDIO_AMPS_RETRY_MS apart. A start also gets one local shutdown and power-up replay before loss. A start, a mute or an unmute ends there with the
 * error; a stop goes on with the others and ends with AudioAmpsErrBus. */
void audio_amps_begin_start(AudioAmps *g, AudioAmpsTransition *t, unsigned gain, unsigned cap, uint64_t bclk_ready_us);
/* Mute all, then power each down. An amplifier whose reset line fails too ends the stop with the whole group told to reset. */
void audio_amps_begin_stop(AudioAmps *g, AudioAmpsTransition *t);
/* The started amplifiers' DACs (they stay powered up, the stream's zeros keep their clocks). On an error the caller stops them. */
void audio_amps_begin_mute(AudioAmps *g, AudioAmpsTransition *t);
void audio_amps_begin_unmute(AudioAmps *g, AudioAmpsTransition *t);
void audio_amps_step(AudioAmps *g, AudioAmpsTransition *t, uint64_t (*clock_us)(void *), void *ctx);
/* Terminal fail-safe. Assert reset without waiting for register I/O or a deadline. */
void audio_amps_reset(AudioAmps *g);
/* One amplifier's playing gain: one transfer, repeat on AudioAmpsVerify for read-back; a slot that is not started is Ok. The owner tries a failed one again, then drops it. */
int audio_amps_try_gain_slot(AudioAmps *g, unsigned slot, unsigned gain, unsigned cap);
/* The boot test's unmute of the started amplifiers; on a bus error all are muted and powered down again. */
int audio_amps_unmute(AudioAmps *g);
/* After audio_amps_read or a complete poll while playing: the started slots that look wrong (fs19xx_group_check against the first good
 * reading after the unmute, which this call takes). One reading proves nothing: the owner reads those slots once more. *electrical (may
 * be null): the ones among them with an electrical fault. */
unsigned audio_amps_check(AudioAmps *g, unsigned *electrical);
/* This amplifier is not used until audio_amps_recover brings it back (fault: not in this boot): its reset line asserted, everything
 * known about it dropped. 0, or -1 when the reset line failed (then it still counts as started if it was: its registers are the only way
 * left to silence it). */
int audio_amps_lose(AudioAmps *g, unsigned slot, int fault);
/* The lost amplifier whose turn it is to be tried again now, or -1. fresh: slots still owed a try on this device start. */
int audio_amps_recover_due(const AudioAmps *g, unsigned fresh);
/* The milliseconds until the slow timer's next turn; UINT32_MAX when no lost amplifier can be tried. */
uint32_t audio_amps_recover_wait(const AudioAmps *g);
/* A lost amplifier once more, as level 5 brings it up: its reset line (10 ms, 5 ms), the probe, the preset, the read-back powered down.
 * Blocks for its sleeps (about 0.1 s without an answer). 1: configured again; 0: still lost, held in reset. */
int audio_amps_recover(AudioAmps *g, unsigned slot);
/* The transfers sent again since the boot. */
uint32_t audio_amps_retries(const AudioAmps *g);
/* The amplifiers in one line (sysctl machdep.piano_audio_amps, ioreg piano-audio-amps). */
void audio_amps_text(const AudioAmps *g, char *line, size_t size);
/* Mute all, then power each down (every write tried). An amplifier that does not take it is lost (in reset); returns the mask of those. */
unsigned audio_amps_off(AudioAmps *g);
/* audio_amps_off, then the reset lines low. */
void audio_amps_hold(AudioAmps *g);

#ifdef __cplusplus
}
#endif
#endif
