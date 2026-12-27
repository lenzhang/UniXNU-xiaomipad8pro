/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
#include "SensorsExtra.h"
#include "Colour.h"

void sx_defaults(SxConfig *c)
{
    if (!c) return;
    c->enabled = 0;
    c->minimum_status = SX_LOW;
    sfx_axes_identity(&c->gyro_axes);
    sfx_axes_identity(&c->mag_axes);
}

const char *sx_data_type(int kind)
{
    switch (kind) {
    case SX_GYRO: return "gyro";
    case SX_MAG: return "mag";
    case SX_PROXIMITY: return "proximity";
    default: return 0;
    }
}

static int admission(const SxConfig *c, int kind)
{
    if (!c || kind < 0 || kind >= SX_KINDS || (c->enabled & ~7u) ||
        c->minimum_status < SX_LOW || c->minimum_status > SX_HIGH) return SX_INVALID;
    if (!(c->enabled & (1u << (unsigned)kind))) return SX_DISABLED;
    if (kind != SX_PROXIMITY && !sfx_axes_valid(kind == SX_GYRO ? &c->gyro_axes : &c->mag_axes)) return SX_INVALID;
    return SX_OK;
}

uint32_t sx_build_request(const SxConfig *c, int kind, const SscSuid *suid,
                          int enable, uint32_t rate, uint8_t *out, uint32_t cap)
{
    uint8_t payload[8];
    uint32_t n = 0, message = SSC_MSG_DISABLE_REQ;
    if (admission(c, kind) || !suid || !(suid->low | suid->high) || (enable != 0 && enable != 1)) return 0;
    if (enable) {
        if (kind == SX_PROXIMITY && !rate) {
            message = SSC_MSG_ON_CHANGE_CONFIG;
        } else {
            const uint32_t maximum = kind == SX_GYRO ? sfx_float_from_ratio(416, 1) : SX_MAG_MAX_RATE_BITS;
            if (rate < 0x3f800000u || rate > maximum) return 0;
            message = SSC_MSG_SENSOR_CONFIG;
            n = ssc_build_sensor_config(payload, sizeof payload, rate);
            if (!n) return 0;
        }
    }
    return ssc_build_request(out, cap, suid, message, SSC_DELIVERY_NO_WAKEUP, payload, n, -1);
}

/* Validate shape before the permissive legacy decoder. In particular, an invalid
 * known field must not be skipped and then hidden by a second valid field. Repeated
 * float chunks may mix packed/unpacked encodings. Proto2 singular duplicates are
 * deliberately refused at this strict boundary rather than using last-one-wins. */
static int shape(const uint8_t *p, uint32_t n, int proximity)
{
    SpbIn in;
    uint32_t field, wire;
    unsigned seen = 0;
    int r;
    if (n > SSC_QMI_MAX_PAYLOAD) return -1;
    spb_in(&in, p, n);
    while ((r = spb_next(&in, &field, &wire)) == 1) {
        if (field <= (proximity ? 3u : 2u)) {
            if (!proximity && field == 1) {
                if (wire != SPB_I32 && wire != SPB_LEN) return -1;
            } else {
                const unsigned bit = 1u << field;
                if (wire != SPB_VARINT || (seen & bit)) return -1;
                seen |= bit;
            }
        }
        if (spb_skip(&in, wire)) return -1;
    }
    return r < 0 || seen != (proximity ? 14u : 4u) ? -1 : 0;
}

int sx_decode(const SxConfig *c, int kind, const SscEvent *event, SxSample *out)
{
    SxSample sample = {0};
    int result;
    if (!out) return SX_INVALID;
    *out = sample;
    result = admission(c, kind);
    if (result) return result;
    if (!event) return SX_INVALID;
    const int proximity = kind == SX_PROXIMITY;
    if ((proximity ? event->msg_id != SSC_MSG_PROXIMITY_EVENT && event->msg_id != SSC_MSG_PROXIMITY_RECURRENT
                   : event->msg_id != SSC_MSG_SENSOR_EVENT) ||
        shape(event->payload, event->length, proximity)) return SX_INVALID;
    if (kind == SX_PROXIMITY) {
        SscProximityEvent ev;
        if (ssc_parse_proximity_event(event->payload, event->length, &ev) ||
            (ev.type != SSC_PROXIMITY_FAR && ev.type != SSC_PROXIMITY_NEAR) ||
            ev.raw_adc > 0xffffffffu || ev.status < SX_UNRELIABLE || ev.status > SX_HIGH) return SX_INVALID;
        sample.status = (unsigned)ev.status;
        sample.near = ev.type == SSC_PROXIMITY_NEAR;
        sample.raw_adc = (uint32_t)ev.raw_adc;
    } else {
        SscSensorEvent ev;
        int32_t converted[3];
        const uint32_t limit = kind == SX_GYRO ? SX_GYRO_LIMIT_BITS : SX_MAG_LIMIT_BITS;
        if (ssc_parse_sensor_event(event->payload, event->length, &ev) || ev.count != 3 || ev.more ||
            ev.status < SX_UNRELIABLE || ev.status > SX_HIGH) return SX_INVALID;
        for (unsigned i = 0; i < 3; ++i) {
            /* Absolute IEEE magnitude is ordered for finite floats. This rejects
             * NaN and either infinity as well as finite values above the ceiling. */
            if ((ev.data[i] & 0x7fffffffu) > limit) return SX_INVALID;
            converted[i] = sfx_fixed(ev.data[i]);
        }
        sfx_axes_apply(kind == SX_GYRO ? &c->gyro_axes : &c->mag_axes, converted, sample.q16);
        sample.status = (unsigned)ev.status;
    }
    sample.usable = sample.status >= c->minimum_status;
    sample.timestamp = event->timestamp;
    *out = sample;
    return SX_OK;
}

