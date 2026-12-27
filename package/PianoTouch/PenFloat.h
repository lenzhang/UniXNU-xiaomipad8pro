// SPDX-License-Identifier: Apache-2.0
// IEEE 754 single precision in integer registers. The pen filter of the reference (PenSolver.h) is written in floats and kernel code
// here uses none (-mgeneral-regs-only elsewhere in this tree), so its arithmetic is done on the bits instead of in a fixed point that
// would move the pen differently: round to nearest, ties to even, subnormals kept. tests/pen_solver_host.cpp compares every operation
// with the host's own float.
#ifndef PIANO_TOUCH_PEN_FLOAT_H
#define PIANO_TOUCH_PEN_FLOAT_H
#include <stdint.h>

namespace pianotouch::stylus {

struct Float {
  uint32_t bits = 0;

  constexpr Float() = default;
  static constexpr Float raw(uint32_t b)
  {
    Float f;
    f.bits = b;
    return f;
  }
  static constexpr Float of(int64_t v) { return pack(v < 0, 0, v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v)); }
  // num / den rounded once: the decimal constants of the filter (0.95F is ratio(95, 100)).
  static constexpr Float ratio(int32_t num, int32_t den) { return of(num) / of(den); }

  constexpr bool nan() const { return (bits & 0x7fffffffu) > kInf; }
  constexpr bool inf() const { return (bits & 0x7fffffffu) == kInf; }
  constexpr bool zero() const { return !(bits & 0x7fffffffu); }
  constexpr bool neg() const { return bits >> 31; }

  // Toward zero; out of range saturates and NaN is 0, as the reference's fcvtzs does.
  constexpr int32_t toInt() const
  {
    if (nan()) return 0;
    const Parts p = parts();
    if (!p.sig) return 0;
    if (inf() || p.exp > 7) return neg() ? INT32_MIN : INT32_MAX;   // 24 bits << 8 is past 2^31
    const uint64_t v = p.exp >= 0 ? uint64_t(p.sig) << p.exp : p.exp > -24 ? p.sig >> -p.exp : 0;
    return neg() ? int32_t(-int64_t(v)) : int32_t(v);
  }

  friend constexpr Float operator-(Float a) { return raw(a.bits ^ 0x80000000u); }
  friend constexpr Float operator-(Float a, Float b) { return a + -b; }
  friend constexpr Float operator+(Float a, Float b)
  {
    if (a.nan() || b.nan() || (a.inf() && b.inf() && a.neg() != b.neg())) return raw(kNan);
    if (a.inf() || b.zero()) return b.zero() && a.zero() ? raw(a.bits & b.bits) : a;
    if (b.inf() || a.zero()) return b;
    Parts x = a.parts(), y = b.parts();
    bool nx = a.neg(), ny = b.neg();
    if (x.exp < y.exp) {
      const Parts p = x;
      x = y;
      y = p;
      const bool n = nx;
      nx = ny;
      ny = n;
    }
    // The larger is moved up by at most 38 bits (62 in all). Further apart, the smaller only says that the sum is not exact.
    const int32_t apart = x.exp - y.exp, up = apart < 38 ? apart : 38;
    const int64_t big = int64_t(x.sig) << up, small = apart <= 38 ? int64_t(y.sig) : 1;
    const int64_t sum = (nx ? -big : big) + (ny ? -small : small);
    return pack(sum < 0, x.exp - up, uint64_t(sum < 0 ? -sum : sum));
  }
  friend constexpr Float operator*(Float a, Float b)
  {
    const bool n = a.neg() != b.neg();
    if (a.nan() || b.nan() || (a.inf() && b.zero()) || (a.zero() && b.inf())) return raw(kNan);
    if (a.inf() || b.inf()) return infinity(n);
    const Parts x = a.parts(), y = b.parts();
    return pack(n, x.exp + y.exp, uint64_t(x.sig) * y.sig);
  }
  friend constexpr Float operator/(Float a, Float b)
  {
    const bool n = a.neg() != b.neg();
    if (a.nan() || b.nan() || (a.inf() && b.inf()) || (a.zero() && b.zero())) return raw(kNan);
    if (a.inf() || b.zero()) return infinity(n);
    if (b.inf() || a.zero()) return pack(n, 0, 0);
    const Parts x = a.parts(), y = b.parts();
    const uint64_t num = uint64_t(x.sig) << 32, q = num / y.sig;
    return pack(n, x.exp - y.exp - 33, q << 1 | (num % y.sig != 0));
  }
  friend constexpr bool operator<(Float a, Float b)
  {
    if (a.nan() || b.nan() || (a.zero() && b.zero())) return false;
    if (a.neg() != b.neg()) return a.neg();
    return a.neg() ? a.bits > b.bits : a.bits < b.bits;
  }

  friend constexpr Float sqrt(Float a)
  {
    if (a.nan() || a.zero()) return a;
    if (a.neg()) return raw(kNan);
    if (a.inf()) return a;
    const Parts p = a.parts();
    const int32_t exp = p.exp - 38 - (p.exp & 1);   // even, so that it halves
    uint64_t rest = uint64_t(p.sig) << (p.exp - exp), root = 0;
    for (uint64_t bit = uint64_t(1) << 62; bit; bit >>= 2) {
      if (rest >= root + bit) {
        rest -= root + bit;
        root = (root >> 1) + bit;
      } else {
        root >>= 1;
      }
    }
    return pack(false, exp / 2 - 1, root << 1 | (rest != 0));
  }

private:
  static constexpr uint32_t kInf = 0x7f800000, kNan = 0x7fc00000;
  // sig * 2^exp, sig of 24 bits (0 for zero): a subnormal is moved up too.
  struct Parts {
    uint32_t sig;
    int32_t exp;
  };
  constexpr Parts parts() const
  {
    const uint32_t field = bits >> 23 & 0xff, fraction = bits & 0x7fffff;
    if (field) return {fraction | 0x800000, int32_t(field) - 150};
    if (!fraction) return {0, 0};
    const int32_t up = __builtin_clz(fraction) - 8;
    return {fraction << up, -149 - up};
  }
  static constexpr Float infinity(bool n) { return raw(kInf | uint32_t(n) << 31); }
  // sig * 2^exp rounded. A caller that lost low bits has set bit 0 for them.
  static constexpr Float pack(bool n, int32_t exp, uint64_t sig)
  {
    if (!sig) return raw(uint32_t(n) << 31);
    const int32_t lead = 63 - __builtin_clzll(sig) + exp;
    int32_t unit = lead - 23 > -149 ? lead - 23 : -149;
    const int32_t down = unit - exp;
    uint64_t kept = 0;
    if (down <= 0) {
      kept = sig << -down;
    } else if (down < 64) {
      const uint64_t rest = sig & ((uint64_t(1) << down) - 1), half = uint64_t(1) << (down - 1);
      kept = sig >> down;
      if (rest > half || (rest == half && (kept & 1))) ++kept;
    }
    if (kept >> 24) {
      kept >>= 1;
      ++unit;
    }
    if (unit > 104) return infinity(n);
    // A subnormal has no leading bit, and a field of 0.
    return raw(uint32_t(n) << 31 | (uint32_t(kept) + (uint32_t(unit + 149) << 23)));
  }
};

constexpr Float clamp(Float v, Float lo, Float hi) { return v < lo ? lo : hi < v ? hi : v; }

}  // namespace pianotouch::stylus
#endif
