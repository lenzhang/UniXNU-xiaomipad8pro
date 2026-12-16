#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the probe's sample model: one innerProduct (matmul) layer, DIM -> DIM, float32 vectors.

    build-sample-model.py [--out DIR] [--dim N]

Needs coremltools for its protobuf spec only (the legacy model API is gone in coremltools 8+):
install with `python3 -m pip install coremltools` (PEP 668 systems: a venv), then run this inside it.
When coremltools is missing the script prints this and stops. Writes sample.mlmodel into DIR (default:
this directory), then compiles it with `xcrun coremlcompiler compile` into sample.mlmodelc beside it.
The model and its compiled form are fixtures for the probe and are never committed.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--out', default=HERE, help='directory for sample.mlmodel and sample.mlmodelc')
    parser.add_argument('--dim', type=int, default=16, help='the innerProduct width (default 16)')
    args = parser.parse_args()

    try:
        from coremltools.proto import Model_pb2
    except ImportError:
        print('coremltools is not installed. Install it with: python3 -m pip install coremltools', file=sys.stderr)
        print('(a PEP 668 system python needs a venv: python3 -m venv .venv && .venv/bin/pip install coremltools)',
              file=sys.stderr)
        return 1

    dim = args.dim
    if dim < 1:
        parser.error('--dim must be positive')

    model = Model_pb2.Model()
    # Field 1 is the specification version; coremlcompiler accepts the NeuralNetwork lineage (max 10).
    model.specificationVersion = 1
    description = model.description
    for name in ('in', 'out'):
        feature = description.input.add() if name == 'in' else description.output.add()
        feature.name = name
        feature.type.multiArrayType.shape.extend([dim])
        feature.type.multiArrayType.dataType = 65568  # FLOAT32
    layer = model.neuralNetwork.layers.add()
    layer.name = 'dense1'
    layer.input.append('in')
    layer.output.append('out')
    inner = layer.innerProduct
    inner.inputChannels = dim
    inner.outputChannels = dim
    inner.hasBias = True
    inner.weights.floatValue.extend([0.05] * (dim * dim))
    inner.bias.floatValue.extend([0.0] * dim)

    os.makedirs(args.out, exist_ok=True)
    mlmodel = os.path.join(args.out, 'sample.mlmodel')
    with open(mlmodel, 'wb') as handle:
        handle.write(model.SerializeToString())

    # `coremlcompiler compile IN OUTDIR` places OUTDIR/sample.mlmodelc; clear a previous one first.
    mlmodelc = os.path.join(args.out, 'sample.mlmodelc')
    subprocess.run(['rm', '-rf', mlmodelc], check=True)
    subprocess.run(['xcrun', 'coremlcompiler', 'compile', mlmodel, args.out], check=True)
    print(f'model: {mlmodel}')
    print(f'compiled: {mlmodelc}')
    return 0


if __name__ == '__main__':
    sys.exit(main())