int32_t sx_heading_mdeg(const SxSample *mag)
{
    if (!mag || !mag->usable) return -1;
    const int64_t north = mag->q16[1], east = -(int64_t)mag->q16[0];
    /* The decoder caps each axis at 5000 uT. Check that bound here too before squaring. */
    const int64_t limit = 5000 * 65536;
    if (north > limit || north < -limit || east > limit || east < -limit ||
        north * north + east * east < INT64_C(65536) * 65536) return -1;

    /* CORDIC vectoring for atan2(east, north). Table is atan(2^-i) in microdegrees.
     * Scale up first so the divisions retain precision even at the 1 uT floor. */
    static const int32_t angle[] = {
        45000000, 26565051, 14036243, 7125016, 3576334, 1789911, 895174, 447614,
        223811, 111906, 55953, 27976, 13988, 6994, 3497, 1749, 874, 437, 219, 109, 55
    };
    int64_t x = north * 65536, y = east * 65536;
    int32_t azimuth = 0;
    if (x < 0) {
        x = -x;
        y = -y;
        azimuth = 180000000;
    }
    for (unsigned i = 0; y && i < sizeof angle / sizeof angle[0]; ++i) {
        const int direction = y > 0 ? 1 : -1;
        const int64_t divisor = INT64_C(1) << i;
        const int64_t next_x = x + direction * (y / divisor);
        y -= direction * (x / divisor);
        x = next_x;
        azimuth += direction * angle[i];
    }
    if (azimuth < 0) azimuth += 360000000;
    return ((azimuth + 500) / 1000) % 360000;
}

/* Origin: yzddmr6/onepluspad-2pro-macos, drivers/soc/sensors/Sm8750Sensors/SensorsColour.h
 * at 8ba1bacd308cd8c9f370867ffa0f331450a854c4 (BSD-2-Clause-Patent).
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 * M. Krystek, "An algorithm to calculate correlated colour temperature",
 * Color Research & Application 10 (1985) 38-40. Adapted to integer arithmetic
 * and searched in reverse: estimate CCT from measured XYZ, preserving tint. */
#define UV_SCALE 10000000ull

static uint64_t white_distance(uint64_t t, int64_t u, int64_t v)
{
    /* CIE 1960 u,v for 1000..15000 K. Coefficients scaled by 10^15.
     * Each polynomial is positive and below 2^58. Reduce the denominators
     * first so neither ratio needs a wide division or a floating point ABI. */
    const uint64_t un = 860117757000000ull + 154118254000ull * t + 128641212ull * t * t;
    const uint64_t ud = 1000000000000000ull + 842420235000ull * t + 708145163ull * t * t;
    const uint64_t vn = 317398726000000ull + 42280624500ull * t + 42048169ull * t * t;
    const uint64_t vd = 1000000000000000ull - 28974181600ull * t + 161456053ull * t * t;
    const uint64_t a = (ud + UV_SCALE / 2) / UV_SCALE, b = (vd + UV_SCALE / 2) / UV_SCALE;
    u -= (int64_t)((un + a / 2) / a);
    v -= (int64_t)((vn + b / 2) / b);
    return (uint64_t)(u * u + v * v);
}

static uint32_t colour_temperature(uint64_t x, uint64_t y, uint64_t z)
{
    /* Each input fits 32 bits, y > 0. Find the nearest white on the fit.
     * Compare separated points until the final few K to avoid quantization
     * noise in the slope at the cool end. The fit never clips measured XYZ. */
    const uint64_t d = x + 15 * y + 3 * z;
    const int64_t u = (int64_t)((4 * UV_SCALE * x + d / 2) / d);
    const int64_t v = (int64_t)((6 * UV_SCALE * y + d / 2) / d);
    uint32_t lo = 1000, hi = 15000;
    while (hi - lo > 8) {
        const uint32_t step = (hi - lo) / 3;
        if (white_distance(lo + step, u, v) < white_distance(hi - step, u, v)) hi -= step;
        else lo += step;
    }
    uint32_t best = lo;
    uint64_t distance = white_distance(lo, u, v);
    for (uint32_t t = lo + 1; t <= hi; ++t) {
        const uint64_t next = white_distance(t, u, v);
        if (next < distance) {best = t; distance = next;}
    }
    return best;
}

