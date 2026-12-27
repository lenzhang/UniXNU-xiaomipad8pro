# SPDX-License-Identifier: MIT
"""Piano's regression manifest and independent scalar CPU references. No framework imports."""
import math
import struct


def case(framework, op, origin, variant=None, *, atol=0, rtol=0, **params):
    name = f'{framework}.{op}' + ('' if variant is None else f'.{variant}')
    return dict(id=name, framework=framework, op=op, origin=origin, params=params,
                atol=atol, rtol=rtol, suite='local', seed=0)


def inventory():
    rows = []
    for op, change in [('conv2d', '9b393735'), ('extrema', '19692ca8'),
                       ('complex64', 'b929f529'), ('gradient', '9fd31a65'),
                       ('private_mm', '18df9066'), ('bf16', '76852541'),
                       ('qmm6', '2b4e88cb'), ('qmv4', '76852541')]:
        rows.append(case('mlx', op, change))
    rows.append(case('mlx', 'attention', 'local SDPA', atol=2e-6))
    for flags in range(4):
        rows.append(case('Metal', 'tile', 'a8dc2dbb', flags, flags=flags))
    for op, change in [('narrow6', '2b4e88cb'), ('bitcast', '76852541'),
                       ('complex64','b929f529'), ('extrema','19692ca8'),
                       ('half_mad', 'a8dc2dbb'), ('subgroups', '1fb2dee9'),
                       ('precise', 'af204ca0'), ('half3word', 'b41d53e2'),
                       ('constants', '1266c4ef'), ('sample', 'cb23dd67'),
                       ('no_copy', '93957e5a'), ('stitch', '96a13357'),
                       ('surface_url', 'a2860bf4'), ('signed_window', '9b393735'),
                       ('private960', 'W-224'), ('retire', 'W-225')]:
        rows.append(case('Metal', op, change))
    for op in ('add', 'mul', 'div', 'relu', 'sigmoid', 'tanh', 'exp', 'sqrt',
               'sum', 'mean', 'argmax', 'transpose', 'matmul', 'conv2d',
               'max_pool2d', 'layer_norm', 'train'):
        rows.append(case('torch', op, {'conv2d': '9b393735', 'argmax': '19692ca8',
                         'matmul': '18df9066'}.get(op, 'local PyTorch'),
                         atol=2e-6 if op in ('sigmoid', 'tanh', 'exp', 'layer_norm') else 0))
    for n in (65535, 65536, 65537, 65539):
        rows.append(case('Metal','groups','e33d049b',n,rows=n))
        rows.append(case('torch', 'softmax', 'e33d049b', n, rows=n, atol=2e-6))
    for op in ('sort', 'topk'):
        rows.append(case('MPSGraph', op, '3e33463b' if op == 'sort' else '133f2910'))
    rows.extend([case('MPS', 'topk', '133f2910'), case('MPSGraph', 'literal', '93957e5a'),
                 case('MPSGraph', 'chain', '96a13357'),
                 case('CI', 'invert', 'local CIColorInvert', atol=1),
                 case('CoreML', 'affine', 'a2860bf4')])
    for op in ('face', 'animals', 'human', 'segmentation', 'saliency', 'instances'):
        rows.append(case('Vision', op, 'W-223 / W-225', atol=0.004))
    for lib in ('mlx-lm', 'llama.cpp'):
        rows.append(case(lib, 'decode', 'local greedy decode'))
    rows.append(case('mlx', 'gemm2048', 'local FP32 2048^3', n=2048))
    return rows


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def bf16(x):
    u, = struct.unpack('<I', struct.pack('<f', x))
    return struct.unpack('<f', struct.pack('<I', (u+32767+((u >> 16) & 1)) & 0xffff0000))[0]


def half(x):
    return struct.unpack('<e', struct.pack('<e', x))[0]


