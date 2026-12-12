/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* External power as macOS is told it (piano-power-ps=1): the debounce of the published ExternalConnected and the root domain's AC
 * adaptor mirror. Pure C, no I/O: PianoPower.cpp feeds it each battery publication, PianoBattery.cpp sends what it says to
 * IOPMrootDomain; host-tested in tests/chargerdata_acsync_host.cpp.
 *
 * The debounce (piano-power-ps-acdebounce, default 1). A PD fixed 5 V -> 9 V or a PPS APDO renegotiation can make the charger
 * firmware's USB online flag (MCA 0x20001) read 0 for one poll while the source never left: published as is, powerd sees a detach
 * and an attach (a "not charging" flash, the menu bar's battery icon flicker, the root domain's AC edge twice). The rules:
 *   - 0 -> 1 (a source appears): published at once.
 *   - 1 -> 0 with an explicit physical disconnect: published at once. Explicit means the UCSI PPM status is fresh and reports the
 *     partner gone (ChargeContract.h's status: !connected), or the port is our own (reverse VBUS: we source, nothing to charge from).
 *   - 1 -> 0 otherwise (the online flag dropped, UCSI says nothing usable): ExternalConnected stays 1 until PIANO_AC_CONFIRMS
 *     observations at least PIANO_AC_MIN_STEP_MS apart all read 0; the publisher re-observes PIANO_AC_STEP_MS after each one.
 *     Any observation of 1 in between cancels the drop (absorbed).
 * The first observation is taken as it is (nothing to debounce against).
 *
 * The root domain mirror (piano-power-ps-acsync, default 1). IOPMrootDomain starts with acAdaptorConnected = true and only a
 * receivePowerNotification(kIOPMSetACAdaptorConnected [| kIOPMSetValue]) changes it (xnu iokit/Kernel/IOPMrootDomain.cpp: the
 * initializer sets it true; the handler takes acAdaptorConnected = (msg & kIOPMSetValue) != 0 and tells CPU PM, BSD's
 * post_sys_powersource and the clamshell rules). A tablet booted on battery is therefore "on AC" to the kernel until someone
 * says otherwise. The mirror sends the published value once at the first publication, then on each change of it, never twice in
 * a row for the same value. */
#ifndef PIANO_POWER_AC_DEBOUNCE_H
#define PIANO_POWER_AC_DEBOUNCE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_AC_STEP_MS 500u      /* re-observe this long after an observation of a pending drop */
#define PIANO_AC_MIN_STEP_MS 450u  /* observations closer than this count once */
#define PIANO_AC_CONFIRMS 2u       /* spaced observations of 0 that confirm a drop */

/* IOPMrootDomain::receivePowerNotification's bits (xnu iokit/IOKit/pwr_mgt/IOPMPrivate.h; PianoBattery.cpp checks them) */
#define PIANO_IOPM_SET_VALUE (1u << 16)
#define PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED (1u << 18)

/* why a physical disconnect is explicit (the drop is not debounced) */
enum {PIANO_AC_GONE_NONE = 0, PIANO_AC_GONE_UCSI, PIANO_AC_GONE_OWN_BUS};

/* what a step did (for the log) */
enum {
    PIANO_AC_FIRST = 0,      /* the first observation, taken as it is */
    PIANO_AC_STEADY,         /* nothing changed */
    PIANO_AC_ATTACH,         /* 0 -> 1 at once */
    PIANO_AC_DROP_EXPLICIT,  /* 1 -> 0 at once: UCSI or our own bus */
    PIANO_AC_HOLDING,        /* the observation reads 0; 1 stays published until the drop is confirmed */
    PIANO_AC_DROP_CONFIRMED, /* 1 -> 0 after PIANO_AC_CONFIRMS spaced observations */
    PIANO_AC_ABSORBED,       /* a pending drop cancelled: 1 again before the confirmation (a renegotiation blip) */
};

/* Zero-initialised: no observation yet. */
typedef struct {
    uint8_t init;          /* an observation was taken */
    uint8_t published;     /* the value published */
    uint8_t confirms;      /* spaced observations of 0 so far while 1 is published */
    uint64_t last_ms;      /* when the last counted one was taken */
    uint32_t absorbed;     /* drops cancelled (diagnostics) */
    uint32_t confirmed;    /* drops published after confirmation */
    uint32_t explicit_drops;
} PianoAcDebounce;

typedef struct {
    uint8_t published;     /* the value to publish */
    uint8_t changed;       /* published differs from the previous step's */
    uint8_t what;          /* PIANO_AC_* */
    uint8_t confirms;      /* the pending drop's count (0: none) */
    uint64_t recheck_ms;   /* a pending drop: observe again at this time (0: nothing pending) */
} PianoAcStep;

/* One observation: raw is the external power seen now (the online flag, the port's Rp, a fresh UCSI sink), gone a PIANO_AC_GONE_*
 * reason for a disconnect that must not wait. */
PianoAcStep piano_ac_debounce_step(PianoAcDebounce *d, uint64_t now_ms, int raw, int gone);

/* Zero-initialised: nothing sent yet. */
typedef struct {
    uint8_t sent;          /* a message was sent */
    uint8_t value;         /* the value it carried */
    uint32_t messages;     /* sent so far (diagnostics) */
} PianoAcRootSync;

/* 1 and *msg when the root domain must be told external (first publication or a change), 0 when it already knows. */
int piano_ac_root_sync_due(const PianoAcRootSync *s, int external, uint32_t *msg);
/* The message from piano_ac_root_sync_due was delivered. */
void piano_ac_root_sync_done(PianoAcRootSync *s, int external);

#ifdef __cplusplus
}
#endif
#endif
