#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""reference.py OUT.tsv: operands and exactly rounded answers for the precise float functions.

Division, square root, remainder and the exact powers are computed in integers. The others are Decimal at 90
digits: exp and ln are the decimal module's, sine, cosine and arc tangent are series of their own after a
reduction by a pi of 160 digits (Machin). Nothing here is a polynomial, table or reduction the routines use.
One line per operand pair:

  function  x  y  want32  want64  flushed32  flushed64  bound  flags

x, y and the wants are hexadecimal bits. want32 is the answer rounded once to nearest even, want64 the nearest
double to it, from which a distance in units of the last place is measured. The flushed pair is the answer
with denormal operands read as zeros. bound is Metal's (MSL Table 8.1), 0.5 meaning correctly rounded and 0
exact. Flags: d a denormal operand or answer, z a zero whose sign Metal does not state, x an exact answer.
"""
import decimal
import math
import struct
import sys
from decimal import Decimal as D
from fractions import Fraction as Q

decimal.getcontext().prec = 90
decimal.getcontext().Emax = decimal.MAX_EMAX
decimal.getcontext().Emin = decimal.MIN_EMIN
INF, NAN = math.inf, math.nan
LEAST = 0x00800000

def f32(bits): return struct.unpack('<f', struct.pack('<I', bits))[0]
def bits32(x): return struct.unpack('<I', struct.pack('<f', x))[0]
def bits64(x): return struct.unpack('<Q', struct.pack('<d', x))[0]

def rounded(v, digits, least, most):
    """A rational rounded once to nearest even, with `digits` bits and exponents from `least` to `most`."""
    v = Q(v)
    if v == 0: return 0.0
    a = abs(v)
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if Q(2) ** e > a: e -= 1
    step = Q(2) ** (max(e, least) - digits + 1)
    n = round(a / step)                                            # Python rounds half to even
    r = n * step
    r = INF if r >= Q(2) ** (most + 1) else float(r)
    return -r if v < 0 else r
def single(v): return v if isinstance(v, float) else rounded(v, 24, -126, 127)
def double(v): return v if isinstance(v, float) else rounded(v, 53, -1022, 1023)

decimal.getcontext().prec = 170
def machin(n):
    x = D(1) / n; total = term = x; k = 1
    while abs(term) > D(10) ** -168:
        term = -term / (n * n); k += 2; total += term / k
    return total
PI = 4 * (4 * machin(5) - machin(239))
decimal.getcontext().prec = 90

def wave(x):
    """sine and cosine of a rational, by Taylor's series."""
    decimal.getcontext().prec = 170
    d = D(x.numerator) / D(x.denominator)
    r = d - (d / (PI / 2)).to_integral_value() * (PI / 2)
    k = int((d / (PI / 2)).to_integral_value()) & 3
    decimal.getcontext().prec = 90
    return turned(r, k)
def turned(r, k):
    s = c = D(0); term = D(1); n = 0
    while n < 4 or abs(term) > D(10) ** -88 * (abs(r) if r else 1):
        if n & 1: s += term if n & 2 == 0 else -term
        else: c += term if n & 2 == 0 else -term
        n += 1; term = term * r / n
        if n > 200: break
    return [(s, c), (c, -s), (-s, -c), (-c, s)][k]
def dec(q): return D(q.numerator) / D(q.denominator)
def arctangent(x):
    if x < 0: return -arctangent(-x)
    if x > 1: return PI / 2 - arctangent(1 / x)
    for _ in range(4): x = x / (1 + (1 + x * x).sqrt())            # an angle's half, four times
    total = term = x; k = 1
    while term and abs(term) > D(10) ** -95 * abs(x):
        term = -term * x * x; k += 2; total += term / k
    return 16 * total
def ln1p(x): return (1 + x).ln() if abs(x) > D(10) ** -20 else x - x * x / 2 + x * x * x / 3

LOGS = {'log': D(1), 'log2': D(2).ln(), 'log10': D(10).ln()}
def sinh(x):
    if abs(x) < D('1e-10'): return x + x ** 3 / 6 + x ** 5 / 120
    return (x.exp() - (-x).exp()) / 2
def asin(x): return arctangent(x / ((1 - x) * (1 + x)).sqrt()) if abs(x) < 1 else (PI / 2).copy_sign(x)

