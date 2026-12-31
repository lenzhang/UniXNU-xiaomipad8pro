#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
"""FaceNet.h against OpenCV and ONNX Runtime, without a picture of anybody: a computed pattern for the recognition network, and a drawn
face for the detector. The expected numbers were made once from the pinned ONNX files (ONNX Runtime 1.x, OpenCV 5.1).
  face_net_test.py PROBE MODEL"""
import base64
import struct
import subprocess
import sys

SFACE = '''mAZ3AKEWqvLSB6YDHvfd60LtPwXS/xwArgeq9t8AJvOq/FH66AIgCYT8r/GoBIH57/znE50MYyEcAKX+jAmXEcP8/vBxDVz2Hg1tEr/67An19ZD9fQaWChL5fwpO9an9dAIp7VP1qwjGAT0Q3/kLDMH1Owkc5Of2+/QS+w/75vKS/4z51/5pBUoMC/7+Bq3uCvmS/jUD+wgrBRwFQvs69w7/kA/K/+ALRAk5EdUOov+/D/3uxv35Dj0WeQ3H/p8JK/UW+3L+GAPUCw0KZBGc5qz0rgRmAq0Hvw6EAPoM8fD6D1Tw6QSiC+sDmOnK+JQZBQFzDUb8afyGBbv6sQMu9g=='''
YUNET = (0.927, 159.5, 136.9, 159.6, 227.9, 206.3, 222.4, 283.3, 222.8, 245.8, 267.1, 213.4, 301.7, 279.6, 301.9)   # score, box, points


def pattern():
    return bytes(v for y in range(112) for x in range(112) for v in ((x * 7 + y * 3) % 256, (x * y // 5) % 256, (255 - x * 2 + y) % 256))


def drawn_face(side=480):
    skin, dark = (222, 180, 150), (50, 35, 25)
    parts = [(0, -30, 108, 135, dark, 6), (0, 0, 90, 120, skin, 6)]
    for s in (-1, 1):
        parts += [(s * 36, -48, 22, 5, (70, 50, 40), 2), (s * 36, -28, 19, 10, (245, 245, 245), 3), (s * 36, -28, 9, 9, dark, 3)]
    parts += [(0, 8, 13, 26, (205, 158, 130), 1), (-7, 24, 5, 4, (140, 90, 75), 2), (7, 24, 5, 4, (140, 90, 75), 2),
              (0, 58, 32, 11, (175, 80, 80), 2), (0, 57, 26, 2.5, (110, 40, 45), 2)]
    out = [[(90.0, 110.0, 130.0)] * side for _ in range(side)]
    for ax, ay, rx, ry, colour, soft in parts:
        for y in range(int(250 + ay - ry), int(250 + ay + ry) + 2):
            for x in range(int(240 + ax - rx), int(240 + ax + rx) + 2):
                a = max(0.0, min(1.0, (1 - ((x - 240 - ax) / rx) ** 2 - ((y - 250 - ay) / ry) ** 2) * soft))
                if a:
                    out[y][x] = tuple(o * (1 - a) + c * a for o, c in zip(out[y][x], colour))
    return [[tuple(int(v + 0.5) for v in p) for p in row] for row in out]


def ppm(rows):
    return b'P6 %d %d 255\n' % (len(rows[0]), len(rows)) + bytes(v for row in rows for p in row for v in p)


def ask(probe, model, pictures, *more):
    done = subprocess.run([probe, model, *more], input=b''.join(pictures), capture_output=True, timeout=60, check=True)
    return [[float(v) for v in line.split()] for line in done.stdout.splitlines()]


def main():
    probe, model = sys.argv[1:]
    got = ask(probe, model, [b'P6 112 112 255\n' + pattern()], '--aligned')[0][-128:]
    want = [v / 32767 for v in struct.unpack('<128h', base64.b64decode(SFACE))]
    cosine = sum(a * b for a, b in zip(got, want))
    assert cosine > 0.9999 and max(abs(a - b) for a, b in zip(got, want)) < 0.002, f'SFace: cosine {cosine}'

    face = drawn_face()
    flat = [[(120, 120, 120)] * 480 for _ in range(480)]
    found, nothing = ask(probe, model, [ppm(face), ppm(flat)])
    assert found[0] == 1 and found[1] == 4, 'the drawn face is a clear one'
    assert abs(found[4] - YUNET[0]) < 0.05, f'YuNet: score {found[4]}'
    assert all(abs(a - b) < 16 for a, b in zip(found[6:10], YUNET[1:5])), f'YuNet: box {found[6:10]}'
    assert all(abs(a - b) < 9 for a, b in zip(found[10:20], YUNET[5:])), f'YuNet: points {found[10:20]}'
    assert nothing[0] == 0 and nothing[1] == 0, 'a grey picture has no face'

    # The four ways to hold the tablet: the upright one is found each time, and it is the same face.
    ways = [face]
    for _ in range(3):
        ways.append([list(row) for row in zip(*ways[-1])][::-1])   # a quarter turn to the left
    for turn, got in enumerate(ask(probe, model, [ppm(w) for w in ways], '--find')):
        same = sum(a * b for a, b in zip(got[-128:], found[-128:]))
        assert got[0] in (turn, (4 - turn) % 4) and got[1:3] == [1, 4] and same > 0.99, f'turned {turn}: {got[:3]} {same}'
    print(f'PASS: face_net_test (SFace against ONNX Runtime: cosine {cosine:.6f}; YuNet against OpenCV on a drawn face, all four ways up; none on grey)')


if __name__ == '__main__':
    main()
