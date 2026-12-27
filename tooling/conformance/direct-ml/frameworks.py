# SPDX-License-Identifier: MIT
"""Local MLX, PyTorch and llama.cpp workloads. Imported frameworks execute only in the case child."""
import array
import importlib.metadata
import math
import os
from pathlib import Path
import statistics
import time

from cases import inputs
from measure import attribute, snapshot, operation


def packed(d):
    # MLX affine quantization packs a continuous LSB-first bit stream per row.
    acc = shift = 0
    for code in d['q']:
        acc |= code << shift
        shift += d['bits']
        if shift >= 32:
            yield acc & 0xffffffff
            acc >>= 32
            shift -= 32
    assert shift == 0


def torch_case(c, backend):
    import torch as t
    import torch.nn.functional as F
    device = 'mps' if backend == 'gpu' else 'cpu'
    if device == 'mps' and not t.backends.mps.is_available():
        return dict(status='missing', error='PyTorch MPS unavailable')
    t.manual_seed(c['seed'])
    if device == 'mps':
        t.mps.synchronize()
    before = snapshot()
    d, op = inputs(c), c['op']
    def tensor(x):
        return t.tensor(x, dtype=t.float32, device=device)
    if op == 'softmax':
        a = (t.arange(d['rows']) % 7).float()-3
        y = t.softmax(t.stack((a, t.zeros_like(a)), dim=1).to(device), dim=1)
    elif op == 'train':
        w, b = (t.nn.Parameter(tensor([d[key]])) for key in ('weight', 'bias'))
        optimizer = t.optim.SGD([w, b], lr=d['lr'])
        optimizer.zero_grad()
        loss = ((tensor(d['x'])*w+b-tensor(d['target']))**2).sum()
        loss.backward()
        grad = t.cat((w.grad, b.grad))
        optimizer.step()
        y = dict(loss=loss, grads=grad, updated=t.cat((w, b)))
    elif op == 'conv2d':
        src = tensor([d['guards'][0], *d['x'], d['guards'][1]])
        y = dict(out=F.conv2d(src[1:-1].reshape(1,1,3,4), tensor(d['w']).reshape(1,1,3,3),
                              padding=1), guards=t.stack((src[0], src[-1])))
    else:
        x = tensor(d['x'])
        y = dict(add=lambda: x+2, mul=lambda: x*3, div=lambda: x/2, relu=lambda: t.relu(x),
                 sigmoid=lambda: t.sigmoid(x), tanh=lambda: t.tanh(x), exp=lambda: t.exp(x),
                 sqrt=lambda: t.sqrt(x+3), sum=lambda: x.sum(), mean=lambda: x.mean(),
                 argmax=lambda: t.argmax(x), transpose=lambda: x.view(2,4).t().contiguous(),
                 matmul=lambda: x.view(2,32) @ tensor(d['w']).view(32,3),
                 max_pool2d=lambda: F.max_pool2d(x.view(1,1,2,4), 2),
                 layer_norm=lambda: F.layer_norm(x, (8,)))[op]()
    if not isinstance(y, dict):
        y = dict(out=y)
    if device == 'mps':
        t.mps.synchronize()
    if any(v.device.type != device for v in y.values()):
        return dict(status='backend_mismatch')
    result=operation(dict(status='pass',selected=device,version=t.__version__),backend,before)
    result['shapes']={k:list(v.shape) for k,v in y.items()}
    result['dtypes']={k:str(v.dtype) for k,v in y.items()}
    result['outputs']={k:v.detach().cpu().reshape(-1).tolist() for k,v in y.items()}
    return result