def of_numbers(name, x, y):
    """The answer for finite nonzero rational operands (y None where there is one), a rational or a float."""
    if name == 'div': return x / y
    if name == 'fmod':
        rest = abs(x) % abs(y)
        return math.copysign(0.0, x) if rest == 0 else rest if x > 0 else -rest
    if name == 'sqrt': return NAN if x < 0 else dec(x).sqrt()
    if name in ('sin', 'cos', 'tan'):
        s, c = wave(x); return s if name == 'sin' else c if name == 'cos' else s / c
    if name in ('sinpi', 'cospi', 'tanpi'):
        k = round(2 * x); r = 2 * x - k
        s, c = turned(dec(r) * PI / 2, k & 3)
        if name == 'tanpi' and c == 0: return math.copysign(INF, float(s))
        return s if name == 'sinpi' else c if name == 'cospi' else s / c
    d = dec(x)
    if name == 'exp': return d.exp() if abs(d) < 1000 else (INF if d > 0 else 0.0)
    if name == 'exp10': return D(10) ** d if abs(d) < 1000 else (INF if d > 0 else 0.0)
    if name == 'exp2': return D(2) ** d if abs(d) < 1000 else (INF if d > 0 else 0.0)
    if name == 'rsqrt': return NAN if x < 0 else 1 / d.sqrt()
    if name in LOGS: return NAN if d < 0 else d.ln() / LOGS[name]
    if name == 'sinh': return sinh(d) if abs(d) < 1000 else math.copysign(INF, d)
    if name == 'cosh': return (d.exp() + (-d).exp()) / 2 if abs(d) < 1000 else INF
    if name == 'tanh': return sinh(d) / ((d.exp() + (-d).exp()) / 2) if abs(d) < 100 else math.copysign(1.0, d)
    if name == 'asinh': return ln1p(abs(d) + d * d / (1 + (d * d + 1).sqrt())).copy_sign(d)
    if name == 'acosh': return NAN if d < 1 else ln1p(d - 1 + ((d - 1) * (d + 1)).sqrt())
    if name == 'atanh':
        if abs(d) >= 1: return NAN if abs(d) > 1 else math.copysign(INF, d)
        return (ln1p(2 * abs(d) / (1 - abs(d))) / 2).copy_sign(d)
    if name == 'asin': return NAN if abs(d) > 1 else asin(d)
    if name == 'acos':
        if abs(d) > 1: return NAN
        return PI / 2 - asin(d) if abs(d) < D('0.5') else (2 * asin(((1 - d) / 2).sqrt()) if d > 0 else PI - 2 * asin(((1 + d) / 2).sqrt()))
    if name == 'atan': return arctangent(d)
    if name == 'atan2':
        a = arctangent(abs(d / dec(y)))
        if y < 0: a = PI - a
        return a if x > 0 else -a
    if name in ('pow', 'powr'):
        e, a = y, abs(x)
        if x < 0 and (name == 'powr' or e.denominator != 1): return NAN
        size = dec(e) * dec(a).ln() / D(2).ln()
        if abs(size) > 400: r = INF if size > 0 else 0.0
        elif e.denominator == 1 and abs(e.numerator) < 64: r = a ** e.numerator
        else: r = Q((dec(e) * dec(a).ln()).exp())
        return -r if x < 0 and e.numerator & 1 else r
    if name == 'grad': return y * Q(of_numbers('pow', x, y - 1)) if y != 1 else y
    raise KeyError(name)

def special(name, x, y):
    """C99 Annex F and MSL for a zero, an infinity or a NaN among the operands."""
    odd = y is not None and math.isfinite(y) and y == int(y) and int(y) & 1
    if name == 'div':
        if math.isnan(x) or math.isnan(y) or (x == 0 and y == 0) or (math.isinf(x) and math.isinf(y)): return NAN
        size = INF if math.isinf(x) or y == 0 else 0.0
        return math.copysign(size, math.copysign(1, x) * math.copysign(1, y))
    if name == 'fmod': return NAN if math.isnan(x) or math.isnan(y) or math.isinf(x) or y == 0 else x
    if name in ('pow', 'powr'):
        if name == 'powr':                                          # exp2(y log2 x), x not negative
            if math.isnan(x) or math.isnan(y) or x < 0 or (y == 0 and (x == 0 or math.isinf(x))): return NAN
            if x == 1 and math.isinf(y): return NAN
            x = abs(x)
        try: return math.pow(x, y)
        except ValueError: return math.copysign(INF, x) if odd else INF    # a zero to a negative power
    if name == 'atan2':
        return NAN if math.isnan(x) or math.isnan(y) else math.atan2(x, y)
    if math.isnan(x): return NAN
    if name in LOGS: return -INF if x == 0 else INF if x > 0 else NAN
    if name == 'rsqrt': return math.copysign(INF, x) if x == 0 else 0.0 if x > 0 else NAN
    if x == 0: return {'exp2': 1.0, 'cos': 1.0, 'cospi': 1.0, 'exp': 1.0, 'exp10': 1.0, 'cosh': 1.0, 'acosh': NAN, 'acos': PI / 2}.get(name, x)
    return {'sqrt': INF if x > 0 else NAN, 'exp': INF if x > 0 else 0.0, 'exp10': INF if x > 0 else 0.0, 'exp2': INF if x > 0 else 0.0, 'sinh': x, 'cosh': INF, 'tanh': math.copysign(1.0, x),
            'asinh': x, 'acosh': INF if x > 0 else NAN, 'atan': (PI / 2).copy_sign(D(x))}.get(name, NAN)

