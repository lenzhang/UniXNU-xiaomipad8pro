/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
#ifndef PIANO_SENSORS_COLOUR_H
#define PIANO_SENSORS_COLOUR_H

#include "SensorsSsc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A measured calibration for one unit and one SSC layout. Slot 0 is Piano's
 * lux. Column i-1 multiplies data[i] after dark subtraction. Zero columns
 * ignore arbitrary metadata. No channel order, gains or rails are assumed. */
typedef struct {
    int32_t xyz_q16[3];
    int32_t dark_q16;
    uint32_t saturation_bits;   /* first clipped positive float, 0 if unknown */
} SxColourColumn;

typedef struct {
    SscSuid suid;
    SxColourColumn columns[SSC_MAX_DATA - 1];
} SxColourCalibration;

typedef enum {
    SX_COLOUR_UNMAPPED = 0,     /* no spectral schema/calibration for this source */
    SX_COLOUR_MISSING,          /* required spectral sample absent */
    SX_COLOUR_UNRELIABLE,
    SX_COLOUR_SATURATED,
    SX_COLOUR_INVALID,
    SX_COLOUR_DARK,
    SX_COLOUR_OK
} SxColourStatus;

typedef struct {
    uint64_t ticks;             /* last accepted SSC sample in this session */
    SxColourStatus status;
    uint32_t xyz[3];            /* CIE 1931 XYZ, Y in millilux */
    uint32_t kelvin;            /* nearest Planckian white in the fit's domain */
} SxColour;

/* Call for each accepted light sample independently of brightness hysteresis.
 * Returns 1 for a change of value or status. Unusable colour withdraws XYZ/K
 * without changing lux. Zero-initialize on session boundaries. */
int sx_colour_update(SxColour *reading, const SxColourCalibration *cal, const SscSuid *source,
                     const SscSensorEvent *sample, uint64_t ticks);

#ifdef __cplusplus
}
#endif
#endif