def mlx_case(c, backend):
    import mlx.core as mx
    mx.set_default_device(mx.gpu if backend == 'gpu' else mx.cpu)
    mx.random.seed(c['seed'])
    d, op = inputs(c), c['op']
    mx.synchronize()
    before = snapshot()
    def a(v):
        return mx.array(v, dtype=mx.float32)
    if op == 'conv2d':
        src = a([d['guards'][0], *d['x'], d['guards'][1]])
        y = dict(out=mx.conv2d(src[1:-1].reshape(1,3,4,1), a(d['w']).reshape(1,3,3,1), padding=1),
                 guards=mx.stack([src[0], src[-1]]))
    elif op == 'extrema':
        x = a(d['x'])
        y = dict(imin=mx.argmin(x), imax=mx.argmax(x), total=mx.sum(x))
    elif op == 'complex64':
        def matrix(key):
            v = a(d[key])
            return (v[::2]+1j*v[1::2]).reshape(2,2)
        z = matrix('a') @ matrix('b')
        y = dict(real=mx.real(z), imag=mx.imag(z))
    elif op == 'gradient':
        y = mx.stack([mx.power(a(3), a(1)), mx.grad(lambda x: mx.power(x, 2))(a(6))])
    elif op == 'bf16':
        y = a(d['x']).astype(mx.bfloat16).astype(mx.float32)
    elif op == 'private_mm':
        y = a(d['x']).reshape(2,32) @ a(d['w']).reshape(32,3)
    elif op in ('qmm6', 'qmv4'):
        weights = mx.array(list(packed(d)), dtype=mx.uint32).reshape(d['n'],-1)
        dtype = mx.bfloat16 if op == 'qmv4' else mx.float32
        y = mx.quantized_matmul(a(d['x']).astype(dtype).reshape(d['m'],64), weights,
                                a(d['scales']).astype(dtype).reshape(d['n'],1),
                                a(d['biases']).astype(dtype).reshape(d['n'],1),
                                transpose=True, group_size=64, bits=d['bits']).astype(mx.float32)
    elif op == 'attention':
        q, k, v = (a(d[key]).reshape(1,1,-1,2) for key in ('q','k','v'))
        y = mx.fast.scaled_dot_product_attention(q, k, v, scale=.5)
    else:
        raise ValueError(op)
    if not isinstance(y, dict):
        y = dict(out=y)
    mx.eval(*y.values())
    mx.synchronize()
    result=operation(dict(status='pass',selected=str(mx.default_device()),
                          version=importlib.metadata.version('mlx')),backend,before)
    result['shapes']={k:list(v.shape) for k,v in y.items()}
    result['dtypes']={k:str(v.dtype) for k,v in y.items()}
    result['outputs']={k:v.reshape(-1).tolist() for k,v in y.items()}
    return result


def score(samples, units):
    ordered = sorted(samples)
    return dict(samples_ns=samples, median_ns=statistics.median(samples),
                p05_ns=ordered[math.ceil(.05*len(samples))-1],
                p95_ns=ordered[math.ceil(.95*len(samples))-1],
                rate=units*len(samples)*1e9/sum(samples))


def compare_file(a, b, atol, rtol):
    from cases import compare
    result = dict(bad=0, count=0, max_abs=0)
    if not a.stat().st_size or a.stat().st_size != b.stat().st_size or a.stat().st_size%4:
        return dict(result, bad=1, error='missing or truncated FP32 data')
    with a.open('rb') as left, b.open('rb') as right:
        for chunk in iter(lambda: left.read(1024*1024), b''):
            x, y = array.array('f',chunk), array.array('f',right.read(len(chunk)))
            diff = compare(dict(atol=atol, rtol=rtol, op='binary'), {'out':x}, {'out':y})
            if diff['bad'] and 'first' not in result:
                diff['first']['offset'] += result['count']
                result['first'] = diff['first']
            result['count'] += diff['count']
            result['bad'] += diff['bad']
            result['max_abs'] = max(result['max_abs'], diff['max_abs'])
    return result


def generate(step, prompt, count, after_prefill=None):
    """Consume prompt once. Charge each generated token's synchronized forward pass to decode."""
    start = time.monotonic_ns()
    logits = step(prompt)
    prefill = time.monotonic_ns()-start
    if after_prefill:
        after_prefill()
    samples, tokens = [], []
    first = time.monotonic_ns()
    for _ in range(count):
        token = int(logits.argmax()) if hasattr(logits, 'argmax') else max(range(len(logits)), key=logits.__getitem__)
        tokens.append(token)
        logits = step([token])
        now = time.monotonic_ns()
        samples.append(now-first)
        first = now
    return tokens, dict(prefill_ns=prefill, decode_ns=samples)