def answer(name, x, y):
    plain = all(v is None or (math.isfinite(v) and v != 0) for v in (x, y))
    if name == 'grad' and y == 1.0: return 1.0
    v = of_numbers(name, Q(x), None if y is None else Q(y)) if plain else special(name, x, y)
    return Q(v) if isinstance(v, D) else v

BOUND = {'div': .5, 'sqrt': .5, 'fmod': 0, 'sin': 4, 'cos': 4, 'tan': 6, 'sinpi': 4, 'cospi': 4, 'tanpi': 6, 'exp': 4, 'exp10': 4, 'sinh': 4,
         'cosh': 4, 'tanh': 5, 'asinh': 4, 'acosh': 4, 'atanh': 5, 'asin': 4, 'acos': 4, 'atan': 5, 'atan2': 6, 'pow': 16, 'powr': 16, 'grad': 17,
         'exp2': 4, 'log': 4, 'log2': 4, 'log10': 4, 'rsqrt': .5}

state = 0x9E3779B97F4A7C15
def word():
    global state
    state ^= state << 13 & 0xffffffffffffffff; state ^= state >> 7; state ^= state << 17 & 0xffffffffffffffff
    return state >> 16 & 0xffffffff

SPECIAL = [0, 0x80000000, 1, 0x80000001, 0x007fffff, 0x807fffff, LEAST, 0x80800000, 0x3f800000, 0xbf800000, 0x3f000000, 0xbf000000, 0x40000000,
           0xc0000000, 0x40400000, 0xc0400000, 0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x7e800000, 0x7f000000, 0x3f7fffff, 0x3f800001]

def beside(v, reach=2):
    b = bits32(single(Q(v))); return [b + k for k in range(-reach, reach + 1)]
def spread(low, high, n, signs=True):
    """n values evenly spread in the exponent from 2^low to 2^high."""
    out = []
    for i in range(n):
        e = low + (high - low) * i // n
        out.append((word() & 1) << 31 if signs else 0)
        out[-1] |= (e + 127) << 23 | word() & 0x7fffff
    return out
def between(low, high, n): return [bits32(low + (high - low) * word() / 0xffffffff) for _ in range(n)]
def nearest_turns():
    """For every exponent the 24-bit significands that come closest to a multiple of pi / 2."""
    decimal.getcontext().prec = 170
    half = Q(PI) / 2
    decimal.getcontext().prec = 90
    out = []
    for e in range(-22, 105):
        near = (Q(2) ** e / half).limit_denominator((1 << 24) - 1).denominator
        while near < 1 << 23: near *= 2 if near * 2 < 1 << 24 else 1
        out += [bits32(float(near) * 2.0 ** e)]
    return out

