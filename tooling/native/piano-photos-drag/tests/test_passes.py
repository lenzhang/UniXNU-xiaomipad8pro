#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""passes.py on a made-up capture: ten pictures of two passes and a copy of WindowServer and one pass of Photos, 10 ms apart, with the
counter's wrap in the middle."""
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import passes  # noqa: E402

NAMES = ('uche_vbif_rd_tp', 'uche_vbif_rd_ch0', 'uche_vbif_rd_ch1', 'uche_vbif_wr_ch0', 'uche_vbif_wr_ch1', 'rb_3d_pixels', 'cp_always')
HEADER = 'gpuprof 2 program={} token=t set=cost format=compact counters=' + ','.join(f'{n}:0:0:0x0' for n in NAMES)
START = (1 << 48) - int(45_000 * 19.2)      # wraps after four and a half pictures


def piece(number, at_us, us, draw_us, mode, size, pixels, extra, fence, targets, textures, fs, beats=0):
    begin = (START + round(at_us * 19.2)) % (1 << 48)
    return (f'p {number} t=1.0 begin={begin} why=coverage ms=1 layers=1 {extra} targets={targets} textures={textures} m={mode} s={size} d=4 '
            f'ti={12 if mode == "gmem" else 0} ft=0 ib=2 c=b0/r1 cu={us:.1f} fe={fence} f={fs} v={"ab" if fs == "blur_h" else 0} r={draw_us:.1f},0,{beats},0,0,{beats // 2},{pixels},9')


server, photos = [HEADER.format('WindowServer'), 'fsv 0 name=image private_bytes=0', 'fsv ab name=blur_h private_bytes=64'], [HEADER.format('Photos')]
for i in range(10):
    at, fence = i * 10_000, 10 * i + 1
    server += [
        piece(2 * i + 1, at, 4000, 3000, 'gmem', '3000x2000', 2_400_000, 'area=3000x500+0+0 fbf=0 syncs=0 lrz=0', fence,
              'c0:MTLPixelFormatBGRA8Unorm:load:store:ubwc', '1/2000x1000:MTLPixelFormatBGRA8Unorm:linear', 'image', beats=1_000_000),
        piece(2 * i + 2, at + 4100, 1000, 900, 'sysmem', '1500x1000', 1_500_000, 'area=1500x1000+0+0 fbf=3 syncs=2 lrz=0', fence,
              'c0:MTLPixelFormatRGBA16Float:clear:store:tiled/c1:RGBA16Float:dontcare:dontcare:tiled', '0', 'blur_h'),
        f'other {i + 1} begin={(START + round((at + 5100) * 19.2)) % (1 << 48)} kind=blit.copy2d fence={fence} chunk_us=500.0',
        f'frame {i + 1} kind=swap fence={fence} t_ms=1.0']
    photos.append(piece(i + 1, at + 7000, 2000, 2000, 'sysmem', '2000x1000', 4_000_000, 'area=2000x1000+0+0 fbf=0 syncs=0 lrz=0', fence + 1,
                        'c0:MTLPixelFormatBGRA8Unorm:clear:store:ubwc', '0', 'photo'))
server.append('end reason=time passes=20 frames=10 dropped=0')
with tempfile.TemporaryDirectory() as folder:
    (Path(folder) / 'passes.WindowServer.txt').write_text('\n'.join(server) + '\n')
    (Path(folder) / 'passes.Photos.txt').write_text('\n'.join(photos) + '\np 11 t=1.0 begin=5 cut in the mid')
    got = passes.report(Path(folder))
text = '\n'.join(got)


def need(what):
    assert what in text, f'{what!r} is not in\n{text}'


# Photos was watched from 7 ms on, WindowServer to 95.6 ms: nine whole pictures of each.
need('9 pictures in 0.1 s')
need('WindowServer: 5.50 ms a picture; passes 2.0 a picture, in draws 3.90, loads, stores and tiles 1.10, blit.copy2d 0.50')
need('Photos: 2.00 ms a picture; passes 1.0 a picture, in draws 2.00, loads, stores and tiles 0.00')
need('busy 7.50')
need('0.10 in 1.0 gaps below 0.3 ms between jobs; changes of hands 1.9; counted twice 0.00')
rows = [line for line in got if line.lstrip()[:5].replace('.', '').isdigit() and '%' in line]
assert [row.split()[0] for row in rows] == ['4.000', '2.000', '1.000', '0.500'], text
need('32.0/16.0     0.40x  WindowServer 3000x2000 gmem (coverage, tiles 12) 1x 4 draws')
need('1.0 a picture  tile mode, loads the picture, shades less than half of it')


def cause(label):
    return next(line.split()[0] for line in got if label in line)


assert cause('shades less than half') == '4.00' and cause('reads its own target in direct mode') == '1.00', text
assert cause('a blur by its name, large target') == '1.00' and cause('reads a large picture without UBWC') == '4.00', text
assert cause('large target without UBWC') == '1.00' and cause('shades each pixel 2 times') == '2.00' and cause('no draw at all') == '0.00', text
assert cause('spills') == '1.00' and cause('thrown away') == '1.00', text
need('draws that read their own target 3.0 a picture, cache flushes with a wait for them 2.0')
need('4 draws, 3 read the target, 2 waits')

# Two pieces that overlap are busy once.
line = passes.ring([{'at': 0, 'end': 10, 'process': 'a'}, {'at': 5, 'end': 20, 'process': 'b'}, {'at': 25, 'end': 30, 'process': 'b'}], 0, 40)
assert (line['busy'], line['idle'], line['doubled'], line['short'], line['hands']) == (25, 15, 5, 5, 1), line
print('PASS: the passes by time, the causes and the ring')
