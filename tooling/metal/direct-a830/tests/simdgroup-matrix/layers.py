# SPDX-License-Identifier: MIT
"""Compare W-223 F32 layer captures. Read files only, never load a driver."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import sys

LAYERS = {
    "anodv4": (87, 88),
    "learned": (0, 1, 2),
    "landmarksflow": (2, 3, 4),
    "saliency_objectness": (54,),
    "saliency_attention": (54,),
    "SceneNet": (337, 338),
    "personsemantics": (2, 4, 196),
}


def tensor(root, key, index, role):
    paths = list(root.glob(f"{key}*/dump-layer{index}/{role}.*.f32"))
    if len(paths) != 1:
        raise ValueError(f"{role} has {len(paths)} matches")
    path = paths[0]
    shape = tuple(map(int, path.name.split(".")[1].split("x")))
    data = path.read_bytes()
    if len(shape) != 3 or not all(n > 0 for n in shape) or len(data) != 4 * math.prod(shape):
        raise ValueError(f"{role} shape or byte count mismatch")
    return shape, memoryview(data).cast("f")


def compare(cpu, actual):
    # W-223 replay.c compares each cell with 0.4% of the whole CPU tensor's peak.
    if len(cpu) != len(actual) or not cpu or not all(map(math.isfinite, cpu)):
        raise ValueError("invalid reference or incomplete result")
    tolerance = 0.004 * max(map(abs, cpu))
    first = None
    wrong = nonfinite = 0
    absolute = relative = 0.0
    for i, (ref, got) in enumerate(zip(cpu, actual)):
        if math.isfinite(got):
            err = abs(got - ref)
            absolute = max(absolute, err)
            if ref:
                relative = max(relative, err / abs(ref))
            if err <= tolerance:
                continue
        else:
            nonfinite += 1
        wrong += 1
        if first is None:
            first = i
    return dict(cells=len(cpu), tolerance=tolerance, wrong=wrong, first_wrong=first,
                nonfinite=nonfinite, max_abs_finite=absolute, max_rel_nonzero_finite=relative)


def layer(ref, run, key, index):
    shape, inputs = tensor(ref, key, index, "in0")
    if ref != run:
        other, data = tensor(run, key, index, "in0")
        if other != shape or data.cast("B") != inputs.cast("B"):
            raise ValueError("different layer input")
    output, cpu = tensor(ref, key, index, "cpu")
    size, got = tensor(run, key, index, "gpu")
    if output != size:
        raise ValueError("different output shapes")
    return dict(input_whc=shape, output_whc=output,
                input_sha256=hashlib.sha256(inputs).hexdigest(),
                cpu_sha256=hashlib.sha256(cpu).hexdigest(), **compare(cpu, got))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="archive with in0 and cpu tensors")
    parser.add_argument("capture", type=Path, help="matching in0 and gpu tensors")
    parser.add_argument("--backend", required=True, help="observed backend/source for these results")
    args = parser.parse_args()
    if sys.byteorder != "little":
        parser.error("the captures use little-endian floats")
    status = 0
    for key, indices in LAYERS.items():
        for index in indices:
            row = dict(layer=f"{key}-{index}", backend=args.backend)
            try:
                row.update(layer(args.reference, args.capture, key, index))
                status = max(status, int(row["wrong"] != 0))
            except (OSError, ValueError) as exc:
                row.update(missing=str(exc))
                status = 2
            print(json.dumps(row, allow_nan=False))
    return status


if __name__ == "__main__":
    sys.exit(main())