def operands():
    turns = [b for k in range(1, 80) for b in beside(Q(PI) * k / 2)] + [b for k in (100, 355, 1000, 12345, 1 << 20) for b in beside(Q(PI) * k)]
    turns += nearest_turns() + [0x5922aa80]
    angles = turns + spread(-20, 127, 700) + between(-7, 7, 300)
    for name in ('sin', 'cos', 'tan'): yield name, [(x,) for x in SPECIAL + angles]
    halves = [bits32(k / 4) for k in range(-40, 41)] + [bits32(k / 2 + 1e6) for k in range(8)] + [bits32(float(2 ** k + 1)) for k in range(20, 24)]
    for name in ('sinpi', 'cospi', 'tanpi'): yield name, [(x,) for x in SPECIAL + halves + spread(-30, 26, 500) + between(-3, 3, 300)]
    ln2 = Q(D(2).ln())
    edges = [b for k in range(-151, 130) for b in beside(ln2 * (2 * k + 1) / 2, 0)]
    limits = [b for v in ('88.72283905', '89.41598629', '-87.33654475', '-103.27892990', '0.34657359', '1') for b in beside(D(v), 3)]
    yield 'exp', [(x,) for x in SPECIAL + edges + limits + spread(-30, 7, 400) + between(-88, 88, 400)]
    tens = [bits32(float(k)) for k in range(-46, 40)]
    yield 'exp10', [(x,) for x in SPECIAL + tens + [b for v in ('38.53183944', '-37.92977945') for b in beside(D(v), 3)] + spread(-30, 5, 400) + between(-38, 38, 400)]
    for name in ('sinh', 'cosh', 'tanh'): yield name, [(x,) for x in SPECIAL + edges[150:] + limits + spread(-30, 7, 400) + between(-10, 10, 400)]
    ones = [b for v in (1, 2, 4096, 2 ** 28, 2 ** 64) for b in beside(v, 6)]
    yield 'asinh', [(x,) for x in SPECIAL + ones + spread(-30, 127, 500) + between(-3, 3, 400)]
    yield 'acosh', [(x,) for x in SPECIAL + ones + [0x3f800000 + (1 << k) + (word() & (1 << k) - 1) for k in range(23) for _ in range(12)] + spread(0, 127, 400, False)]
    units = beside(Q(1, 2), 4) + [0x3f800000 - (1 << k) + (word() & (1 << k) - 1) for k in range(23) for _ in range(8)]
    for name in ('atanh', 'asin', 'acos'): yield name, [(x ^ word() & 0x80000000,) for x in units] + [(x,) for x in SPECIAL + spread(-30, -1, 300) + between(-1, 1, 400)]
    yield 'atan', [(x,) for x in SPECIAL + beside(D('0.41421356'), 4) + beside(D('2.41421356'), 4) + spread(-30, 40, 500) + between(-4, 4, 300)]
    pairs = [(x, y) for x in SPECIAL for y in SPECIAL]
    normal = lambda: (word() & 0x80000000) | (1 + word() % 254) << 23 | word() & 0x7fffff
    near = lambda k: (word() & 0x80000000) | (127 - k + word() % (2 * k)) << 23 | word() & 0x7fffff
    ends = [tuple(word() & 0x80000000 | e + word() % 5 << 23 | word() & 0x7fffff for _ in '12') for e in (1, 24, 60, 250) for _ in range(60)]
    yield 'atan2', pairs + ends + [(near(4), near(4)) for _ in range(600)] + [(normal(), normal()) for _ in range(300)]
    whole = [(bits32(float(a)), bits32(float(b))) for a in range(1, 33) for b in range(1, 33)] + [(bits32(3.0), bits32(49.0)), (bits32(1.0), bits32(49.0))]
    close = []                                                     # quotients that all but tie
    while len(close) < 400:
        y = word() & 0x7fffff | 0x800000; q = 2 * (word() & 0x7fffff | 0x800000) + 1
        x, r = divmod(q * y + (1 << 24), 1 << 25)
        if 1 << 23 <= x < 1 << 24: close.append((bits32(float(x)), bits32(float(y))))
    top, least = [], []
    for k in range(300):
        d = 1 + word() % 126                                                 # the divisor's exponent field
        top.append((d + 126 + k % 3 << 23 | word() & 0x7fffff, d << 23 | word() & 0x7fffff))       # quotients about 2^126 to 2^129
        least.append((d << 23 | word() & 0x7fffff, d + 124 + k % 3 << 23 | word() & 0x7fffff))      # about 2^-127 to 2^-124
    yield 'div', pairs + top + least + whole + close + [(near(30), near(30)) for _ in range(900)] + [(normal(), normal()) for _ in range(900)]
    squares = [bits32(float(k * k)) for k in range(1, 200)] + [b for k in range(4095, 4000, -7) for b in beside(k * k, 1)]
    ties = [b for k in range(200) for b in beside(Q(2 * (0x800000 + word() % 0x7fffff) + 1, 1 << 24) ** 2 * 4 ** (k % 9 - 4), 1)]
    yield 'sqrt', [(x,) for x in SPECIAL + squares + ties + spread(-126, 127, 700, False)]
    yield 'fmod', pairs + [(near(30), near(30)) for _ in range(500)] + [(normal(), normal()) for _ in range(300)] + [(bits32(5.5), bits32(-5.5)), (bits32(-1.0), bits32(3.0))]
    exact = [(a, b) for a in range(1, 101) for b in (1, 2, 3)]
    for a in list(range(2, 41)) + [255, 256, 257, 3451, 3467, 4095]:
        for b in range(1, 25):
            v = Q(a) ** b
            if v < 2 ** 127 and Q(single(v)) == v: exact.append((a, b))
    powers = [(bits32(float(a)), bits32(float(b))) for a, b in exact]
    powers += [(b, bits32(1.0)) for b in spread(-125, 126, 200, False)]
    powers += [(bits32(1 + k / 1000), bits32(2000.0)) for k in range(1, 40)]
    root = bits32(math.sqrt(2)); logs = []
    for _ in range(700):
        x = (root - 0x400000 + (word() & 0x7fffff)) if word() & 1 else (1 + word() % 253) << 23 | word() & 0x7fffff
        size = math.log2(f32(x))
        if size: logs.append((x, bits32(max(-3e38, min(3e38, (word() / 0xffffffff * 250 - 125) / size)))))
    logs += [(root - k * 977, bits32(s * 252.0 / math.log2(f32(root - k * 977)) / 2)) for k in range(60) for s in (1, -1)]
    signs = [(bits32(-float(a)), bits32(float(b))) for a in (1, 2, 3, 7) for b in (-3, -2, -1, 1, 2, 3, 4)]
    edge = [(bits32(2.0), bits32(v)) for v in (127.0, 127.99999, 128.0, -125.5, -126.0, -149.0, -150.0, -151.0)]
    yield 'pow', pairs + powers + logs + signs + edge
    yield 'powr', pairs + powers + logs + edge
    yield 'grad', [(bits32(float(a)), bits32(float(b))) for a in range(1, 13) for b in (2, 3, 4)]

    # The precise functions 0081 leaves to the device's instruction, for the readback.
    yield 'exp2', [(x,) for x in SPECIAL + [bits32(float(k)) for k in range(-151, 130)] + spread(-30, 7, 300) + between(-126, 128, 300)]
    for name in LOGS: yield name, [(x,) for x in SPECIAL + ones + spread(-126, 127, 500, False) + between(.5, 2, 500) + [bits32(float(10 ** k)) for k in range(11)]]
    yield 'rsqrt', [(x,) for x in SPECIAL + squares + spread(-126, 127, 500, False)]

