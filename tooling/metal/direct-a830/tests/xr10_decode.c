// SPDX-License-Identifier: MIT
// Evaluate the arithmetic of gfx_xr_unbias on CPU scalar lanes without
// Mesa. This is not a compiler, NIR validation or an ir3 execution test.
#include "../gfx/DirectGraphicsXR.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

typedef float nir_def;
typedef struct { float ops[8]; unsigned used; } nir_builder;

static nir_def *emit(nir_builder *b, float value)
{
    assert(b->used < sizeof b->ops / sizeof b->ops[0]);
    b->ops[b->used] = value;
    return &b->ops[b->used++];
}

static nir_def *nir_fmul_imm(nir_builder *b, nir_def *x, float k) { return emit(b, *x * k); }
static nir_def *nir_fadd_imm(nir_builder *b, nir_def *x, float k) { return emit(b, *x + k); }
static nir_def *nir_ffloor(nir_builder *b, nir_def *x) { return emit(b, floorf(*x)); }
#include "unbias.inc"

static float decode(float lane, enum gfx_xr_class format, bool filtered, unsigned bits)
{
    nir_builder b = {0};
    return *gfx_xr_unbias(&b, &lane, format, filtered, bits);
}

int main(void)
{
    for (unsigned lane = 0; lane <= 65535; ++lane) {
        const float expected = ((float)(lane >> 6) - 384) / 510;
        const float v = lane / 65535.f;
        assert(fabsf(decode(v, GFX_XR_BGRA, false, 32) - expected) < 3e-7f);
        assert(fabsf(decode(v, GFX_XR_BGRA_SRGB, true, 32) - (lane / 64.f - 384) / 510) < 3e-7f);
    }
    for (unsigned code = 0; code <= 1023; ++code) {
        const float expected = ((float)code - 384) / 510;
        const float half = (float)(_Float16)(code * 64 / 65535.f);
        assert(fabsf(decode(half, GFX_XR_BGRA, false, 16) - expected) < .0005f);
        assert(fabsf(decode(code / 1023.f, GFX_XR_BGR, false, 32) - expected) < 3e-7f);
    }
    puts("XR10 unbias: 65536 wide lanes raw and interpolated, 1024 half and packed lanes");
}
