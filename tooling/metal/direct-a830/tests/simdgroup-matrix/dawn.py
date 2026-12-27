# SPDX-License-Identifier: MIT
"""Emit Dawn case ID, MSL kernel, inputs, initial output and CPU answer as TSV."""
from itertools import product
import struct


def matrix(fmt, values, column):
    # Logical row-major cells to physical row- or column-major bytes.
    if column:
        values = [values[8 * r + c] for c in range(8) for r in range(8)]
    return struct.pack("<64" + fmt, *values)


def vectors(precision, add, column):
    # SubgroupMatrixTests.cpp, Matrix::Fill and TestSubgroupMatrixConfig.
    # Exact dyadics, at most one nonzero product for the precision case.
    def fill(offset):
        return [((i + offset) % 9 - 4) / 4 for i in range(64)]

    if precision:
        x = 1 + 2**-10
        a = [x if i % 8 == 0 else 0 for i in range(64)]
        b = [x] * 8 + [0] * 56
        acc = [1 + 2**-20] * 64
    else:
        a, b, acc = fill(0), fill(1), fill(3)
    if not add:
        acc = [0] * 64
    result = [acc[8*r+c] + sum(a[8*r+k] * b[8*k+c] for k in range(8))
              for r in range(8) for c in range(8)]
    inputs = matrix("e", a, column) + matrix("e", b, column)
    return inputs, matrix("f", acc, column), matrix("f", result, column)


if __name__ == "__main__":
    for precise, ab, add, column in product(range(2), repeat=4):
        test = "MixedPrecisionPreservesF32Precision" if precise else "MatrixMultiply"
        mode = "__e_metal_use_argument_buffers" if ab else ""
        name = (f"SubgroupMatrix_MatrixMatrixArithmeticTest.{test}/Metal_GPU{mode}"
                f"_MatrixOp_{add}_ColumnMajor_{column}")
        kernel = ("ab_" if ab else "") + f"mma_{add}{column}"
        print(name, kernel, *(b.hex() for b in vectors(precise, add, column)), sep="\t")
