#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the model.mil route (anemil.c, anehwx.c): one synthetic model per operation against values computed
here in plain Python, the cut at the compiled program's tensors, and the refusals. ASan + UBSan build."""
import itertools
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hostbuild  # noqa: E402

TYPES = {"uint8": (3, 1), "fp16": (5, 2), "fp32": (6, 4)}

# Optional real artifact: the tablet's extracted compiled file of the orientation model, and the Mac's copy of its
# model.mil (another OS build). Used when present; the repository holds no Apple bytes.
ARTIFACT = Path(os.environ.get("ANEHELPER_ARTIFACT_DIR") or Path.home() / "scratch/npu-lane-1222/r9-aside-1224/x/proof-r9-aside-1.done-20261224-085044")
ORIENT = Path("/System/Library/PrivateFrameworks/TextRecognition.framework/Resources/cr_orientation_model_v1_e5.mlmodelc.bundle")
_HWX = sorted(ARTIFACT.glob("_Library_Caches_com.apple.aned.r9-made/26C5035r/ModelAssetsCache/ane_sweep-*/3AD81B40*/*/model.hwx"))
HWX_3AD = _HWX[0] if _HWX and (ORIENT / "model.mil").is_file() else None
TEXTDET = Path("/System/Library/PrivateFrameworks/TextRecognition.framework/Resources/cr_td_model_v3_e5.mlmodelc.bundle")
_HWX24 = sorted(ARTIFACT.glob("_Library_Caches_com.apple.aned.r9-made/26C5035r/ModelAssetsCache/ane_sweep-*/24FEE74A*/*/model.hwx"))
HWX_24F = _HWX24[0] if _HWX24 and (TEXTDET / "model.mil").is_file() else None