static SxColourStatus colour_sample(const SxColourCalibration *cal, const SscSensorEvent *se, SxColour *out)
{
    if (!se || !se->count) return SX_COLOUR_MISSING;
    if (se->status == 0) return SX_COLOUR_UNRELIABLE;
    if (!sfx_positive(se->data[0]) && (se->data[0] & 0x7fffffffu)) return SX_COLOUR_INVALID;
    const int64_t lux = sfx_scale(se->data[0], 1000, 1, 0, 0, INT64_MAX);
    if (lux > UINT32_MAX) return SX_COLOUR_SATURATED;
    if (!lux) return SX_COLOUR_DARK;

    /* Signed Q32 dot products. Even a full SSC event contributes fewer than
     * 16 products of a <65-bit difference and a 32-bit coefficient. */
    __int128 sum[3] = {0};
    const int32_t *first = 0;
    int spectral = 0;
    /* Check the highest mapped slot first. A short prefix can contain a
     * raw ALS count that would look clipped if treated as a spectral band. */
    for (unsigned i = SSC_MAX_DATA - 1; i > 0; --i) {
        const SxColourColumn *column = &cal->columns[i - 1];
        const int32_t *m = column->xyz_q16;
        if (!(m[0] || m[1] || m[2])) continue;
        if (i >= se->count) return SX_COLOUR_MISSING;
        const uint32_t bits = se->data[i];
        if ((bits & 0x7f800000u) == 0x7f800000u) return SX_COLOUR_INVALID;
        if (column->saturation_bits && sfx_positive(bits) && bits >= column->saturation_bits)
            return SX_COLOUR_SATURATED;
        const int64_t raw = sfx_scale(bits, 1, 1, 16, INT64_MIN, INT64_MAX);
        if (raw == INT64_MIN || raw == INT64_MAX) return SX_COLOUR_SATURATED;
        if (!first) first = m;
        for (unsigned j = 0; j < 3; ++j) {
            sum[j] += ((__int128)raw - column->dark_q16) * m[j];
            /* Proportional columns can only give one fixed chromaticity. */
            const unsigned k = (j + 1) % 3;
            if ((int64_t)m[j] * first[k] != (int64_t)m[k] * first[j]) spectral = 1;
        }
    }
    if (!spectral) return SX_COLOUR_UNMAPPED;
    if (sum[0] < 0 || sum[1] <= 0 || sum[2] < 0) return SX_COLOUR_INVALID;

    /* Normalize the whole vector to measured lux. Keep 32 significant bits
     * of its largest component so the multiply, rounding and divide all fit
     * uint64_t, including UINT32_MAX squared plus half the divisor. */
    while ((sum[0] | sum[1] | sum[2]) > UINT32_MAX)
        for (unsigned j = 0; j < 3; ++j) sum[j] >>= 1;
    const uint64_t y = (uint64_t)sum[1];
    if (!y) return SX_COLOUR_SATURATED;
    const uint64_t x = ((uint64_t)sum[0] * lux + y / 2) / y;
    const uint64_t z = ((uint64_t)sum[2] * lux + y / 2) / y;
    if (x > UINT32_MAX || z > UINT32_MAX) return SX_COLOUR_SATURATED;
    out->xyz[0] = (uint32_t)x;
    out->xyz[1] = (uint32_t)lux;
    out->xyz[2] = (uint32_t)z;
    out->kelvin = colour_temperature((uint64_t)sum[0], y, (uint64_t)sum[2]);
    return SX_COLOUR_OK;
}

int sx_colour_update(SxColour *reading, const SxColourCalibration *cal, const SscSuid *source,
                     const SscSensorEvent *sample, uint64_t ticks)
{
    if (!reading) return 0;
    SxColour next = {0};
    if (cal && source && ssc_suid_equal(source, &cal->suid)) {
        const uint64_t delta = ticks - reading->ticks;
        if (!ticks || (reading->ticks && (!delta || delta > INT64_MAX))) return 0;
        next.ticks = ticks;
        next.status = colour_sample(cal, sample, &next);
    }
    const int changed = next.status != reading->status || next.kelvin != reading->kelvin ||
                        next.xyz[0] != reading->xyz[0] || next.xyz[1] != reading->xyz[1] || next.xyz[2] != reading->xyz[2];
    *reading = next;
    return changed;
}