def gemm(c, backend, plan, path):
    import mlx.core as mx
    import numpy as np
    mx.set_default_device(mx.gpu if backend == 'gpu' else mx.cpu)
    n = c['params']['n']
    mx.random.seed(c['seed'])
    # Small integral FP32 inputs keep the entire dot exact in either order.
    rng = np.random.default_rng(c['seed'])
    x, y = (mx.array(rng.integers(-4, 5, size=(n,n)).astype('float32')) for _ in range(2))
    mx.eval(x, y)
    mx.synchronize()
    times = []
    before = snapshot()
    with path.open('wb') as file:
        for _ in range(plan['samples']+1):
            start = time.monotonic_ns()
            z = x @ y
            mx.eval(z)
            mx.synchronize()
            times.append(time.monotonic_ns()-start)
            np.asarray(z).tofile(file)
    result=dict(status='pass', selected=str(mx.default_device()), version=importlib.metadata.version('mlx'),
                warmup_ns=times[0], timing=score(times[1:], 2*n**3/1e9), units='GFLOPS',
                outputs=dict(shape=[n,n], products=[len(times)]))
    return operation(result,backend,before)


def decode(c, backend, plan, path):
    import numpy as np
    spec = plan['models'][c['framework']]
    model_path = Path(spec['path']).resolve(strict=True)
    prompt, count = spec['prompt_ids'], spec['tokens']
    if c['framework'] == 'mlx-lm':
        import mlx.core as mx
        from mlx_lm.utils import load_model
        from mlx_lm.models.cache import make_prompt_cache
        mx.set_default_device(mx.gpu if backend == 'gpu' else mx.cpu)
        mx.random.seed(c['seed'])
        model, config = load_model(model_path)
        identity = dict(architecture=config.get('model_type'), quantization=config.get('quantization'),
                        selected=str(mx.default_device()), version=importlib.metadata.version('mlx-lm'))
        def reset():
            cache = make_prompt_cache(model)
            def step(ids):
                y = model(mx.array([ids]), cache=cache)[0,-1,:].astype(mx.float32)
                mx.eval(y)
                mx.synchronize()
                return np.asarray(y)
            return step
    else:
        from llama_cpp import Llama
        model = Llama(model_path=str(model_path), seed=c['seed'], n_gpu_layers=-1 if backend=='gpu' else 0,
                      n_ctx=len(prompt)+count, logits_all=False, offload_kqv=backend=='gpu', verbose=False)
        identity = dict(architecture=model.metadata.get('general.architecture'),
                        quantization=model.metadata.get('general.file_type'),
                        selected='Metal offload' if backend=='gpu' else 'cpu',
                        version=importlib.metadata.version('llama-cpp-python'))
        def reset():
            model.reset()
            def step(ids):
                model.eval(ids)
                return np.ctypeslib.as_array(model._ctx.get_logits(), shape=(model.n_vocab(),))
            return step
    step = reset()
    start = time.monotonic_ns()
    step(prompt)
    warmup = time.monotonic_ns()-start
    step = reset()
    final = []
    def sync(ids):
        final[:] = [step(ids)]
        return final[0]
    before = snapshot()
    marks = []
    tokens, times = generate(sync, prompt, count, lambda: marks.append(snapshot()))
    after = snapshot()
    prefill, first = attribute(before, marks[0], os.getpid(), backend)
    decode_status, evidence = attribute(marks[0], after, os.getpid(), backend)
    observation = prefill if prefill!='pass' else decode_status
    np.asarray(final[0], dtype='float32').tofile(path)
    return dict(status=observation, prefill_evidence=first, decode_evidence=evidence, **identity,
                model=spec['model'], declared_quantization=spec['quantization'], token_count=count,
                prompt_ids=prompt, sampling='greedy, fixed length',
                prefill_ns=times['prefill_ns'], warmup_ns=warmup,
                timing=score(times['decode_ns'],1), units='generated tokens/s',
                outputs=dict(tokens=tokens, vocabulary=[len(final[0])]))
