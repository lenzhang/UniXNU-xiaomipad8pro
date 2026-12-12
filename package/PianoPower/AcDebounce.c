/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The published external power's debounce and the root domain's AC adaptor mirror (AcDebounce.h). */
#include "AcDebounce.h"

PianoAcStep piano_ac_debounce_step(PianoAcDebounce *d, uint64_t now_ms, int raw, int gone)
{
    PianoAcStep r = {0, 0, PIANO_AC_STEADY, 0, 0};
    raw = raw != 0;
    if (!d->init) {
        d->init = 1;
        d->published = (uint8_t)raw;
        d->confirms = 0;
        d->last_ms = 0;
        r.what = PIANO_AC_FIRST;
    } else if (raw) {
        /* a source: at once, and a pending drop was a blip */
        if (!d->published) {
            r.what = PIANO_AC_ATTACH;
            r.changed = 1;
        } else if (d->confirms) {
            r.what = PIANO_AC_ABSORBED;
            d->absorbed++;
        }
        d->published = 1;
        d->confirms = 0;
        d->last_ms = 0;
    } else if (!d->published) {
        /* still nothing */
    } else if (gone != PIANO_AC_GONE_NONE) {
        d->published = 0;
        d->confirms = 0;
        d->last_ms = 0;
        d->explicit_drops++;
        r.what = PIANO_AC_DROP_EXPLICIT;
        r.changed = 1;
    } else {
        /* the online flag reads 0: count this observation when it is the first or spaced from the last counted one */
        if (!d->confirms) {
            d->confirms = 1;
            d->last_ms = now_ms;
        } else if (now_ms < d->last_ms) {
            d->last_ms = now_ms;   /* not a monotonic clock after all: start the spacing again, never count it */
        } else if (now_ms - d->last_ms >= PIANO_AC_MIN_STEP_MS) {
            d->confirms++;
            d->last_ms = now_ms;
        }
        if (d->confirms >= PIANO_AC_CONFIRMS) {
            d->published = 0;
            d->confirms = 0;
            d->last_ms = 0;
            d->confirmed++;
            r.what = PIANO_AC_DROP_CONFIRMED;
            r.changed = 1;
        } else {
            r.what = PIANO_AC_HOLDING;
            r.recheck_ms = d->last_ms + PIANO_AC_STEP_MS;
        }
    }
    r.published = d->published;
    r.confirms = d->confirms;
    return r;
}

int piano_ac_root_sync_due(const PianoAcRootSync *s, int external, uint32_t *msg)
{
    external = external != 0;
    if (s->sent && s->value == (uint8_t)external) return 0;
    *msg = PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED | (external ? PIANO_IOPM_SET_VALUE : 0u);
    return 1;
}

void piano_ac_root_sync_done(PianoAcRootSync *s, int external)
{
    s->sent = 1;
    s->value = (uint8_t)(external != 0);
    s->messages++;
}