def main():
    count = 0
    with open(sys.argv[1], 'w') as out:
        for name, rows in operands():
            for row in dict.fromkeys(rows):
                x, y = f32(row[0]), f32(row[1]) if len(row) == 2 else None
                denormal = lambda u: u is not None and 0 < abs(u) < 2.0 ** -126
                flush = lambda v: math.copysign(0.0, v) if v is not None and abs(v) < 2.0 ** -126 else v
                v = answer(name, x, y)
                w = answer(name, flush(x), flush(y)) if denormal(x) or denormal(y) else v
                flags = ''
                small = isinstance(v, Q) and 0 < abs(v) <= Q(2) ** -126 * (1 + Q(1, 1 << 19))
                if denormal(x) or denormal(y) or small: flags += 'd'
                if v == 0 and name in ('sinpi', 'cospi', 'tanpi', 'cos', 'tan', 'sin') and (x != 0 or name in ('sinpi', 'tanpi')): flags += 'z'
                if w == 0 and name in ('sinpi', 'tanpi') and 'z' not in flags: flags += 'z'     # of a denormal read as a zero
                if single(v) == 0 and name in ('exp', 'exp2', 'exp10', 'pow', 'powr'): flags += 'z'
                if name == 'acos' and v == 0: flags += 'z'
                if name in ('pow', 'powr', 'exp10', 'grad') and isinstance(v, Q) and not small and Q(single(v)) == v if math.isfinite(single(v)) else False: flags += 'x'
                print(name, *(f'{b:08x}' for b in (row[0], row[1] if len(row) == 2 else 0)), f'{bits32(single(v)):08x}', f'{bits64(double(v)):016x}',
                      f'{bits32(single(w)):08x}', f'{bits64(double(w)):016x}', BOUND[name], flags or '-', sep='\t', file=out)
                count += 1
    print(count, 'operands')
if __name__ == '__main__': main()
