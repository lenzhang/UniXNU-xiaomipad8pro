// SPDX-License-Identifier: GPL-2.0-only
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
//   drivers/board/erhai/pump/PumpSession.h (ppsWalk, kPpsStartRetries, kPpsPollMs, kPpsStartMv), after
//   OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8750@cc463675855afb8702a263f415330a240f5cd919
//   vendor/oplus/kernel/charger/v2/oplus_chg_pps.c (Copyright (C) 2018-2024 Oplus, GPL-2.0-only), oplus_pps_charge_start.
// Adapted to C for the SC8541 session. The window, the floor and the ceiling are Piano's own (ChargePumpSession.c).
#ifndef PIANO_PUMP_WALK_H
#define PIANO_PUMP_WALK_H
#include <stdint.h>

#define PUMP_WALK_POLL_MS 500u     /* a start step is judged this long after its request was acknowledged */
#define PUMP_WALK_RETRIES 3u       /* requests held at the ceiling before the start fails; enables repeated after the first */
#define PUMP_WALK_ROSE_MV 5500     /* a bus never above it never rose */

/* The stock start step: the largest of 2 V, 1 V, 500, 200 and 100 mV no greater than the error. */
static inline int32_t pump_walk(int32_t mv, int32_t vbus, int32_t entry)
{
    const int32_t error = vbus > entry ? vbus - entry : entry - vbus;
    const int32_t step = error >= 2000 ? 2000 : error >= 1000 ? 1000 : error >= 500 ? 500 : error >= 200 ? 200 : 100;
    return vbus < entry ? mv + step : mv - step;
}
#endif
