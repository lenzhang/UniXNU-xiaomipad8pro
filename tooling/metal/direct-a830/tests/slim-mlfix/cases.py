#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Write the cases of ml.metal and shapes.py: inputs, and the answers worked out here.

usage: cases.py OUT

One case is
    case NAME LIBRARY KERNEL THREADS-PER-GROUP GROUPS THREADGROUP-BYTES
    in SLOT HEX         a buffer before the run
    want SLOT HEX       the buffer after it, every byte (a buffer without one is not changed)
    ptr SLOT OFFSET TO  buffer TO's address, written there before the run and not compared
    end
Inputs are chosen so that every float operation is exact: an answer has one bit pattern, whatever the
order of the sum. Integers of N bits are Python's, cut to N.
"""
import itertools
import random
import struct
import sys

out = []
POISON = 0xABABABAB


def u32(*values):
    return struct.pack(f'<{len(values)}I', *(v & 0xffffffff for v in values))


def f32(*values):
    return struct.pack(f'<{len(values)}f', *values)


def bf16(*values):
    halves = [struct.unpack('<I', struct.pack('<f', v))[0] for v in values]
    assert not any(h & 0xffff for h in halves)
    return struct.pack(f'<{len(values)}H', *(h >> 16 for h in halves))


def f16(*values):
    return struct.pack(f'<{len(values)}e', *values)


def poison(words):
    return u32(*[POISON] * words)


def case(name, library, kernel, local, groups, inputs, wants, threadgroup=0, pointers=()):
    out.append(f'case {name} {library} {kernel} {",".join(map(str, local))} {",".join(map(str, groups))} {threadgroup}')
    out.extend(f'in {slot} {data.hex()}' for slot, data in sorted(inputs.items()))
    for slot, data in sorted(wants.items()):
        assert len(data) == len(inputs[slot]), name
        out.append(f'want {slot} {data.hex()}')
    out.extend(f'ptr {slot} {offset} {to}' for slot, offset, to in pointers)
    out.append('end')


# ---- 6-bit weights

def packed6(codes):
    data = bytearray()
    for i in range(0, len(codes), 4):
        word = codes[i] | codes[i + 1] << 6 | codes[i + 2] << 12 | codes[i + 3] << 18
        data += word.to_bytes(3, 'little')
    return bytes(data)


def quantized():
    r = random.Random(6)
    for rows, groups in ((1, 8), (5, 8), (3, 16)):
        columns = groups * 32
        codes = [[r.randrange(64) for _ in range(columns)] for _ in range(rows)]
        codes[0][:4] = [63, 0, 63, 1]
        scales = [[r.choice((.25, .5, 1., 2., -1.)) for _ in range(groups)] for _ in range(rows)]
        biases = [[r.randrange(-16, 16) / 4 for _ in range(groups)] for _ in range(rows)]
        x = [float(r.randrange(-8, 9)) for _ in range(rows)]
        weight = lambda i, j: scales[i][j // 32] * codes[i][j] + biases[i][j // 32]
        data = f32(*x, *sum(scales, []), *sum(biases, [])) + packed6(sum(codes, []))
        want = [sum(x[i] * weight(i, j) for i in range(rows)) for j in range(columns)]
        case(f'quantized_row6.{rows}x{columns}', 'ml', 'quantized_row6', (32, 1, 1), (columns // 256, 1, 1),
             {0: data, 1: poison(columns), 2: u32(rows, groups)}, {1: f32(*want)})
    for rows, columns in ((3, 256), (4, 768)):
        groups = columns // 32
        codes = [[r.randrange(64) for _ in range(columns)] for _ in range(rows)]
        scales = [[r.choice((.25, .5, 1., 2.)) for _ in range(groups)] for _ in range(rows)]
        biases = [[r.randrange(-16, 16) / 4 for _ in range(groups)] for _ in range(rows)]
        x = [float(r.randrange(-8, 9)) for _ in range(columns)]
        data = f32(*x, *sum(scales, []), *sum(biases, [])) + packed6(sum(codes, []))
        want = [sum(x[j] * (scales[i][j // 32] * codes[i][j] + biases[i][j // 32]) for j in range(columns)) for i in range(rows)]
        case(f'quantized_column6.{rows}x{columns}', 'ml', 'quantized_column6', (32, 1, 1), (rows, 1, 1),
             {0: data, 1: poison(rows), 2: u32(columns, rows)}, {1: f32(*want)})


# ---- products

def products():
    r = random.Random(8)
    for name, pack, size, most in (('f32', f32, 4, 9), ('f16', f16, 2, 9), ('bf16', bf16, 2, 3)):
        for rows, inner, columns in ((4, 4, 4), (6, 7, 9)):
            a = [[float(r.randrange(-most, most + 1)) for _ in range(inner)] for _ in range(rows)]
            b = [[float(r.randrange(-most, most + 1)) for _ in range(columns)] for _ in range(inner)]
            want = [sum(a[i][k] * b[k][j] for k in range(inner)) for i in range(rows) for j in range(columns)]
            pad = b'\0' * (-(rows * columns * size) % 4)
            data = pack(*sum(a, []), *sum(b, []))
            case(f'product_{name}.{rows}x{inner}x{columns}', 'ml', f'product_{name}', (1, 1, 1), ((columns + 3) // 4, (rows + 3) // 4, 1),
                 {0: data + b'\0' * (-len(data) % 4), 1: b'\0' * (rows * columns * size) + pad, 2: u32(rows, inner, columns)}, {1: pack(*want) + pad})
    for name, pack, n, most in (('4_f32', f32, 4, 9), ('6_f32', f32, 6, 9), ('8_f32', f32, 8, 9), ('16_f32', f32, 16, 9),
                                ('8_f16', f16, 8, 9), ('8_bf16', bf16, 8, 3)):
        data, want = [], []
        for _ in range(3):
            a, b = ([float(r.randrange(-most, most + 1)) for _ in range(n * n)] for _ in range(2))
            data += a + b
            want += [sum(a[i * n + k] * b[k * n + j] for k in range(n)) for i in range(n) for j in range(n)]
        case(f'tiles{name}', 'ml', f'tiles{name}', (1, 1, 1), (3, 1, 1), {0: pack(*data), 1: b'\xab' * len(pack(*want))}, {1: pack(*want)})
    for rows, inner, columns in ((1, 4, 1), (3, 6, 5)):
        a, b = ([complex(r.randrange(-9, 10), r.randrange(-9, 10)) for _ in range(n)] for n in (rows * inner, inner * columns))
        want = [sum(a[i * inner + k] * b[k * columns + j] for k in range(inner)) for i in range(rows) for j in range(columns)]
        flat = lambda values: f32(*(p for v in values for p in (v.real, v.imag)))
        case(f'complex_product.{rows}x{inner}x{columns}', 'ml', 'complex_product', (1, 1, 1), (columns, rows, 1),
             {0: flat(a + b), 1: poison(2 * len(want)), 2: u32(rows, inner, columns)}, {1: flat(want)})


# ---- convolutions: 150 of them, 96 with windows that start before the picture

def convolutions():
    r = random.Random(150)
    shapes = [(w, c, k, s, p, d) for w, c, k, s, p, d in itertools.product(
        ((5, 4), (7, 6), (6, 6)), ((1, 1), (3, 2)), ((1, 1), (3, 3), (5, 4)), (1, 2), ((0, 0), (1, 1), (2, 3)), (1, 2))]
    shapes = [x for x in shapes if all(x[0][n] + 2 * x[4][n] > x[5] * (x[2][n] - 1) for n in (0, 1))]
    padded, plain = ([x for x in shapes if (x[4] != (0, 0)) == bool(n)] for n in (1, 0))
    chosen = sorted(r.sample(padded, 96) + r.sample(plain, min(54, len(plain))))
    for n, ((w, h), (c, f), (kw, kh), s, (px, py), d) in enumerate(chosen):
        ow, oh = (w + 2 * px - d * (kw - 1) - 1) // s + 1, (h + 2 * py - d * (kh - 1) - 1) // s + 1
        x = [float(r.randrange(1, 10)) for _ in range(w * h * c)]
        k = [float(r.randrange(-9, 10)) for _ in range(f * kw * kh * c)]
        want = []
        for oy, ox, at in itertools.product(range(oh), range(ow), range(f)):
            total = 0.
            for j, i in itertools.product(range(kh), range(kw)):
                cx, cy = ox * s - px + i * d, oy * s - py + j * d
                if 0 <= cx < w and 0 <= cy < h:
                    total += sum(x[(cy * w + cx) * c + m] * k[((at * kh + j) * kw + i) * c + m] for m in range(c))
            want.append(total)
        inputs = {0: f32(*x, *k), 1: poison(len(want)), 2: u32(w, h, c, f, kw, kh, s, s, px, py, d, d, ow, oh)}
        name = f'{n:03}.{w}x{h}x{c}.k{kw}x{kh}.s{s}.p{px}x{py}.d{d}'
        case(f'convolve.{name}', 'ml', 'convolve', (1, 1, 1), (ow, oh, f), inputs, {1: f32(*want)})
        case(f'convolve_blocked.{name}', 'ml', 'convolve_blocked', (32, 1, 1), (ow, oh, f), inputs, {1: f32(*want)}, 4 * kw * kh * c + 16)


# ---- reductions to an index, and lanes off the end

def reductions():
    r = random.Random(4)
    for n in (1, 2, 5, 16, 31, 32, 33, 64, 100):
        rows = [[float(r.randrange(-3, 4)) for _ in range(n)] for _ in range(3)] + [[2.] * n]
        for name, pick in (('arg_min', min), ('arg_max', max)):
            want = [row.index(pick(row)) for row in rows]
            case(f'{name}.{n}', 'ml', name, (32, 1, 1), (4, 1, 1), {0: f32(*sum(rows, [])), 1: poison(8), 2: u32(n, 4)},
                 {1: u32(*(v for w in want for v in (w, w)))})
    for far in (0, 1, 5, 16, 31, 32, 40):
        want = []
        for t in range(64):
            lane, quad, q = t % 32, t % 4, far & 3
            want += [1000 + t + (far if lane + far < 32 else 0), 1000 + t - (far if lane >= far else 0),
                     1000 + t + (q if quad + q < 4 else 0), 1000 + t - (q if quad >= q else 0)]
        for local in (32, 64):
            case(f'past_the_end.{far}.{local}', 'ml', 'past_the_end', (local, 1, 1), (64 // local, 1, 1), {1: poison(256), 2: u32(far)}, {1: u32(*want)})
        want = []
        for t in range(80):
            lane, lanes, quad, q = t % 40 % 32, 32 if t % 40 < 32 else 8, t % 4, far & 3
            # What a lane that is not there holds, nobody knows.
            want += [POISON if lanes <= lane + far < 32 else 1000 + t + (far if lane + far < 32 else 0), 1000 + t - (far if lane >= far else 0),
                     1000 + t + (q if quad + q < 4 else 0), 1000 + t - (q if quad >= q else 0)]
        case(f'past_the_end.{far}.40', 'ml', 'past_the_end', (40, 1, 1), (2, 1, 1), {1: poison(320), 2: u32(far)}, {1: u32(*want)})


# ---- the rest

def others():
    r = random.Random(9)
    bins = 7
    x = [float(r.randrange(-99, 100)) for _ in range(256)]
    case('scatter_add', 'ml', 'scatter_add', (32, 1, 1), (8, 1, 1), {0: f32(*x), 1: f32(*[0.] * bins), 2: u32(bins)},
         {1: f32(*(sum(x[b::bins]) for b in range(bins)))})
    x = x[:64]
    want = []
    for i in range(64):
        q = x[i & ~3:(i & ~3) + 4]
        want += [sum(q), max(q) - min(q), q[3 - i % 4], q[2]]
    case('quads', 'ml', 'quads', (32, 1, 1), (2, 1, 1), {0: f32(*x), 1: poison(256)}, {1: f32(*want)})
    for n in (32, 40, 64):                             # 40: a wave and a part of one
        x = [float(r.randrange(-9, 10)) for _ in range(3 * n)]
        want = []
        for g in range(3):
            t, far = x[g * n:(g + 1) * n], 1
            while far < n:
                t = [t[i] + t[(i + far) % n] for i in range(n)]
                far *= 2
            want += t
        case(f'barriers.{n}', 'ml', 'barriers', (n, 1, 1), (3, 1, 1), {0: f32(*x), 1: poison(3 * n)}, {1: f32(*want)}, 4 * n)
    data, want = b'', []
    for i in range(33):
        a, b, c = [float(r.randrange(-99, 100)) for _ in range(3)], r.randrange(256), [float(r.randrange(-99, 100)) for _ in range(3)]
        data += f32(*a) + bytes([b, 0]) + f16(*c)
        want += [p * b + q for p, q in zip(a, c)]
    assert len(data) == 33 * 20
    case('aligned', 'ml', 'aligned', (1, 1, 1), (33, 1, 1), {0: data, 1: poison(99)}, {1: f32(*want)})
    rows, columns, samples = 5, 48, 4
    w = [[r.randrange(-8, 9) / 4 for _ in range(columns)] for _ in range(rows)]
    x = [[float(r.randrange(-2, 3)) for _ in range(columns)] for _ in range(samples)]
    t = [[float(r.randrange(-9, 10)) for _ in range(rows)] for _ in range(samples)]
    errors = [[sum(a * b for a, b in zip(w[i], x[s])) - t[s][i] for s in range(samples)] for i in range(rows)]
    after = [w[i][c] - sum(errors[i][s] * x[s][c] for s in range(samples)) / 8 for i in range(rows) for c in range(columns)]
    case('linear_step', 'ml', 'linear_step', (32, 1, 1), (rows, 1, 1),
         {0: f32(*sum(w, [])), 1: f32(*sum(x, [])), 2: f32(*sum(t, [])), 3: u32(columns, samples, rows, 0), 4: poison(rows)},
         {0: f32(*after), 4: f32(*(sum(e * e for e in row) for row in errors))})
    weights, biases = ([[float(r.randrange(-3, 4)) for _ in range(n)] for _ in range(2)] for n in (4, 16))
    order, want = (1, 0, 1), []
    for i in range(16):
        v = float(i)
        for layer in order: v = v * weights[layer][i & 3] + biases[layer][i]
        want.append(v)
    # Buffer 0 the network, 1 its two layers of 24 bytes, 2 to 5 their weights and biases, 6 the answer.
    case('nested', 'ml', 'nested', (1, 1, 1), (16, 1, 1),
         {0: u32(0, 0, 0, 0, order[0], len(order)), 1: u32(0, 0, 0, 0, 1, 0) + u32(0, 0, 0, 0, 0, 0), 2: f32(*weights[0]), 3: f32(*biases[0]),
          4: f32(*weights[1]), 5: f32(*biases[1]), 6: poison(16)}, {6: f32(*want)}, 0,
         ((0, 0, 1), (0, 8, 6), (1, 0, 2), (1, 8, 3), (1, 24, 4), (1, 32, 5)))


# ---- shapes.py

def signed(v, width):
    v &= (1 << width) - 1
    return v - (v >> (width - 1) << width)


def quotient(a, b):
    return abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)


def shapes():
    r = random.Random(5)
    for width in (5, 6, 24):
        ones, top = (1 << width) - 1, 1 << (width - 1)
        edge = [0, 1, 3, top - 1, top, top + 1, ones - 1, ones]
        pairs = [(a, b) for a in edge for b in edge if b]
        # The bits above are other numbers' and must not come through.
        dirty = [(a | r.getrandbits(32 - width) << width, b | r.getrandbits(32 - width) << width) for a, b in pairs]
        s = lambda v: signed(v, width)
        ops = {'add': lambda a, b: a + b, 'sub': lambda a, b: a - b, 'mul': lambda a, b: a * b, 'udiv': lambda a, b: a // b,
               'urem': lambda a, b: a % b, 'sdiv': lambda a, b: quotient(s(a), s(b)), 'srem': lambda a, b: s(a) - quotient(s(a), s(b)) * s(b),
               'shl': lambda a, b: a << b % width, 'lshr': lambda a, b: a >> b % width, 'ashr': lambda a, b: s(a) >> b % width}
        for op, make in ops.items():
            # The one quotient without an answer.
            use = [i for i, (a, b) in enumerate(pairs) if op not in ('sdiv', 'srem') or (s(a), s(b)) != (-top, -1)]
            want = b''
            for i in use:
                b = pairs[i][1]
                v = make(*pairs[i]) & ones
                less = s(v) < s(b)
                want += u32(v, s(v), less, v < b) + f32(s(v), v) + u32(s(v) if less else s(b), POISON)
            case(f'i{width}_{op}', 'shapes', f'i{width}_{op}', (1, 1, 1), (len(use), 1, 1),
                 {0: u32(*(v for i in use for v in dirty[i])), 1: poison(8 * len(use))}, {1: want})
    for width, name in ((5, 'i5_calls'), (6, 'i6_calls'), (24, 'i24_calls'), (6, 'i6_calls_2'), (40, 'i40_calls')):
        ones, top = (1 << width) - 1, 1 << (width - 1)
        edge = [0, 1, 3, 0x7fffffff, 0x80000000, 0xffffffff] + [v & 0xffffffff for v in (top - 1, top, top + 1, ones - 1, ones)]
        pairs = [(a, b) for a in edge for b in edge]
        want = b''
        for pair in pairs:
            a, b = ((v << 32 | v) & ones for v in pair)
            sa, sb = signed(a, width), signed(b, width)
            limit = lambda v, low, high: min(max(v, low), high)
            bits = f'{a:0{width}b}'
            turn = lambda n: ((a << width | b) >> n) & ones
            values = [min(sa, sb), max(sa, sb), min(a, b), max(a, b), limit(sa + sb, -top, top - 1), limit(sa - sb, -top, top - 1),
                      min(a + b, ones), max(a - b, 0), abs(sa), width - len(bits.lstrip('0')), width - len(bits.rstrip('0')), bits.count('1'),
                      int(bits[::-1], 2), turn(width - 3), turn(3)]
            values = [v & ones for v in values]
            want += u32(*(v ^ v >> 32 for v in values), POISON)
        case(name, 'shapes', name, (1, 1, 1), (len(pairs), 1, 1), {0: u32(*sum(pairs, ())), 1: poison(16 * len(pairs))}, {1: want})
    seeds = [(r.getrandbits(32), r.getrandbits(32)) for _ in range(16)] + [(15, 1), (16, 31), (0, 0), (31, 17)]
    want = b''
    for a, k in seeds:
        c, total, negative, floats = a & 31, 0, 0, 0
        for _ in range(37):
            p = signed(c * k, 5)
            total += signed(c, 5) * 100 + p
            negative += signed(c, 5) < 0
            floats += p
            c = (c + k) & 31
        want += u32(total, negative, c) + f32(floats) + poison(4)
    case('i5_loop', 'shapes', 'i5_loop', (1, 1, 1), (len(seeds), 1, 1), {0: u32(*sum(seeds, ())), 1: poison(8 * len(seeds))}, {1: want})
    want = b''.join(u32(sum(c * c for c in range(signed(a | 16, 5), 0)), 0) + poison(6) for a, _ in seeds)
    case('i5_exit', 'shapes', 'i5_exit', (1, 1, 1), (len(seeds), 1, 1), {0: u32(*sum(seeds, ())), 1: poison(8 * len(seeds))}, {1: want})

    words = [r.randrange(1, 1000) for _ in range(40)]
    threads = 4
    for name, step in (('before_loop', 1), ('before_records', 3)):
        for back in (-2, -5):
            x = [back, *words[1:]]
            want = b''
            for i in range(threads):
                start, total = (back - i) * step + (step == 3), 0
                for n in range(9):
                    at = start + n * step
                    total = total * 3 + (x[at] & 0xffffffff if at >= 0 else 0)
                want += u32(total) + poison(7)
            case(f'{name}.{-back}', 'shapes', name, (1, 1, 1), (threads, 1, 1), {0: u32(*x), 1: poison(8 * threads)}, {1: want})
    x = [-7, *words[1:]]
    want = b''.join(u32(x[-7 - i + 20]) + poison(7) for i in range(threads))
    case('before_choice', 'shapes', 'before_choice', (1, 1, 1), (threads, 1, 1), {0: u32(*x), 1: poison(8 * threads)}, {1: want})

    x = [r.randrange(-64, 64) / 4 for _ in range(64)]
    dirty = [struct.unpack('<I', f32(v))[0] | r.getrandbits(16) for v in x]
    want = b''
    for i in range(8):
        t = 0.
        for v in x[4 * i:4 * i + 4]: t = t * 2 + v
        want += f32(t) + poison(7)
    case('ints_to_floats', 'shapes', 'ints_to_floats', (1, 1, 1), (8, 1, 1), {0: u32(*dirty[:32]), 1: poison(64)}, {1: want})
    for name in ('lanes_counted', 'lanes_unrolled'):
        want = b''
        for i in range(8):
            t = 0.
            for v in x[8 * i:8 * i + 8]: t = t * 2 + v
            want += f32(t, x[8 * i + 6] + 1, x[8 * i + 7] + 1) + poison(5)
        case(name, 'shapes', name, (1, 1, 1), (8, 1, 1), {0: f32(*x), 1: poison(64)}, {1: want})


def main():
    quantized(), products(), convolutions(), reductions(), others(), shapes()
    open(sys.argv[1], 'w').write('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
