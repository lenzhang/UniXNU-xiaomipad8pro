# SPDX-License-Identifier: MIT
"""Generate a local synthetic x -> 2*x+1 Core ML fixture with an installed coremltools."""
import sys
from coremltools.models import datatypes
from coremltools.models.neural_network import NeuralNetworkBuilder
from coremltools.models.utils import save_spec

if __name__ == '__main__':
    graph = NeuralNetworkBuilder([('x', datatypes.Array(8))], [('y', datatypes.Array(8))])
    graph.add_activation('affine', 'LINEAR', 'x', 'y', params=[2., 1.])
    save_spec(graph.spec, sys.argv[1])