def descriptor(name, shape, output, dtype="fp16", interleave=1, procedure="main", row=None):
    """One external tensor of a compiled program, as the reader's notes describe it."""
    n, c, h, w = [1] * (4 - len(shape)) + list(shape)
    code, size = TYPES[dtype]
    row = row or (w * interleave * size + 63) // 64 * 64
    plane = row * h
    strings = procedure.encode() + b"\0" + name.encode() + b"\0"
    size_all = (0x88 + len(strings) + 7) // 8 * 8
    b = struct.pack("<10I", 4, size_all, 3, 0, 3, 2 if output else 1, 0x88, 0, 0x88 + len(procedure) + 1, code)
    b += struct.pack("<5I", n, c, h, w, 1) + b"\0" * 20
    b = b[:0x3c].ljust(0x50, b"\0") + struct.pack("<4Q", plane * (c // interleave), plane, row, interleave * size)
    b += struct.pack("<QII", plane * (c // interleave) * n, interleave, 0) + struct.pack("<Q", plane * (c // interleave) * n)
    return (b.ljust(0x88, b"\0") + strings).ljust(size_all, b"\0")


def program(descriptors, subtype=9):
    extra = struct.pack("<4I", 2, 16, 0, 0)                 # a command of another kind in front
    body = extra + b"".join(descriptors)
    return struct.pack("<8I", 0xBEEFFACE, 0x80, subtype, 2, 1 + len(descriptors), len(body), 0, 0) + body


class Weights:
    KINDS = {"fp16": (1, "e"), "fp32": (2, "f"), "uint8": (3, "B"), "int8": (4, "b"), "int32": (14, "i")}

    def __init__(self):
        self.data = bytearray(struct.pack("<II", 0, 2).ljust(64, b"\0"))

    def add(self, kind, values):
        code, fmt = self.KINDS[kind]
        raw = struct.pack("<%d%s" % (len(values), fmt), *values)
        at = len(self.data)
        self.data += struct.pack("<IIQQ", 0xDEADBEEF, code, len(raw), at + 64).ljust(64, b"\0") + raw
        self.data += b"\0" * (-len(self.data) % 64)
        return at


def ints(*v):
    return "tensor<int32, [%d]>([%s])" % (len(v), ", ".join(map(str, v)))


def bools(*v):
    return "tensor<bool, [%d]>([%s])" % (len(v), ", ".join("true" if x else "false" for x in v))


def blob(kind, shape, at):
    return 'tensor<%s, %s>(BLOBFILE(path = string("@model_path/weights/weight.bin"), offset = uint64(%d)))' % (kind, list(shape), at)


def tensor(shape, name, kind="fp16"):
    return "tensor<%s, %s> %s" % (kind, list(shape), name)


def model(inputs, body, version="1.3"):
    """inputs: declarations; body: statements without the closing semicolon."""
    return ("program(%s)\n[buildInfo = dict<string, string>({{\"a>b\", \"1)\"}})]\n{\n    func main<ios17>(%s) {\n%s        } -> (y);\n}\n"
            % (version, ", ".join(inputs), "".join("            %s;\n" % s for s in body)))


def flex_attr(keys, default):
    """FlexibleShapeInformation: keys maps a configuration to {tensor: shape}; default likewise."""
    shapes = lambda d: "{" + ", ".join('{"%s", [%s]}' % (k, ", ".join(map(str, v))) for k, v in d.items()) + "}"  # noqa: E731
    enum = "{" + ", ".join('{"%s", %s}' % (k, shapes(v)) for k, v in keys.items()) + "}"
    typ = ("tuple<tuple<tensor<string, []>, dict<tensor<string, []>, tensor<int32, [?]>>>, "
           "tuple<tensor<string, []>, dict<tensor<string, []>, dict<tensor<string, []>, tensor<int32, [?]>>>>>")
    return "FlexibleShapeInformation = %s(((\"DefaultShapes\", %s), (\"EnumeratedShapes\", %s)))" % (typ, shapes(default), enum)


def flex_model(widths=(8, 16), extra="helper", first="mul(x = x, y = fp16(0x1p+1))"):
    """A model.mil with two functions: main (x doubled, or what first does, flexible width ? with EnumeratedShapes widths) and, before it,
    extra (x + 1). A compiled procedure main_ane_<w> selects main with configuration <w>; extra_ane selects extra."""
    decl = "tensor<fp16, [1, 2, 4, ?]> x"
    keys = {str(w): {"x": [1, 2, 4, w]} for w in widths}
    parts = []
    if extra:
        fixed = "tensor<fp16, [1, 2, 4, %d]> x" % min(widths)
        parts.append("    func %s<ios18>(%s) {\n        tensor<fp16, [1, 2, 4, %d]> y = add(x = x, y = fp16(0x1p+0))[name = string(\"y\")];\n"
                     "    } -> (y);\n" % (extra, fixed, min(widths)))
    parts.append("    func main<ios18>(%s) [%s] {\n"
                 "        tensor<fp16, [1, 2, 4, ?]> a = %s[name = string(\"a\")];\n"
                 "        tensor<fp16, [2, ?, 4]> b = reshape(shape = tensor<int32, [3]>([2, -1, 4]), x = a)[name = string(\"b\")];\n"
                 "        tensor<fp16, [1, 2, 4, ?]> y = reshape(shape = tensor<int32, [4]>([1, 2, 4, -1]), x = b)[name = string(\"y\")];\n"
                 "    } -> (y);\n" % (decl, flex_attr(keys, {"x": [1, 2, 4, min(widths)]}), first))
    return "program(1.2)\n{\n" + "".join(parts) + "}\n"


def count(shape):
    return math.prod(shape)


def cells(shape):
    return itertools.product(*map(range, shape))


class Array:
    """A row-major tensor; a cell outside is not an error for get()."""

    def __init__(self, shape, values=None):
        self.shape, self.v = tuple(shape), list(values) if values is not None else [0.0] * count(shape)
        assert len(self.v) == count(shape)

    def at(self, cell):
        i = 0
        for k, n in zip(cell, self.shape):
            i = i * n + k
        return i

    def __getitem__(self, cell):
        return self.v[self.at(cell)]

    def get(self, cell, outside=0.0):
        return self[cell] if all(0 <= k < n for k, n in zip(cell, self.shape)) else outside

    @classmethod
    def of(cls, shape, f):
        return cls(shape, [f(c) for c in cells(shape)])


def ramp(shape, step=0.25, start=None):
    n = count(shape)
    start = -n * step / 2 if start is None else start
    return Array(shape, [start + step * ((i * 7) % n) for i in range(n)])


def small(shape):       # weights: exact in float16
    return Array(shape, [((i * 5) % 11 - 5) / 4 for i in range(count(shape))])


class Mil(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.table, cls.exe = str(Path(cls.tmp.name) / "anehwx_table"), str(Path(cls.tmp.name) / "anegraph_run")
        hostbuild.build(cls.table, ("tests/anehwx_table.c",) + hostbuild.GRAPH)
        hostbuild.build(cls.exe, ("tests/anegraph_run.c",) + hostbuild.EXECUTOR)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def entry(self, text, descriptors, weights=None):
        """A model folder and the store's table for it; returns the entry's folder, or the reader's refusal."""
        d = Path(tempfile.mkdtemp(dir=self.tmp.name))
        bundle = d / "m.mlmodelc"
        (bundle / "weights").mkdir(parents=True)
        (bundle / "model.mil").write_text(text)
        if weights is not None:
            (bundle / "weights" / "weight.bin").write_bytes(bytes(weights.data))
        (d / "model.hwx").write_bytes(descriptors if isinstance(descriptors, bytes) else program(descriptors))
        r = subprocess.run([self.table, str(d / "model.hwx"), str(bundle / "model.mil"), str(d / "mil-source")], capture_output=True, text=True)
        return d, r

    def execute(self, d, inputs):
        files = []
        for i, x in enumerate(inputs):
            files.append(str(d / ("in%d.f32" % i)))
            Path(files[-1]).write_bytes(struct.pack("<%df" % len(x.v), *x.v))
        return subprocess.run([self.exe, str(d), str(d), "--fp32"] + files, capture_output=True, text=True)

    def serve(self, text, inputs, outputs, weights=None, procedure=None, **port):
        """inputs: name -> Array; outputs: name -> shape. The output arrays, or the refusal's text."""
        proc = procedure or "main"
        ports = [descriptor(n, a.shape, False, procedure=proc, **port) for n, a in inputs.items()] + [descriptor(n + "@output", s, True, procedure=proc) for n, s in outputs.items()]
        d, r = self.entry(text, ports, weights)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = self.execute(d, list(inputs.values()))
        if r.returncode:
            self.assertEqual(r.returncode, 1, r.stderr)
            self.assertNotIn("Sanitizer", r.stderr)
            return r.stderr.strip()
        out = []
        for i, s in enumerate(outputs.values()):
            raw = (d / ("%d.f32" % i)).read_bytes()
            out.append(Array(s, struct.unpack("<%df" % (len(raw) // 4), raw)))
        return out

    def setUp(self):
        self.pool, self.pending = ThreadPoolExecutor(6), []

    def tearDown(self):
        self.pool.shutdown()
        for p in self.pending:
            p.result()

    def check(self, *args, **kw):
        """compare() on a worker thread (a case is mostly the start of two processes); tearDown reports its failure."""
        self.pending.append(self.pool.submit(self.compare, *args, **kw))

    def compare(self, op, inputs, want, before=(), weights=None, rel=1e-5):
        """One statement 'y = op' over the named inputs."""
        text = model([tensor(a.shape, n) for n, a in inputs.items()], list(before) + [tensor(want.shape, "y") + " = " + op + '[name = string("y")]'])
        got = self.serve(text, inputs, {"y": want.shape}, weights)
        self.assertIsInstance(got, list, "%s: %s" % (op, got))
        for i, (a, b) in enumerate(zip(got[0].v, want.v)):
            self.assertLessEqual(abs(a - b), rel * max(1.0, abs(b)), "%s: element %d is %r, expected %r" % (op[:120], i, a, b))

    # ---- one model per operation

    def convolve(self, x, w, bias, stride=(1, 1), dilation=(1, 1), pad=(0, 0, 0, 0), groups=1):
        n, c, h, wd = x.shape
        co, cg, kh, kw = w.shape
        oh = (h + pad[0] + pad[1] - (kh - 1) * dilation[0] - 1) // stride[0] + 1
        ow = (wd + pad[2] + pad[3] - (kw - 1) * dilation[1] - 1) // stride[1] + 1

        def one(cell):
            b, o, i, j = cell
            g = o // (co // groups)
            return bias[o] + sum(w[(o, k, r, s)] * x.get((b, g * cg + k, i * stride[0] + r * dilation[0] - pad[0], j * stride[1] + s * dilation[1] - pad[2]))
                                 for k in range(cg) for r in range(kh) for s in range(kw))
        return Array.of((n, co, oh, ow), one)

    def test_conv(self):
        cases = [((1, 2, 5, 6), (3, 2, 3, 3), dict(pad=(1, 1, 1, 1))), ((1, 4, 6, 7), (4, 1, 3, 2), dict(groups=4, stride=(2, 1), pad=(0, 1, 2, 0))),
                 ((1, 4, 7, 7), (6, 2, 3, 3), dict(groups=2, dilation=(2, 2), pad=(2, 2, 1, 1))), ((2, 2, 4, 5), (3, 2, 2, 2), dict()),
                 ((3, 2, 5, 5), (2, 1, 3, 3), dict(groups=2))]
        for shape, kernel, kw in cases:
            for has_bias in (False, True):
                x, w, f = ramp(shape), small(kernel), Weights()
                bias = small((kernel[0],)).v if has_bias else [0.0] * kernel[0]
                op = ("conv(dilations = %s, groups = int32(%d), pad = %s, pad_type = string(\"custom\"), strides = %s, weight = %s, %sx = x)" % (
                    ints(*kw.get("dilation", (1, 1))), kw.get("groups", 1), ints(*kw.get("pad", (0,) * 4)), ints(*kw.get("stride", (1, 1))),
                    blob("fp16", kernel, f.add("fp16", w.v)), "bias = %s, " % blob("fp16", kernel[:1], f.add("fp16", bias)) if has_bias else ""))
                self.check(op, {"x": x}, self.convolve(x, w, bias, **kw), weights=f)

    def test_conv_same_padding_and_one_dimension(self):
        x, w, f = ramp((1, 1, 6, 7)), small((1, 1, 2, 3)), Weights()
        at = f.add("fp32", w.v)
        for kind, pad in (("same", (0, 0, 1, 1)), ("same_lower", (0, 0, 1, 1))):      # stride 2: rows need none, columns one each side
            self.check('conv(pad_type = string("%s"), strides = %s, weight = %s, x = x)' % (kind, ints(2, 2), blob("fp32", w.shape, at)), {"x": x},
                       self.convolve(x, w, [0.0], stride=(2, 2), pad=pad), weights=f)
        x5 = ramp((1, 1, 5, 7))
        for kind, pad in (("same", (0, 1, 1, 1)), ("same_lower", (1, 0, 1, 1))):      # an odd amount: the extra row's side differs
            self.check('conv(pad_type = string("%s"), strides = %s, weight = %s, x = x)' % (kind, ints(2, 2), blob("fp32", w.shape, at)), {"x": x5},
                       self.convolve(x5, w, [0.0], stride=(2, 2), pad=pad), weights=f)
        x, w, f = ramp((1, 2, 9)), small((3, 2, 3)), Weights()
        want = self.convolve(Array((1, 2, 1, 9), x.v), Array((3, 2, 1, 3), w.v), [0.0] * 3, stride=(1, 2), pad=(0, 0, 1, 0))
        self.check('conv(pad = %s, pad_type = string("custom"), strides = %s, weight = %s, x = x)' % (ints(1, 0), ints(2), blob("fp16", w.shape, f.add("fp16", w.v))),
                   {"x": x}, Array((1, 3, want.shape[3]), want.v), weights=f)

    def test_linear(self):
        w, b = small((4, 3)), [0.5, -1.0, 2.0, 0.25]
        for shape in ((1, 3), (5, 3), (2, 5, 3)):
            for has_bias in (False, True):
                f, x = Weights(), ramp(shape)
                want = Array.of(shape[:-1] + (4,), lambda c: sum(w[(c[-1], k)] * x[c[:-1] + (k,)] for k in range(3)) + (b[c[-1]] if has_bias else 0))
                self.check("linear(%sweight = %s, x = x)" % ("bias = %s, " % blob("fp16", (4,), f.add("fp16", b)) if has_bias else "", blob("fp16", (4, 3), f.add("fp16", w.v))),
                           {"x": x}, want, weights=f)

    def test_matmul(self):
        for tx, ty in itertools.product((False, True), repeat=2):
            for bx, by in (((), ()), ((1, 2), (1, 2)), ((2,), ()), ((1,), (3,))):
                a, b = ramp(bx + ((3, 4) if tx else (4, 3)), 0.125), ramp(by + ((5, 3) if ty else (3, 5)), 0.125)
                batch = max(bx, by, key=lambda s: (len(s), count(s)))

                def one(c, a=a, b=b, bx=bx, by=by):
                    i, j, lead = c[-2], c[-1], c[:-2]
                    la = tuple(0 if n == 1 else k for k, n in zip(lead[len(lead) - len(bx):], bx))
                    lb = tuple(0 if n == 1 else k for k, n in zip(lead[len(lead) - len(by):], by))
                    return sum(a[la + ((k, i) if tx else (i, k))] * b[lb + ((j, k) if ty else (k, j))] for k in range(3))
                self.check("matmul(transpose_x = bool(%s), transpose_y = bool(%s), x = a, y = b)" % (str(tx).lower(), str(ty).lower()),
                           {"a": a, "b": b}, Array.of(batch + (4, 5), one))

    def test_einsum(self):
        a, b = ramp((1, 3, 2, 4), 0.125), ramp((1, 4, 2, 5), 0.125)
        self.check('einsum(equation = string("bkhc,bchq->bkhq"), values = (a, b))', {"a": a, "b": b},
                   Array.of((1, 3, 2, 5), lambda c: sum(a[(0, c[1], c[2], k)] * b[(0, k, c[2], c[3])] for k in range(4))))
        a, b = ramp((2, 3, 4), 0.125), ramp((4, 5, 2), 0.125)
        self.check('einsum(equation = string("bij,jkb->kbi"), values = (a, b))', {"a": a, "b": b},
                   Array.of((5, 2, 3), lambda c: sum(a[(c[1], c[2], k)] * b[(k, c[0], c[1])] for k in range(4))))

    def test_elementwise(self):
        ops = {"add": lambda p, q: p + q, "sub": lambda p, q: p - q, "mul": lambda p, q: p * q, "maximum": max, "minimum": min, "real_div": lambda p, q: p / q}
        shapes = [((1, 2, 3, 4), (1, 2, 3, 4)), ((1, 2, 3, 4), (1, 2, 1, 1)), ((1, 2, 3, 4), (4,)), ((1, 2, 1, 4), (1, 1, 3, 1)), ((3, 1), (1, 2, 3, 4)),
                  ((2, 1, 3, 1), (2, 4, 3, 5))]
        for name, f in ops.items():
            for sa, sb in shapes:
                a, b = ramp(sa), ramp(sb, 0.5, 0.5)
                n = max(len(sa), len(sb))
                pa, pb = Array((1,) * (n - len(sa)) + sa, a.v), Array((1,) * (n - len(sb)) + sb, b.v)
                out = tuple(max(p, q) for p, q in zip(pa.shape, pb.shape))
                if len(set(1 if p == 1 else 2 if q == 1 else 0 for p, q in zip(pa.shape, pb.shape) if p != q)) > 1 and out == (2, 4, 3, 5):
                    continue
                pick = lambda t, c: t[tuple(0 if n == 1 else k for k, n in zip(c, t.shape))]  # noqa: E731
                want = Array.of(out, lambda c: f(pick(pa, c), pick(pb, c)))
                got = "%s(x = a, y = b)" % name
                if out == (2, 4, 3, 5):       # four runs of dimensions: refused, not computed wrongly
                    r = self.serve(model([tensor(sa, "a"), tensor(sb, "b")], [tensor(out, "y") + " = " + got]), {"a": a, "b": b}, {"y": out})
                    self.assertIn("broadcast over more than three groups", r)
                else:
                    self.check(got, {"a": a, "b": b}, want)
            for form in ("%s(x = a, y = c)", "%s(x = c, y = a)"):          # a number, on either side
                a = ramp((1, 2, 3, 2), 0.25, 0.25)
                want = Array(a.shape, [f(v, 1.5) if form.startswith("%s(x = a") else f(1.5, v) for v in a.v])
                self.check(form % name, {"a": a}, want, before=["fp16 c = const()[name = string(\"c\"), val = fp16(0x1.8p+0)]"])

    def test_constant_operand_per_channel(self):
        a = ramp((1, 3, 2, 2))
        k = [1.0, -2.0, 0.5]
        self.check("mul(x = a, y = tensor<fp16, [1, 3, 1, 1]>([[[[1.0]], [[-0x1p+1]], [[5e-1]]]]))", {"a": a}, Array.of(a.shape, lambda c: a[c] * k[c[1]]))

    def test_neurons(self):
        x = ramp((1, 2, 3, 4), 0.5)
        sig = lambda v: 1 / (1 + math.exp(-v))  # noqa: E731
        for op, f in (("relu(x = x)", lambda v: max(v, 0)), ("relu6(x = x)", lambda v: min(max(v, 0), 6)), ("sigmoid(x = x)", sig), ("tanh(x = x)", math.tanh),
                      ("silu(x = x)", lambda v: v * sig(v)), ("square(x = x)", lambda v: v * v), ("identity(x = x)", lambda v: v),
                      ("clip(alpha = fp16(-0x1p+0), beta = fp16(0x1.4p+1), x = x)", lambda v: min(max(v, -1), 2.5))):
            self.check(op, {"x": x}, Array(x.shape, map(f, x.v)))

    def test_pools(self):
        x = ramp((1, 2, 5, 7))
        for kind, k, s, pad, exclude, ceil in (("max", (2, 3), (2, 2), (0, 1, 1, 1), False, False), ("avg", (3, 3), (2, 2), (1, 1, 1, 1), False, False),
                                               ("avg", (3, 3), (2, 2), (1, 1, 1, 1), True, False), ("max", (2, 2), (2, 2), (0, 0, 0, 0), False, True),
                                               ("avg", (2, 2), (2, 2), (0, 0, 0, 0), True, True), ("avg", (5, 7), (1, 1), (0, 0, 0, 0), False, False)):
            size = []
            for i, n in enumerate(x.shape[2:]):
                room = n + pad[2 * i] + pad[2 * i + 1] - k[i]
                size.append((-(-room // s[i]) if ceil else room // s[i]) + 1)

            def one(c, k=k, s=s, pad=pad, exclude=exclude, kind=kind):
                v = [x[(0, c[1], i, j)] for i in range(c[2] * s[0] - pad[0], c[2] * s[0] - pad[0] + k[0]) for j in range(c[3] * s[1] - pad[2], c[3] * s[1] - pad[2] + k[1])
                     if 0 <= i < 5 and 0 <= j < 7]
                return max(v) if kind == "max" else sum(v) / (len(v) if exclude else k[0] * k[1])
            self.check('%s_pool(ceil_mode = bool(%s), %skernel_sizes = %s, pad = %s, pad_type = string("custom"), strides = %s, x = x)' % (
                kind, str(ceil).lower(), "exclude_padding_from_average = bool(%s), " % str(exclude).lower() if kind == "avg" else "", ints(*k), ints(*pad), ints(*s)),
                {"x": x}, Array.of((1, 2) + tuple(size), one))

    def test_reductions(self):
        x = ramp((2, 3, 4, 5))
        for name, f in (("reduce_mean", lambda v: sum(v) / len(v)), ("reduce_sum", sum), ("reduce_max", max)):
            for axes in ((2, 3), (1,), (-1,), (0, 2), (0, 1, 2, 3)):
                real = {a % 4 for a in axes}
                for keep in (True, False):
                    full = tuple(1 if i in real else n for i, n in enumerate(x.shape))
                    want = Array.of(full, lambda c: f([x[tuple(r if i in real else c[i] for i, r in enumerate(q))] for q in cells([n if i in real else 1 for i, n in enumerate(x.shape)])]))
                    shape = full if keep else tuple(n for i, n in enumerate(x.shape) if i not in real)
                    if shape:
                        self.check("%s(axes = %s, keep_dims = bool(%s), x = x)" % (name, ints(*axes), str(keep).lower()), {"x": x}, Array(shape, want.v))

    def test_concat_split_slice_tile(self):
        a, b = ramp((1, 2, 3, 4)), ramp((1, 2, 3, 4), 0.5)
        for axis in (0, 1, 2, 3, -1):
            k = axis % 4
            shape = tuple(2 * n if i == k else n for i, n in enumerate(a.shape))
            cut = lambda c: (a if c[k] < a.shape[k] else b)[tuple(v % a.shape[k] if i == k else v for i, v in enumerate(c))]  # noqa: E731
            self.check("concat(axis = int32(%d), interleave = bool(false), values = (a, b))" % axis, {"a": a, "b": b}, Array.of(shape, cut))
        x = ramp((1, 4, 3, 6))
        self.check("slice_by_index(begin = %s, end = %s, end_mask = %s, x = x)" % (ints(0, 1, 0, -4), ints(0, 3, 2, 0), bools(1, 0, 0, 1)), {"x": x},
                   Array.of((1, 2, 2, 4), lambda c: x[(0, c[1] + 1, c[2], c[3] + 2)]))
        self.check("slice_by_index(begin = %s, end = %s, begin_mask = %s, end_mask = %s, squeeze_mask = %s, x = x)" % (
            ints(0, 2, 0, 0), ints(0, 0, 0, 0), bools(1, 0, 1, 1), bools(1, 0, 1, 1), bools(0, 1, 0, 0)), {"x": x}, Array.of((1, 3, 6), lambda c: x[(0, 2) + c[1:]]))
        self.check("slice_by_size(begin = %s, size = %s, x = x)" % (ints(0, 1, 1, 0), ints(1, 2, -1, 6)), {"x": x}, Array.of((1, 2, 2, 6), lambda c: x[(0, c[1] + 1, c[2] + 1, c[3])]))
        self.check("tile(reps = %s, x = a)" % ints(1, 3, 1, 2), {"a": a}, Array.of((1, 6, 3, 8), lambda c: a[(0, c[1] % 2, c[2], c[3] % 4)]))
        body = ["%s, %s = split(axis = int32(1), split_sizes = %s, x = x)" % (tensor((1, 1, 3, 6), "p"), tensor((1, 3, 3, 6), "y"), ints(1, 3))]
        got = self.serve(model([tensor(x.shape, "x")], body), {"x": x}, {"p": (1, 1, 3, 6), "y": (1, 3, 3, 6)})
        self.assertEqual([g.v for g in got], [x.v[:18], x.v[18:]])

    def test_shapes(self):
        x = ramp((1, 2, 3, 4))
        self.check("reshape(shape = %s, x = x)" % ints(2, -1), {"x": x}, Array((2, 12), x.v))
        self.check("squeeze(x = x)", {"x": x}, Array((2, 3, 4), x.v))
        self.check("expand_dims(axes = %s, x = q)" % ints(0, 2), {"x": x}, Array((1, 6, 1, 4), x.v), before=["%s = reshape(shape = %s, x = x)" % (tensor((6, 4), "q"), ints(6, 4))])

    def test_transpose(self):
        for shape in ((1, 2, 3, 4), (2, 3, 4, 5)):
            x = ramp(shape)
            for perm in itertools.permutations(range(4)):
                self.check("transpose(perm = %s, x = x)" % ints(*perm), {"x": x},
                           Array.of([shape[p] for p in perm], lambda c: x[tuple(c[perm.index(i)] for i in range(4))]))
        x = ramp((2, 12))           # more dimensions than a tensor of the compiled program has
        self.check("reshape(shape = %s, x = t)" % ints(24, 1), {"x": x},
                   Array((24, 1), Array.of((2, 1, 2, 3, 2), lambda c: Array((2, 2, 3, 2, 1), x.v)[(c[4], c[2], c[3], c[0], c[1])]).v),
                   before=["%s = reshape(shape = %s, x = x)" % (tensor((2, 2, 3, 2, 1), "r"), ints(2, 2, 3, 2, 1)),
                           "%s = transpose(perm = %s, x = r)" % (tensor((2, 1, 2, 3, 2), "t"), ints(3, 4, 1, 2, 0))])

    def test_pad(self):
        x = ramp((1, 2, 4, 5))
        for mode in ("constant", "replicate", "reflect"):
            def index(i, n, mode=mode):
                if 0 <= i < n or mode == "constant":
                    return i
                return min(max(i, 0), n - 1) if mode == "replicate" else -i if i < 0 else 2 * (n - 1) - i
            self.check('pad(constant_val = fp16(0x1.8p+0), mode = string("%s"), pad = %s, x = x)' % (mode, ints(1, 2, 3, 0)), {"x": x},
                       Array.of((1, 2, 7, 8), lambda c: x.get((0, c[1], index(c[2] - 1, 4), index(c[3] - 3, 5)), 1.5)))
        self.check('pad(constant_val = fp16(0x0p+0), mode = string("constant"), pad = %s, x = x)' % ints(0, 0, 1, 2, 0, 0, 0, 1), {"x": x},
                   Array.of((1, 5, 4, 6), lambda c: x.get((0, c[1] - 1, c[2], c[3]))))

    def test_resampling(self):
        x = ramp((1, 2, 3, 4))
        self.check("upsample_nearest_neighbor(scale_factor_height = int32(2), scale_factor_width = int32(3), x = x)", {"x": x},
                   Array.of((1, 2, 6, 12), lambda c: x[(0, c[1], c[2] // 2, c[3] // 3)]))

        def linear(cell, src):
            y, z = (min(max(p, 0), n - 1) for p, n in zip(src, (3, 4)))
            y0, z0 = int(y), int(z)
            y1, z1 = min(y0 + 1, 2), min(z0 + 1, 3)
            wy, wz = y - y0, z - z0
            return ((x[(0, cell[1], y0, z0)] * (1 - wz) + x[(0, cell[1], y0, z1)] * wz) * (1 - wy) + (x[(0, cell[1], y1, z0)] * (1 - wz) + x[(0, cell[1], y1, z1)] * wz) * wy)
        form = "upsample_bilinear(align_corners = bool(%s), %sscale_factor_height = %s, scale_factor_width = %s, x = x)"
        self.check(form % ("true", "", "fp32(0x1p+1)", "fp32(0x1p+1)"), {"x": x}, Array.of((1, 2, 6, 8), lambda c: linear(c, (c[2] * 2 / 5, c[3] * 3 / 7))))
        self.check(form % ("false", "half_pixel_centers = bool(true), ", "fp32(0x1p+1)", "fp32(0x1.8p+0)"), {"x": x},
                   Array.of((1, 2, 6, 6), lambda c: linear(c, ((c[2] + 0.5) / 2 - 0.5, (c[3] + 0.5) / 1.5 - 0.5))))
        self.check(form % ("false", "half_pixel_centers = bool(false), ", "int32(2)", "int32(2)"), {"x": x}, Array.of((1, 2, 6, 8), lambda c: linear(c, (c[2] / 2, c[3] / 2))))
        at = Array((1, 2, 3, 2), [-1, -1, 1, 1, 0, 0, -1.25, 0.5, 0.3, 1.9, 5000, -5000])

        def sampled(c):
            px, py = (at[(0, c[2], c[3], 0)] + 1) * 1.5, (at[(0, c[2], c[3], 1)] + 1) * 1.0
            x0, y0 = math.floor(px), math.floor(py)
            return sum(abs(1 - i - (py - y0)) * abs(1 - j - (px - x0)) * x.get((0, c[1], y0 + i, x0 + j), 0.5) for i in (0, 1) for j in (0, 1))
        want = Array.of((1, 2, 2, 3), sampled)
        want.v[5] = want.v[11] = 0.5              # far outside: the fill value
        self.check('resample(align_corners = bool(true), coordinates = at, coordinates_mode = string("normalized_minus_one_to_one"), padding_mode = string("constant"), '
                   'padding_value = fp16(0x1p-1), sampling_mode = string("bilinear"), x = x)', {"x": x, "at": at}, want)

    def test_softmax(self):
        x = ramp((2, 3, 4), 0.25)
        for axis in (0, 1, 2, -1):
            k = axis % 3
            top = lambda c: sum(math.exp(x[c[:k] + (i,) + c[k + 1:]]) for i in range(x.shape[k]))  # noqa: E731
            self.check("softmax(axis = int32(%d), x = x)" % axis, {"x": x}, Array.of(x.shape, lambda c: math.exp(x[c]) / top(c)))

    def test_stored_constants(self):
        """Every stored element type, the quantized constant, whole-number parameters from the weight file, and the older spelling."""
        x, f = ramp((1, 2, 3, 3)), Weights()
        q = [1, -2, 3, 4, -5, 6]
        want = [(v - z) * s for v, s, z in zip(q, [0.5] * 3 + [0.25] * 3, [1] * 3 + [-1] * 3)]
        self.check("mul(x = x, y = k)", {"x": x}, Array.of(x.shape, lambda c: x[c] * want[c[1] * 3 + c[2]]), weights=f, before=[
            "%s = constexpr_affine_dequantize()[axis = int32(1), quantized_data = %s, scale = %s, zero_point = %s]" % (
                tensor((1, 2, 3, 1), "k"), blob("int8", (1, 2, 3, 1), f.add("int8", q)), blob("fp16", (2,), f.add("fp16", [0.5, 0.25])), "tensor<int8, [2]>([1, -1])")])
        f = Weights()
        self.check('pad(constant_val = fp16(0x0p+0), mode = string("constant"), pad = p, x = x)', {"x": x}, Array.of((1, 2, 4, 5), lambda c: x.get((0, c[1], c[2] - 1, c[3] - 2))),
                   weights=f, before=["tensor<int32, [4]> p = const()[name = string(\"p\"), val = %s]" % blob("int32", (4,), f.add("int32", [1, 0, 2, 0]))])
        text = model([tensor(x.shape, "x")], [
            'tensor<int32, [4]> p = const()[name = tensor<string, []>("p"), val = tensor<int32, [4]>([0, 1, 3, 2])]',
            'tensor<fp16, []> c = const()[name = tensor<string, []>("c"), val = tensor<fp16, []>(0x1p+1)]',
            tensor((1, 3, 3, 2), "t") + ' = transpose(perm = tensor<int32, [4]>([0, 2, 3, 1]), x = x)[name = tensor<string, []>("t")]',
            tensor((1, 3, 3, 2), "y") + ' = mul(x = t, y = c)[name = tensor<string, []>("y")]'], version="1.0")
        self.assertEqual(self.serve(text, {"x": x}, {"y": (1, 3, 3, 2)})[0].v, Array.of((1, 3, 3, 2), lambda c: 2 * x[(0, c[3], c[1], c[2])]).v)

    # ---- the cut

    CHAIN = [tensor((1, 2, 2, 2), "a") + " = cast(dtype = string(\"fp16\"), x = x)", tensor((1, 2, 2, 2), "b") + " = add(x = a, y = fp16(1))",
             tensor((1, 2, 2, 2), "s") + " = strange_op(x = b)", tensor((1, 2, 2, 2), "c") + " = mul(x = s, y = fp16(3))", tensor((1, 2, 2, 2), "y") + " = add(x = c, y = b)"]

    def test_cut(self):
        text = model([tensor((1, 2, 2, 2), "x", "fp32"), tensor((1, 5), "unused")], self.CHAIN)
        x = ramp((1, 2, 2, 2))
        self.assertEqual(self.serve(text, {"x": x}, {"b": x.shape})[0].v, [v + 1 for v in x.v])                    # in front of the unknown operation
        got = self.serve(text, {"s": x, "b": x}, {"y": x.shape, "c": x.shape})                                    # behind it, two outputs
        self.assertEqual([g.v for g in got], [[4 * v for v in x.v], [3 * v for v in x.v]])
        self.assertEqual(self.serve(text, {"b_ane": x, "s_bnns": x}, {"y": x.shape})[0].v, [4 * v for v in x.v])   # names at a seam between engines
        self.assertIn("operation strange_op is not served", self.serve(text, {"x": x}, {"y": x.shape}))
        self.assertIn("function input x is needed", self.serve(text, {"s": x}, {"y": x.shape}))
        self.assertIn("tensor nowhere@output of the compiled program is not in model.mil", self.serve(text, {"x": x}, {"nowhere": x.shape}))
        self.assertIn("another shape in model.mil", self.serve(text, {"x": Array((1, 2, 4, 1), x.v)}, {"b": x.shape}))

    def test_a_later_part_of_a_function(self):
        """<function>_ane0 is the engine's second part of the function; an input of it can be one of its results, and is named for that."""
        text, x = model([tensor((1, 2, 2, 2), "x", "fp32")], self.CHAIN), ramp((1, 2, 2, 2))
        self.assertEqual(self.serve(text, {"x": x}, {"b": x.shape}, procedure="main_ane")[0].v, [v + 1 for v in x.v])
        got = self.serve(text, {"s_4D454D5F4F5054_bnns": x}, {"s": x.shape, "c": x.shape}, procedure="main_ane0")
        self.assertIsInstance(got, list, "%s" % (got,))
        self.assertEqual([g.v for g in got], [x.v, [3 * v for v in x.v]])
        for name in ("main_ane0x", "main_ane1000", "main_an0"):
            self.assertIn("no function in model.mil", self.serve(text, {"x": x}, {"b": x.shape}, procedure=name))

    # What the text recognizers have besides: numbers taken from a tensor's shape, and the layers of their attention.

    def test_whole_numbers_from_a_shape(self):
        """The shape of a tensor, dimensions of it, put together and converted, as the parameters of later operations."""
        def whole(name, op, n=None, kind="int32"):
            return "%s %s = %s" % ("tensor<%s, [%d]>" % (kind, n) if n else kind, name, op)
        x = ramp((2, 3, 4, 5))
        shape = whole("s", "shape(x = x)", 4)
        for kind in ("int32", "int16", "uint16"):
            self.check("reshape(shape = t, x = x)", {"x": x}, Array((2, 3, 20), x.v), before=[
                shape, whole("sk", 'cast(dtype = string("%s"), x = s)' % kind, 4, kind),
                whole("a", "gather(axis = int32(0), batch_dims = int32(0), indices = %s, validate_indices = bool(false), x = sk)" % ints(0, 1), 2, kind),
                whole("b", 'cast(dtype = string("int32"), x = a)', 2),
                whole("t", "concat(axis = int32(0), interleave = bool(false), values = (b, %s))" % ints(-1), 3)])
        # One dimension as a scalar, counted from the end; the end of a slice.
        self.check("slice_by_index(begin = %s, end = e, x = x)" % ints(0, 1, 0, 2), {"x": x}, Array.of((2, 2, 4, 3), lambda c: x[(c[0], c[1] + 1, c[2], c[3] + 2)]), before=[
            shape, whole("w", "gather(axis = int32(0), indices = int32(-1), x = s)"),
            whole("e", "concat(axis = int32(0), interleave = bool(false), values = (%s, w))" % ints(2, 3, 4), 4)])

    def test_layer_norm(self):
        for shape, axes in (((2, 3, 8), (-1,)), ((1, 4, 6), (2,)), ((2, 3, 4), (1, 2)), ((2, 2, 3, 4), (-2, -1))):
            for scaled in (False, True):
                x, f, k = Array(shape, [math.sin(1.7 * i) * 3 + i % 5 for i in range(count(shape))]), Weights(), len(axes)
                tail = shape[len(shape) - k:]
                gamma, beta = small(tail), ramp(tail)

                def one(c, x=x, k=k, tail=tail, gamma=gamma, beta=beta, scaled=scaled):
                    row = [x[c[:len(c) - k] + t] for t in cells(tail)]
                    mean = sum(row) / len(row)
                    y = (x[c] - mean) / math.sqrt(sum((v - mean) ** 2 for v in row) / len(row) + 1e-3)
                    return y * gamma[c[len(c) - k:]] + beta[c[len(c) - k:]] if scaled else y
                more = "beta = %s, gamma = %s, " % (blob("fp16", tail, f.add("fp16", beta.v)), blob("fp16", tail, f.add("fp16", gamma.v))) if scaled else ""
                self.check("layer_norm(axes = %s, %sepsilon = fp32(0.001), x = x)" % (ints(*axes), more), {"x": x}, Array.of(shape, one), weights=f, rel=1e-4)

    def test_gelu_exp_and_replacing_a_number(self):
        x = ramp((1, 2, 3, 8), 0.25)
        self.check('gelu(mode = string("TANH_APPROXIMATION"), x = x)', {"x": x},
                   Array(x.shape, [0.5 * v * (1 + math.tanh(math.sqrt(2 / math.pi) * (v + 0.044715 * v ** 3))) for v in x.v]))
        self.check("exp(x = x)", {"x": x}, Array(x.shape, [math.exp(v) for v in x.v]))
        mask = Array(x.shape, [float(i % 3 == 0) for i in range(48)])
        self.check("select(a = fp16(-1000), b = x, cond = c)", {"x": mask}, Array(x.shape, [-1000.0 if v == 0 else v for v in mask.v]),
                   before=["tensor<bool, [1, 2, 3, 8]> c = equal(x = x, y = fp16(0))"])

    def test_refusals_of_the_text_layers(self):
        x = ramp((1, 2, 3, 3))
        for op, why, before in (
                ("layer_norm(axes = %s, epsilon = fp32(0.001), x = x)" % ints(1), "axes that are not the last ones", ()),
                ("layer_norm(axes = %s, epsilon = fp32(0.001), x = x)" % ints(4), "axes", ()),
                ("layer_norm(axes = %s, epsilon = fp32(0), x = x)" % ints(3), "epsilon", ()),
                ("gelu(x = x)", "mode", ()),
                ("select(a = fp16(1), b = x, cond = c)", "operation less is not served", ["tensor<bool, [1, 2, 3, 3]> c = less(x = x, y = fp16(0))"]),
                ("select(a = fp16(1), b = z, cond = c)", "a selection that does not replace a number",
                 ["tensor<bool, [1, 2, 3, 3]> c = equal(x = x, y = fp16(0))", tensor(x.shape, "z") + " = relu(x = x)"]),
                ("select(a = x, b = x, cond = c)", "", ["tensor<bool, [1, 2, 3, 3]> c = equal(x = x, y = fp16(0))"]),
                ("relu(x = c)", "is not available", ["tensor<bool, [1, 2, 3, 3]> c = equal(x = x, y = fp16(0))"]),
                ("reshape(shape = t, x = x)", "indices", ["tensor<int32, [4]> s = shape(x = x)", "tensor<int32, [1]> t = gather(axis = int32(0), indices = %s, x = s)" % ints(4)]),
                ("reshape(shape = t, x = x)", "another shape", ["tensor<int32, [3]> t = shape(x = x)"]),
                ("reshape(shape = t, x = x)", "", ['tensor<int32, [1, 2, 3, 3]> t = cast(dtype = string("int32"), x = x)'])):
            with self.subTest(op=op, why=why):
                r = self.serve(model([tensor(x.shape, "x")], list(before) + [tensor(x.shape, "y") + " = " + op]), {"x": x}, {"y": x.shape})
                self.assertIsInstance(r, str, op)
                self.assertIn(why, r)

    def test_refusals(self):
        x = ramp((1, 2, 3, 3))

        def refusal(op, weights=None, before=(), shape=(1, 2, 3, 3)):
            r = self.serve(model([tensor(x.shape, "x")], list(before) + [tensor(shape, "y") + " = " + op]), {"x": x}, {"y": shape}, weights)
            self.assertIsInstance(r, str, op)
            return r
        f = Weights()
        at = f.add("fp16", [1.0] * 4)
        conv = "conv(weight = %s, x = x)"
        self.assertIn("operation conv_transpose is not served", refusal(conv.replace("conv", "conv_transpose") % blob("fp16", (2, 2, 1, 1), at), f))
        self.assertIn("outside the file", refusal(conv % blob("fp16", (2, 2, 1, 1), 1 << 20), f))
        self.assertIn("outside the file", refusal(conv % blob("fp16", (2, 2, 1, 1), (1 << 63) - 1), f))
        self.assertIn("the model says 8 elements", refusal(conv % blob("fp16", (2, 2, 1, 2), at), f, shape=(1, 2, 3, 2)))
        self.assertIn("no weight record", refusal(conv % blob("fp16", (2, 2, 1, 1), at + 4), f))
        self.assertIn("weight record at", refusal(conv % blob("fp32", (2, 2, 1, 1), at), f))
        short = Weights()
        short.add("fp16", [1.0] * 4)
        struct.pack_into("<Q", short.data, 64 + 16, 1 << 40)                       # the record points outside
        self.assertIn("outside the file", refusal(conv % blob("fp16", (2, 2, 1, 1), 64), short))
        struct.pack_into("<Q", short.data, 64 + 16, len(short.data) - 4)           # it starts inside and ends outside
        self.assertIn("weights [%d, +8) outside the file" % (len(short.data) - 4), refusal(conv % blob("fp16", (2, 2, 1, 1), 64), short))
        self.assertIn("not readable", refusal(conv % blob("fp16", (2, 2, 1, 1), at)))
        for path in ("@model_path/../weight.bin", "/etc/hosts", "@model_path//x", "@model_path/a/../../b"):
            self.assertIn("weight file path", refusal((conv % blob("fp16", (2, 2, 1, 1), at)).replace("@model_path/weights/weight.bin", path), f), path)
        self.assertIn("constant size", refusal("add(x = x, y = tensor<fp16, [99999, 99999, 99999]>([1]))"))
        self.assertIn("fewer values", refusal("add(x = x, y = tensor<fp16, [100000000]>([1]))"))
        self.assertIn("more values", refusal("add(x = x, y = tensor<fp16, [1]>([1, 2]))"))
        self.assertIn("another shape", refusal("relu(x = x)", shape=(1, 2, 3, 4)))
        self.assertIn("without defining it", refusal("relu(x = missing)"))
        self.assertIn("is not a constant", refusal("softmax(axis = x, x = x)"))
        self.assertIn("range [2", refusal("slice_by_size(begin = %s, size = %s, x = x)" % (ints(0, 0, 0, 2), ints(1, 2, 3, 2)), shape=(1, 2, 3, 2)))
        self.assertIn("defines y twice", refusal("relu(x = x)", before=[tensor((1, 2, 3, 3), "y") + " = relu(x = x)"]))

    def test_broken_text(self):
        """Every prefix class of a good model, and single damaged characters: a refusal, never a fault."""
        x = ramp((1, 2, 2, 2))
        f = Weights()
        good = model([tensor(x.shape, "x")], ['tensor<int32, [2]> s = const()[name = string("s"), val = tensor<int32, [2]>([1, 1])]',
                                              tensor(x.shape, "y") + " = conv(strides = s, weight = %s, x = x)" % blob("fp16", (2, 2, 1, 1), f.add("fp16", [1, 0, 0, 1]))])
        self.assertEqual(self.serve(good, {"x": x}, {"y": x.shape}, f)[0].v, x.v)
        ports = [descriptor("x", x.shape, False), descriptor("y@output", x.shape, True)]
        texts = [good[:n] for n in range(0, len(good) - 3, 23)]
        texts += [good[:n] + c + good[n + 1:] for n, c in zip(range(5, len(good), 31), itertools.cycle('"([<{)]>}\\,=\0'))]
        texts += ["program(1.0){func main(" + "tensor<fp16, [" * 5000, "program(1.0)[" + "(" * 100000, good.replace("strides = s", "strides = " + "(" * 5000)]

        def one(t):
            d, r = self.entry(t, ports, f)
            return t, self.execute(d, [x])
        with ThreadPoolExecutor(6) as pool:
            for t, r in pool.map(one, texts):
                self.assertIn(r.returncode, (0, 1), r.stderr[-1500:])
                self.assertNotIn("Sanitizer", r.stderr)
                self.assertNotIn("runtime error", r.stderr)

    # ---- several procedures, flexible shapes, a picture input

    def test_flexible_shapes_translate(self):
        """One function main over a flexible width (?): each configuration resolves its own width and runs."""
        for w in (8, 16):
            x = ramp((1, 2, 4, w))
            got = self.serve(flex_model(), {"x": x}, {"y": (1, 2, 4, w)}, procedure="main_ane_%d" % w)
            self.assertIsInstance(got, list, "%d: %s" % (w, got))
            for i, (a, b) in enumerate(zip(got[0].v, [2 * v for v in x.v])):
                self.assertLessEqual(abs(a - b), 1e-5 * max(1.0, abs(b)), "width %d element %d: %r, expected %r" % (w, i, a, b))

    def test_flexible_function_choice_and_refusals(self):
        """The procedure's name selects its function and configuration; the shapes must be those the function names."""
        x8, x16 = ramp((1, 2, 4, 8)), ramp((1, 2, 4, 16))
        got = self.serve(flex_model(extra="other"), {"x": x8}, {"y": (1, 2, 4, 8)}, procedure="other_ane")      # the other function, x + 1
        self.assertIsInstance(got, list, "%s" % (got,))
        self.assertEqual(got[0].v, [v + 1 for v in x8.v])
        got = self.serve(flex_model(), {"x": x8}, {"y": (1, 2, 4, 8)}, procedure="main_ane")       # no configuration: the default
        self.assertIsInstance(got, list, "%s" % (got,))
        self.assertEqual(got[0].v, [2 * v for v in x8.v])
        cases = (("main_ane", x16, "procedure main_ane"), ("main_ane_8", x16, "procedure main_ane_8"),
                 ("main_ane_12", ramp((1, 2, 4, 12)), "not an enumerated shape"), ("nowhere_ane", x8, "procedure nowhere_ane: no function in model.mil"))
        for proc, x, why in cases:
            with self.subTest(proc=proc):
                got = self.serve(flex_model(), {"x": x}, {"y": x.shape}, procedure=proc)
                self.assertIsInstance(got, str, proc)
                self.assertIn(why, got)

    def test_blockwise_shift_scale_weights(self):
        """constexpr_blockwise_shift_scale: (data - offset) * scale, offset and scale per output channel."""
        f, x = Weights(), ramp((1, 1, 2, 2))
        w = ('%s = constexpr_blockwise_shift_scale(data = %s, offset = %s, scale = %s)[name = string("w")]' % (
            tensor((2, 1, 1, 1), "w"), blob("uint8", (2, 1, 1, 1), f.add("uint8", [100, 200])),
            blob("uint8", (2, 1, 1, 1), f.add("uint8", [50, 60])), blob("fp16", (2, 1, 1, 1), f.add("fp16", [0.5, 0.25]))))
        want = Array.of((1, 2, 2, 2), lambda c: (25.0 if c[1] == 0 else 35.0) * x[(0, 0, c[2], c[3])])
        text = model([tensor(x.shape, "x")], [w, tensor((1, 2, 2, 2), "y") + " = conv(weight = w, x = x)"])
        got = self.serve(text, {"x": x}, {"y": (1, 2, 2, 2)}, f)
        self.assertIsInstance(got, list, "%s" % (got,))
        for i, (a, b) in enumerate(zip(got[0].v, want.v)):
            self.assertLessEqual(abs(a - b), 1e-5 * max(1.0, abs(b)), i)

    def test_pixel_buffer_translates(self):
        """A picture input is bound to the tensor the model makes of it (pixel_buffer_to_tensor), as in the cut."""
        x = Array((4, 3, 4), [float((37 * i) % 256) for i in range(48)])
        t = tensor
        text = model(["pixel_buffer<FMT_32BGRA, shape=[3, 4]> x"], [
            t((4, 3, 4), "raw", "uint8") + " = pixel_buffer_to_tensor(input = x)",
            t((4, 3, 4), "f") + ' = cast(dtype = string("fp16"), x = raw)',
            t((4, 3, 4), "r") + " = mul(x = f, y = tensor<fp16, [4, 1, 1]>([[[1]], [[2]], [[4]], [[8]]]))",
            t((4, 3, 4), "y", "fp32") + ' = cast(dtype = string("fp32"), x = r)'])
        ports = [descriptor("x", (4, 3, 4), False, "uint8", 4, procedure="main_ane"),
                 descriptor("y@output", (4, 3, 4), True, "fp32", procedure="main_ane")]
        d, r = self.entry(text, ports)
        self.assertEqual(r.returncode, 0, r.stderr)
        got = self.execute(d, [x])
        self.assertEqual(got.returncode, 0, got.stderr)
        self.assertNotIn("Sanitizer", got.stderr)
        out = Array((4, 3, 4), struct.unpack("<48f", (d / "0.f32").read_bytes()))
        for i, (a, b) in enumerate(zip(out.v, [v * 2 ** (i // 12) for i, v in enumerate(x.v)])):
            self.assertLessEqual(abs(a - b), 1e-5 * max(1.0, abs(b)), i)

    def test_store_table_format(self):
        """One table format for one or many procedures: mil-source 2, the model, the count, then each procedure's name,
        tensor count and rows; an old-format table (mil-source 1) is not read."""
        text = flex_model(widths=(8, 16))
        ports = [descriptor(n, (1, 2, 4, w), out, procedure="main_ane_%d" % w) for w in (8, 16) for n, out in (("x", False), ("y@output", True))]
        d, r = self.entry(text, ports)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = (d / "mil-source").read_text().splitlines()
        self.assertEqual(lines[:7], ["mil-source 2", str(d / "m.mlmodelc" / "model.mil"), "2", "main_ane_8", "2",
                                     "0 2 1 1 2 4 8 512 256 64 x", "1 2 1 1 2 4 8 512 256 64 y@output"], lines[:7])
        self.assertEqual(lines[7:11], ["main_ane_16", "2", "0 2 1 1 2 4 16 512 256 64 x", "1 2 1 1 2 4 16 512 256 64 y@output"], lines[7:11])
        # a single procedure in the same format; read back by ag_load_table
        single = ("mil-source 2\n%s\n1\nmain_ane_8\n2\n%s\n%s\n" % (lines[1], lines[5], lines[6]))
        (d / "mil-source").write_text(single)
        got = self.execute(d, [Array((1, 2, 4, 8), [0.25 * i - 1 for i in range(64)])])
        self.assertEqual(got.returncode, 0, got.stderr)
        # the old format: not read
        (d / "mil-source").write_text("mil-source 1\n%s\nmain_ane_8\n2\n%s\n%s\n" % (lines[1], lines[5], lines[6]))
        got = self.execute(d, [Array((1, 2, 4, 8), [0.25 * i - 1 for i in range(64)])])
        self.assertEqual(got.returncode, 1, got.stderr)
        self.assertIn("store table", got.stderr)

    def test_reader_real_3ad81b40(self):
        """Optional (the tablet's extracted compiled file and the Mac's model.mil): 22 procedures are read and listed in order."""
        if not HWX_3AD:
            self.skipTest("the tablet's 3AD81B40 compiled file or the Mac's orientation model.mil is not here")
        with tempfile.TemporaryDirectory(dir=self.tmp.name) as d:
            r = subprocess.run([self.table, str(HWX_3AD), str(ORIENT / "model.mil"), str(Path(d) / "mil-source")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            lines = (Path(d) / "mil-source").read_text().splitlines()
            self.assertEqual(lines[:3], ["mil-source 2", str(ORIENT / "model.mil"), "22"])
            names, at = [], 3
            for _ in range(22):
                names.append(lines[at])
                n = int(lines[at + 1])
                at += 2 + n
            self.assertEqual(names, sorted(names))
            self.assertEqual(len(names), 22)
            self.assertEqual(names[0], "main_ane_1024")
            self.assertIn("main_ane_960", names)

    def test_real_text_detector_translates(self):
        """Optional (the tablet's 24FEE74A compiled file and the Mac's model.mil, host copy): the picture-input text detector
        translates (pixel_buffer bound through pixel_buffer_to_tensor, blockwise shift/scale weights) and runs."""
        if not HWX_24F:
            self.skipTest("the tablet's 24FEE74A compiled file or the Mac's text detector model.mil is not here")
        with tempfile.TemporaryDirectory(dir=self.tmp.name) as d:
            d = Path(d)
            r = subprocess.run([self.table, str(HWX_24F), str(TEXTDET / "model.mil"), str(d / "mil-source")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            (d / "out").mkdir()
            (d / "in.f32").write_bytes(b"\0" * (4 * 480 * 480 * 4))
            run = subprocess.run([self.exe, str(d), str(d / "out"), "--fp32", str(d / "in.f32")], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertNotIn("Sanitizer", run.stderr)
            self.assertRegex(run.stdout, r"loaded units=[1-9]\d* inputs=1 outputs=7")
            self.assertRegex(run.stdout, r"output 6 text_type_score_ane@output \[3,120,120\]")
            out = struct.unpack("<%df" % (3 * 120 * 120), (d / "out" / "6.f32").read_bytes())
            self.assertTrue(all(v == v for v in out))

    # ---- the compiled program's descriptors

    def test_descriptor_reader(self):
        d, r = self.entry("", [descriptor("x", (1, 4, 8, 6), False, "uint8", 4), descriptor("m", (3, 5), False, "fp32"), descriptor("y@output", (1, 2, 3, 4), True)])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual((d / "mil-source").read_text().splitlines()[2:],
                         ["1", "main", "3", "0 1 4 1 4 8 6 512 512 64 x", "0 4 1 1 1 3 5 192 192 64 m", "1 2 1 1 2 3 4 384 192 64 y@output"])
        x, y = descriptor("x", (1, 2, 3, 4), False), descriptor("y@output", (1, 2, 3, 4), True)
        # two procedures (D5: the file is no longer refused for more than one procedure)
        both = [descriptor("x", (1, 2, 3, 4), False, procedure="main_ane_8"), descriptor("y@output", (1, 2, 3, 4), True, procedure="main_ane_8"),
                descriptor("x", (1, 2, 3, 4), False, procedure="main_ane_16"), descriptor("y@output", (1, 2, 3, 4), True, procedure="main_ane_16")]
        d2, r2 = self.entry("", both)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertEqual((d2 / "mil-source").read_text().splitlines()[2:7],
                         ["2", "main_ane_8", "2", "0 2 1 1 2 3 4 384 192 64 x", "1 2 1 1 2 3 4 384 192 64 y@output"])

        def patched(at, value, fmt="<I"):
            b = bytearray(x)
            struct.pack_into(fmt, b, at, value)
            return [bytes(b), y]
        whole = program([x, y])
        for bad, text in ((b"", "not readable"), (b"\0" * 64, "not the known container"), (whole[:200], "outside the file"), (whole[:32] + whole[32:].ljust(4000, b"\0"), None),
                          (whole[:16] + struct.pack("<I", 1 << 30) + whole[20:], "outside the command area"), (program([x]), "no output"),
                          (patched(4, 1 << 30), "command 1 of"), (patched(4, 0x20), "tensor description of 32 bytes"), (patched(0x20, 1 << 31), "name of"), (patched(0x20, 4), "name of"),
                          (patched(0x18, len(x) - 1), "name of"), (patched(0x24, 17), "element type 17"), (patched(0x28 + 4, 0), "size"), (patched(0x28 + 8, 1 << 31), "size"),
                          (patched(0x38, 2), "depth 2"), (patched(0x78, 0), "side by side"), (patched(0x78, 3), "side by side"), (patched(0x58, 1 << 60, "<Q"), "size"),
                          (patched(0x14, 7), "direction 7"), ([x, y, descriptor("x", (1, 2, 3, 4), False, procedure="other")], "procedure other: 1 inputs, 0 outputs"),
                          ([x, y, descriptor("y@output", (1, 2, 3, 4), True, procedure="other")], "procedure other: 0 inputs, 1 outputs"),
                          ([descriptor("x\n1", (1, 1), False), y], "name of")):
            d, r = self.entry("", bad)
            self.assertNotIn("Sanitizer", r.stderr)
            if text is None:
                self.assertEqual(r.returncode, 0, r.stderr)
            else:
                self.assertEqual(r.returncode, 1, text)
                self.assertIn(text, r.stderr)


if __name__ == "__main__":
    unittest.main()
