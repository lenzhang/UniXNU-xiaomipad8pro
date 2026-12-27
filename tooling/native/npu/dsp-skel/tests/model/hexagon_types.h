/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 * A model of the 128-byte vector instructions the skeleton uses, for the host tests: npu_skel.c compiles against this
 * file instead of the compiler's hexagon headers, so the operators that ship are the ones that are tested. Written from
 * the instruction descriptions of the Hexagon V73 HVX programmer's reference, one plain loop per instruction.
 *
 * What it is not: the hardware's rounding. The DSP's own "qfloat" formats keep a few more bits than IEEE; here a qfloat
 * element is an IEEE float with its bits rotated by one. The rotation changes nothing in a computation, but an element
 * read in the wrong format is then plainly wrong here too, as it is on the DSP (all-zero bits are zero in both).
 *
 * One property of the hardware's 32-bit format is here on purpose. A vector register holds its exponent with more bits than
 * the format has. All-zero bits are a zero with the lowest exponent there is; a zero added to it is normalised to an
 * exponent below that, which only the register can hold: a conversion straight from the register gives 0, but once the
 * compiler has copied or spilled the register the exponent has wrapped round and the element is about 2^106 (measured on
 * the tablet's V79 DSP, 2026-12-27). Where the compiler copies is not to be seen in the source, so here such an element is
 * always 2^106: a sum that starts from Q6_V_vzero() and adds nothing but zeros fails the tests. Sums start from
 * npu_qf32_start() (npu_port.h). The sum of two IEEE zeros is such a zero too. Every other one has a higher exponent; its
 * bits here are those of -0.
 */
#ifndef NPU_MODEL_HEXAGON_TYPES_H
#define NPU_MODEL_HEXAGON_TYPES_H
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef int32_t HVX_Vector __attribute__((vector_size(128)));
typedef int32_t HVX_UVector __attribute__((vector_size(128), aligned(1)));
typedef int32_t HVX_VectorPair __attribute__((vector_size(256), aligned(128)));
typedef uint8_t HVX_VectorPred __attribute__((vector_size(128)));       /* a byte per byte: 0 or 255 */

typedef union { HVX_Vector v; HVX_VectorPred q; uint8_t ub[128]; int8_t b[128]; uint16_t uh[64]; int16_t h[64]; uint32_t uw[32]; int32_t w[32]; float sf[32]; __fp16 hf[64]; } MVec;
typedef union { HVX_VectorPair p; HVX_Vector v[2]; } MPair;

#define M_ static inline __attribute__((unused))
#define M_EACH(n) for (int i = 0; i < (n); i++)
M_ MVec m_v(HVX_Vector v) { MVec m; m.v = v; return m; }
M_ MVec m_q(HVX_VectorPred q) { MVec m; m.q = q; return m; }

M_ float m_qf32(uint32_t bits) { const uint32_t u = bits >> 1 | bits << 31; float f; memcpy(&f, &u, 4); return f; }
M_ uint32_t m_to_qf32(float f) { uint32_t u; memcpy(&u, &f, 4); return f == 0 ? 1u : u << 1 | u >> 31; }
M_ uint32_t m_add_qf32(uint32_t a, uint32_t b) { const float f = m_qf32(a) + m_qf32(b); return f == 0 && (!a || !b) ? m_to_qf32(0x1p106f) : m_to_qf32(f); }
M_ float m_qf16(uint16_t bits) { const uint16_t u = (uint16_t)(bits >> 1 | bits << 15); __fp16 f; memcpy(&f, &u, 2); return f; }
M_ uint16_t m_to_qf16(float f) { const __fp16 h = (__fp16)f; uint16_t u; memcpy(&u, &h, 2); return (uint16_t)(u << 1 | u >> 15); }

/* ---- moving bytes ---- */
M_ HVX_Vector Q6_V_vzero(void) { return (HVX_Vector){0}; }
M_ HVX_Vector Q6_V_vsplat_R(int32_t r) { MVec d; M_EACH(32) d.w[i] = r; return d.v; }
M_ HVX_Vector Q6_Vb_vsplat_R(int32_t r) { MVec d; M_EACH(128) d.b[i] = (int8_t)r; return d.v; }
M_ HVX_Vector Q6_V_lo_W(HVX_VectorPair p) { MPair m; m.p = p; return m.v[0]; }
M_ HVX_Vector Q6_V_hi_W(HVX_VectorPair p) { MPair m; m.p = p; return m.v[1]; }
M_ HVX_VectorPair Q6_W_vcombine_VV(HVX_Vector hi, HVX_Vector lo) { MPair m; m.v[0] = lo; m.v[1] = hi; return m.p; }
M_ HVX_Vector Q6_V_vand_VV(HVX_Vector a, HVX_Vector b) { return a & b; }
M_ HVX_Vector Q6_V_vor_VV(HVX_Vector a, HVX_Vector b) { return a | b; }
M_ HVX_Vector Q6_V_vxor_VV(HVX_Vector a, HVX_Vector b) { return a ^ b; }
M_ HVX_VectorPair m_swap(HVX_Vector vu, HVX_Vector vv, int32_t rt, int deal)
{
    MVec lo = m_v(vv), hi = m_v(vu);
    for (int step = 0; step < 7; step++) {
        const int off = deal ? 64 >> step : 1 << step;
        if (!(rt & off)) continue;
        for (int k = 0; k < 128; k++) if (!(k & off)) { const uint8_t t = hi.ub[k]; hi.ub[k] = lo.ub[k + off]; lo.ub[k + off] = t; }
    }
    return Q6_W_vcombine_VV(hi.v, lo.v);
}
M_ HVX_VectorPair Q6_W_vshuff_VVR(HVX_Vector vu, HVX_Vector vv, int32_t rt) { return m_swap(vu, vv, rt, 0); }
M_ HVX_VectorPair Q6_W_vdeal_VVR(HVX_Vector vu, HVX_Vector vv, int32_t rt) { return m_swap(vu, vv, rt, 1); }
M_ HVX_Vector Q6_Vh_vdeal_Vh(HVX_Vector v) { const MVec s = m_v(v); MVec d; M_EACH(32) { d.uh[i] = s.uh[2 * i]; d.uh[i + 32] = s.uh[2 * i + 1]; } return d.v; }
M_ HVX_Vector m_window(HVX_Vector vu, HVX_Vector vv, unsigned shift)
{
    uint8_t both[256]; MVec d;
    memcpy(both, &vv, 128); memcpy(both + 128, &vu, 128); memcpy(d.ub, both + shift, 128);
    return d.v;
}
M_ HVX_Vector Q6_V_valign_VVR(HVX_Vector vu, HVX_Vector vv, uint32_t rt) { return m_window(vu, vv, rt & 127u); }
M_ HVX_Vector Q6_V_vlalign_VVR(HVX_Vector vu, HVX_Vector vv, uint32_t rt) { return m_window(vu, vv, 128u - (rt & 127u)); }
M_ HVX_Vector Q6_V_vror_VR(HVX_Vector v, int32_t rt) { return m_window(v, v, (unsigned)rt & 127u); }
M_ int32_t Q6_R_vextract_VR(HVX_Vector v, int32_t rs) { return m_v(v).w[((unsigned)rs & 127u) >> 2]; }
M_ HVX_VectorPair Q6_Ww_vunpack_Vh(HVX_Vector v) { const MVec s = m_v(v); MVec l, h; M_EACH(32) { l.w[i] = s.h[i]; h.w[i] = s.h[i + 32]; } return Q6_W_vcombine_VV(h.v, l.v); }
M_ HVX_VectorPair Q6_Wh_vunpack_Vb(HVX_Vector v) { const MVec s = m_v(v); MVec l, h; M_EACH(64) { l.h[i] = s.b[i]; h.h[i] = s.b[i + 64]; } return Q6_W_vcombine_VV(h.v, l.v); }

/* ---- predicates ---- */
M_ HVX_VectorPred Q6_Q_vsetq_R(uint32_t rt) { MVec d; M_EACH(128) d.ub[i] = (unsigned)i < (rt & 127u) ? 255 : 0; return d.q; }
M_ HVX_VectorPred Q6_Q_not_Q(HVX_VectorPred a) { return ~a; }
M_ HVX_VectorPred Q6_Q_and_QQ(HVX_VectorPred a, HVX_VectorPred b) { return a & b; }
M_ HVX_VectorPred Q6_Q_or_QQ(HVX_VectorPred a, HVX_VectorPred b) { return a | b; }
M_ HVX_Vector Q6_V_vmux_QVV(HVX_VectorPred q, HVX_Vector a, HVX_Vector b) { const HVX_Vector m = m_q(q).v; return (a & m) | (b & ~m); }
#define M_COMPARE(name, field, n, op, mask) \
    M_ HVX_VectorPred name(HVX_Vector a, HVX_Vector b) { const MVec x = m_v(a), y = m_v(b); MVec d; M_EACH(n) d.mask[i] = x.field[i] op y.field[i] ? -1 : 0; return d.q; }
M_COMPARE(Q6_Q_vcmp_eq_VhVh, h, 64, ==, h)
M_COMPARE(Q6_Q_vcmp_gt_VhVh, h, 64, >, h)
M_COMPARE(Q6_Q_vcmp_gt_VwVw, w, 32, >, w)
M_COMPARE(Q6_Q_vcmp_gt_VhfVhf, hf, 64, >, h)
M_COMPARE(Q6_Q_vcmp_gt_VsfVsf, sf, 32, >, w)
/* An aligned store of the bytes the predicate names. */
M_ void Q6_vmem_QRIV(HVX_VectorPred q, HVX_Vector *at, HVX_Vector v)
{
    const MVec m = m_q(q), s = m_v(v);
    uint8_t *d = (uint8_t *)((uintptr_t)at & ~(uintptr_t)127);
    M_EACH(128) if (m.ub[i]) d[i] = s.ub[i];
}

/* ---- integers ---- */
#define M_BINARY(name, field, n, expression) \
    M_ HVX_Vector name(HVX_Vector a, HVX_Vector b) { const MVec x = m_v(a), y = m_v(b); MVec d; M_EACH(n) d.field[i] = expression; return d.v; }
M_BINARY(Q6_Vh_vadd_VhVh, uh, 64, (uint16_t)(x.uh[i] + y.uh[i]))
M_BINARY(Q6_Vh_vsub_VhVh, uh, 64, (uint16_t)(x.uh[i] - y.uh[i]))
M_BINARY(Q6_Vw_vadd_VwVw, uw, 32, x.uw[i] + y.uw[i])
M_BINARY(Q6_Vw_vsub_VwVw, uw, 32, x.uw[i] - y.uw[i])
M_BINARY(Q6_Vb_vsub_VbVb, ub, 128, (uint8_t)(x.ub[i] - y.ub[i]))
M_BINARY(Q6_Vh_vmin_VhVh, h, 64, x.h[i] < y.h[i] ? x.h[i] : y.h[i])
M_BINARY(Q6_Vh_vmax_VhVh, h, 64, x.h[i] > y.h[i] ? x.h[i] : y.h[i])
M_BINARY(Q6_Vuh_vmin_VuhVuh, uh, 64, x.uh[i] < y.uh[i] ? x.uh[i] : y.uh[i])
/* The variable shifts take a signed 5-bit amount: a negative one shifts the other way. */
M_ int m_amount(int16_t v) { return (int)((uint32_t)v << 27) >> 27; }
M_ int16_t m_shift_left(int16_t v, int n) { return (int16_t)(n >= 0 ? (n > 15 ? 0 : (uint16_t)v << n) : v >> (n < -15 ? 15 : -n)); }
M_ uint16_t m_shift_right(uint16_t v, int n) { return (uint16_t)(n >= 0 ? (n > 15 ? 0 : v >> n) : (n < -15 ? 0 : v << -n)); }
M_BINARY(Q6_Vh_vasl_VhVh, h, 64, m_shift_left(x.h[i], m_amount(y.h[i])))
M_BINARY(Q6_Vh_vlsr_VhVh, uh, 64, m_shift_right(x.uh[i], m_amount(y.h[i])))
#define M_SHIFT(name, field, n, expression) \
    M_ HVX_Vector name(HVX_Vector a, int32_t rt) { const MVec x = m_v(a); MVec d; const unsigned r = (unsigned)rt; M_EACH(n) d.field[i] = expression; return d.v; }
M_SHIFT(Q6_Vuh_vlsr_VuhR, uh, 64, (uint16_t)(x.uh[i] >> (r & 15u)))
M_SHIFT(Q6_Vh_vasl_VhR, uh, 64, (uint16_t)(x.uh[i] << (r & 15u)))
M_SHIFT(Q6_Vuw_vlsr_VuwR, uw, 32, x.uw[i] >> (r & 31u))
M_SHIFT(Q6_Vw_vasr_VwR, w, 32, x.w[i] >> (r & 31u))
M_SHIFT(Q6_Vw_vasl_VwR, uw, 32, x.uw[i] << (r & 31u))
M_SHIFT(Q6_Vub_vlsr_VubR, ub, 128, (uint8_t)(x.ub[i] >> (r & 7u)))
M_ HVX_Vector Q6_Vuh_vcl0_Vuh(HVX_Vector a) { const MVec x = m_v(a); MVec d; M_EACH(64) d.uh[i] = (uint16_t)(x.uh[i] ? __builtin_clz(x.uh[i]) - 16 : 16); return d.v; }

/* ---- floating point ---- */
M_BINARY(Q6_Vqf32_vadd_Vqf32Vqf32, uw, 32, m_add_qf32(x.uw[i], y.uw[i]))
M_BINARY(Q6_Vqf32_vadd_VsfVsf, uw, 32, x.sf[i] == 0 && y.sf[i] == 0 ? 0 : m_to_qf32(x.sf[i] + y.sf[i]))
M_BINARY(Q6_Vqf32_vsub_VsfVsf, uw, 32, x.sf[i] == 0 && y.sf[i] == 0 ? 0 : m_to_qf32(x.sf[i] - y.sf[i]))
M_BINARY(Q6_Vqf32_vmpy_VsfVsf, uw, 32, m_to_qf32(x.sf[i] * y.sf[i]))
M_BINARY(Q6_Vqf16_vadd_VhfVhf, uh, 64, m_to_qf16((float)x.hf[i] + (float)y.hf[i]))
M_BINARY(Q6_Vsf_vmax_VsfVsf, sf, 32, x.sf[i] > y.sf[i] ? x.sf[i] : y.sf[i])
M_BINARY(Q6_Vsf_vmin_VsfVsf, sf, 32, x.sf[i] < y.sf[i] ? x.sf[i] : y.sf[i])
M_BINARY(Q6_Vhf_vmax_VhfVhf, hf, 64, x.hf[i] > y.hf[i] ? x.hf[i] : y.hf[i])
M_BINARY(Q6_Vhf_vmin_VhfVhf, hf, 64, x.hf[i] < y.hf[i] ? x.hf[i] : y.hf[i])
M_ HVX_Vector Q6_Vsf_equals_Vqf32(HVX_Vector a) { const MVec x = m_v(a); MVec d; M_EACH(32) d.sf[i] = m_qf32(x.uw[i]) + 0.f; return d.v; }
M_ HVX_Vector Q6_Vhf_equals_Vqf16(HVX_Vector a) { const MVec x = m_v(a); MVec d; M_EACH(64) d.hf[i] = (__fp16)m_qf16(x.uh[i]); return d.v; }
M_ HVX_Vector Q6_Vsf_equals_Vw(HVX_Vector a) { const MVec x = m_v(a); MVec d; M_EACH(32) d.sf[i] = (float)x.w[i]; return d.v; }
M_ HVX_Vector Q6_Vhf_equals_Vh(HVX_Vector a) { const MVec x = m_v(a); MVec d; M_EACH(64) d.hf[i] = (__fp16)x.h[i]; return d.v; }
/* The products of the even elements in the low vector, of the odd ones in the high vector; and back. */
M_ HVX_VectorPair Q6_Wqf32_vmpy_VhfVhf(HVX_Vector a, HVX_Vector b)
{
    const MVec x = m_v(a), y = m_v(b); MVec even, odd;
    M_EACH(32) { even.uw[i] = m_to_qf32((float)x.hf[2 * i] * (float)y.hf[2 * i]); odd.uw[i] = m_to_qf32((float)x.hf[2 * i + 1] * (float)y.hf[2 * i + 1]); }
    return Q6_W_vcombine_VV(odd.v, even.v);
}
M_ HVX_Vector Q6_Vhf_equals_Wqf32(HVX_VectorPair p)
{
    const MVec even = m_v(Q6_V_lo_W(p)), odd = m_v(Q6_V_hi_W(p)); MVec d;
    M_EACH(32) { d.hf[2 * i] = (__fp16)(m_qf32(even.uw[i]) + 0.f); d.hf[2 * i + 1] = (__fp16)(m_qf32(odd.uw[i]) + 0.f); }
    return d.v;
}

/* ---- scalars and the cache ---- */
M_ uint32_t Q6_R_combine_RlRl(uint32_t a, uint32_t b) { return a << 16 | (b & 0xffffu); }
M_ uint64_t Q6_P_combine_RR(uint32_t hi, uint32_t lo) { return (uint64_t)hi << 32 | lo; }
M_ void Q6_l2fetch_AP(void *at, uint64_t control) { (void)at; (void)control; }
M_ void Q6_dccleaninva_A(void *at) { (void)at; }
#endif