def inputs(c):
    op = c['op']
    if op in ('conv2d', 'signed_window'):
        return dict(x=list(range(1, 13)), w=[1, -1, 2, 3, 4, -2, 5, 1, 2], guards=[-97, 83])
    if op in ('extrema', 'argmax'):
        return dict(x=[0]*29 + [-8, 12, 1, -8, 12])
    if op == 'complex64':
        return dict(a=[1, 3, 2, -1, -2, 5, 4, 2], b=[3, 2, -4, 1, 2, 6, 5, -3])
    if op in ('narrow6', 'qmm6', 'qmv4'):
        bits = 4 if op == 'qmv4' else 6
        m,n=(64,64) if op=='qmm6' else (1,2)
        return dict(bits=bits, m=m, n=n, x=[i%7-3 for i in range(m*64)],
                    q=[(13*i+i//7) % (1 << bits) for i in range(n*64)],
                    scales=[.5, .25]*(n//2), biases=[-3, 1]*(n//2))
    if op in ('bf16', 'bitcast'):
        return dict(x=[1+1/256, 1+3/256, -3.75, 0.125, 9.5, -13, 64, -0.5])
    if op == 'attention':
        return dict(q=[1, 0, 1, -1], k=[1, 2, -1, 0, 3, 1], v=[2, -3, 4, 1, -2, 5])
    if op == 'precise':
        return dict(x=[f32(math.pi), 2**20, -1.25, 3, f32(1+2**-23), .25])
    if op == 'tile':
        return dict(x=list(range(13*11)), flags=c['params']['flags'])
    if op == 'half_mad':
        return dict(a=[2048, 1, -2048, .5, 3, -1, .25, 1]*8,
                    b=[1+(i%8)/8 for i in range(64)])
    if op in ('softmax','groups'):
        return dict(rows=c['params']['rows'])
    if op in ('sort', 'topk'):
        return dict(x=[3, -4, 1, 9, 6, 2, 0, 8])
    if op in ('private_mm', 'matmul'):
        return dict(x=[(i*5)%11-6 for i in range(2*32)],
                    w=[(i*7)%13-4 for i in range(32*3)])
    if op == 'train':
        return dict(x=[1, 2, -1], target=[3, 4, -2], weight=1, bias=0, lr=0.125)
    return dict(x=[-2, -1, 0, 1, 2, 3, 4, 5])


def softmax(row):
    e = [math.exp(x-max(row)) for x in row]
    return [v/sum(e) for v in e]


def precise(x):
    p, large, neg, three, near, quarter = x
    # Per-element ULP budgets for this local non-fast regression, not a conformance spec.
    return [(math.sin(p), 4), (math.sin(large), 4), (math.cos(large), 4),
            (math.tan(neg), 4), (math.exp(neg), 4), (10**quarter, 4),
            (math.sinh(neg), 4), (math.cosh(neg), 4), (math.acosh(near), 4),
            (math.fmod(neg, three), 0), (math.sqrt(three), 0), (neg/three, 0),
            (three**quarter, 16), (three**1, 0), (math.sin(math.pi*quarter), 4),
            (math.cos(math.pi*quarter), 4), (math.tan(math.pi*quarter), 4)]


def expected(c):
    """Flat, named outputs. Native model, Vision and full-size GEMM use paired CPU execution."""
    op = c['op']
    d = inputs(c)
    x = d.get('x')
    if op in ('conv2d', 'signed_window'):
        y = [sum(x[4*(i+u-1)+j+v-1]*d['w'][3*u+v] for u in range(3) for v in range(3)
                 if 0 <= i+u-1 < 3 and 0 <= j+v-1 < 4) for i in range(3) for j in range(4)]
        return dict(out=y, guards=d['guards'])
    if op == 'extrema':
        return dict(imin=[x.index(min(x))], imax=[x.index(max(x))], total=[sum(x)])
    if op == 'complex64':
        a, b = ([complex(*d[k][i:i+2]) for i in range(0, 8, 2)] for k in ('a', 'b'))
        z = [sum(a[i*2+k]*b[2*k+j] for k in range(2)) for i in range(2) for j in range(2)]
        return dict(real=[v.real for v in z], imag=[v.imag for v in z])
    if op == 'gradient':
        return dict(out=[3, 2*6])
    if op in ('qmm6', 'qmv4', 'narrow6'):
        out = [sum(x[k*64+i]*(d['q'][r*64+i]*d['scales'][r]+d['biases'][r])
                   for i in range(64)) for k in range(d['m']) for r in range(d['n'])]
        if op == 'narrow6':
            return dict(out=out, induction=list(range(16))+list(range(-16, 1)),
                        negative=[0]*16+[1]*16)
        return dict(out=out)
    if op == 'attention':
        out = []
        for a, b in zip(d['q'][::2], d['q'][1::2]):
            p = softmax([(a*u+b*v)*.5 for u, v in zip(d['k'][::2], d['k'][1::2])])
            out.extend(sum(w*d['v'][2*i+j] for i, w in enumerate(p)) for j in range(2))
        return dict(out=out)
    if op in ('bf16', 'bitcast'):
        return dict(out=list(map(bf16, x)))
    if op in ('private_mm', 'matmul'):
        return dict(out=[sum(x[i*32+k]*d['w'][k*3+j] for k in range(32))
                         for i in range(2) for j in range(3)])
    if op == 'tile':
        out, lanes = [-99]*128, [0]*64
        for r in range(8):
            for j in range(8):
                a, b = (j, r) if d['flags'] & 1 else (r, j)
                v = x[(1+a)*13+2+b]
                a, b = (j, r) if d['flags'] & 2 else (r, j)
                out[(3+a)*11+1+b] = v
                lane = 16*(r//4)+8*(j//4)+2*(r%4)+(j//2)%2
                lanes[2*lane+j%2] = v
        return dict(out=out, lanes=lanes)
    if op == 'half_mad':
        y = [0]*64
        for k in range(8):
            for i in range(64):
                y[i] = half(y[i]+d['a'][8*(i//8)+k]*d['b'][k*8+i%8])
        return dict(out=y)
    if op == 'subgroups':
        return dict(lane=[i%32 for i in range(77)],
                    total=[sum(range(a, min(a+32, 77))) for a in range(0, 77, 32)
                           for _ in range(a, min(a+32, 77))])
    if op == 'precise':
        return dict(out=[f32(v) for v, _ in precise(x)])
    if op in ('sort', 'topk'):
        order = sorted(range(len(x)), key=x.__getitem__, reverse=op == 'topk')
        if op == 'topk':
            order = order[:3]
        return dict(out=[x[i] for i in order], indices=order)
    if op == 'groups':
        return dict(out=[v for i in range(d['rows']) for v in (i,2*i+1)])
    if op == 'softmax':
        pairs = [softmax([i-3, 0]) for i in range(7)]
        return dict(out=[v for i in range(d['rows']) for v in pairs[i%7]])
    if op == 'train':
        e = [a-b for a, b in zip(x, d['target'])]
        dw, db = 2*sum(a*b for a, b in zip(x, e)), 2*sum(e)
        return dict(loss=[sum(v*v for v in e)], grads=[dw, db],
                    updated=[1-dw*d['lr'], -db*d['lr']])
    if op == 'layer_norm':
        return dict(out=[(v-1.5)/math.sqrt(5.25+1e-5) for v in x])
    unary = dict(add=lambda v: v+2, mul=lambda v: v*3, div=lambda v: v/2,
                 sigmoid=lambda v: 1/(1+math.exp(-v)), tanh=math.tanh,
                 relu=lambda v: max(v, 0.), exp=math.exp, sqrt=lambda v: math.sqrt(v+3),
                 affine=lambda v: 2*v+1, literal=lambda v: v+3, chain=lambda v: (v+3)**2,
                 stitch=lambda v: (v+3)*2, surface_url=lambda v: v+1, retire=lambda v: v*v+1)
    if op in unary:
        return dict(out=[unary[op](v) for v in x])
    values = dict(sum=[sum(x)], mean=[sum(x)/len(x)], argmax=[x.index(max(x))],
                  transpose=x[::4]+x[1::4]+x[2::4]+x[3::4], max_pool2d=[3, 5],
                  no_copy=x+[1], constants=[7, 11, 17, 21], half3word=[1, 2, 3, 5, 6, 7],
                  sample=[1, 0, 0, 1, 0, 1, 0, 1], private960=[0]*98304,
                  invert=[255, 127, 0, 255, 0, 255, 191, 255])
    return dict(out=values[op])


def compare(c, ref, got):
    """Compare every output including indices, guards and lengths. Never zip away a tail."""
    result = dict(bad=0, count=0, max_abs=0)
    def fail(key, at, want, seen):
        result.setdefault('first', dict(output=key, offset=at, cpu=want, observed=seen))
        result['bad'] += 1

    budgets = precise(inputs(c)['x']) if c['op'] == 'precise' else None
    for key in sorted(ref.keys() | got.keys()):
        a, b = ref.get(key, []), got.get(key, [])
        if key not in ref or key not in got or len(a) != len(b) or not a:
            fail(key, 'length', len(a), len(b))
        for i, (x, y) in enumerate(zip(a, b)):
            result['count'] += 1
            if not isinstance(x, (int, float)) or not isinstance(y, (int, float)):
                if x != y:
                    fail(key, i, x, y)
                continue
            if not math.isfinite(y) or not math.isfinite(x):
                fail(key, i, str(x), str(y))
                continue
            err = abs(y-x)
            result['max_abs'] = max(result['max_abs'], err)
            tol = 0
            if key in ('out', 'logits', 'real', 'imag', 'pixels', 'scores', 'boxes'):
                tol = c['atol'] + c['rtol']*abs(x)
            if budgets:
                tol = budgets[i][1]*2**(math.frexp(x)[1]-24)
            if err > tol or (not x and not y and math.copysign(1,x) != math.copysign(1,y)):
                fail(key, i, x, y)
    if not ref:
        fail('outputs', 0, 'nonempty', 'empty')
    return result
