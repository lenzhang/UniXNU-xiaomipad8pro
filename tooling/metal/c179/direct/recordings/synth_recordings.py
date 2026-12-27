#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Writes the synthetic front-end recordings (PFR1, see FrontendRecord.hpp) that stand in for tablet recordings.

usage: synth_recordings.py OUTDIR [NAME ...]     NAME: vectorkit-fence-every-encoder, vectorkit-pair, ws-loginwindow (default: all)

vectorkit-fence-every-encoder (Maps on the Step 3.6.92 boot, 12-23: R92/mapsdiag direct.txt, 1393 command buffers,
1364 of them gpu_submissions=4 tile_transfer_bytes=629145600 merged_passes=0; the shape of dm-187 on the Maps fix
branch): per frame one command buffer of four render encoders on a 2048x1536 4x MSAA BGRA8 target with a 4x D32S8
depth/stencil target, clear->store, load->store, load->store and a drawless load->resolve into the drawable; 182+60+27
indexed draws and 18 plain draws (287); every encoder binds vertex and uniform buffers and a sampled 256x256 tile
texture and updates the pass fence after its fragment stage just before it ends (VectorKit's
ggl::MetalDeviceContextPass destructor); presentDrawable; ~17 frames per second.

vectorkit-pair: only the first two encoders of one such frame. Both store and update the fence. No present.

ws-loginwindow (WindowServer at the idle login window on the first v6 boot, 12-23: ANALYSIS-v6-capture-black-1223.md:
display holds taken ~70/s with 8 slots, at most one outstanding, full-screen 3200x2136 panel): per frame three command
buffers. (1) a CPU-staged layer-content upload (a 512x128 text layer from a staging buffer); (2) the login panel's
backdrop blur: wallpaper downsample 3200x2136 -> 800x534 -> 400x267 and two separable blur passes, all RGBA16F
private; (3) the display composite into one of 8 IOSurface-backed 3200x2136 BGRA8 swap surfaces: wait for the prior
frame's shared-event value, a full-screen pass (load DontCare, store Store) with a Stencil8 attachment for the panel's
rounded-corner mask (clear, dont-care), wallpaper quad, blurred panel, 12 small layer quads (icons, text field, clock),
then CA's empty flush pass (load Load, store Store) and a 4-byte fill, signal the event, commitAndWaitUntilSubmitted
(display hold) and the swap. 60 frames per second. The per-frame layout beyond the measured counts is inferred from the
CA desktop host's swap-sync contract (CADesktopHost.mm) and WindowServer's CompositorMetal selectors.
"""
import sys
from pathlib import Path

# Metal enum values.
BGRA8, RGBA16F, D32S8, S8 = 80, 115, 260, 253
TEX2D, TEX2DMS = 2, 4
LOAD_DONTCARE, LOAD_LOAD, LOAD_CLEAR = 0, 1, 2
STORE_DONTCARE, STORE_STORE, STORE_RESOLVE = 0, 1, 2
TRIANGLE, TRISTRIP = 3, 4
U16 = 0
USAGE_READ, USAGE_WRITE, USAGE_RT = 1, 2, 4
PRIVATE, SHARED = 2, 0
STAGE_VERTEX, STAGE_FRAGMENT = 1, 2


class Writer:
    def __init__(self, program, name):
        self.lines = [f"pfr 1 program={program} source=synthetic name={name}"]
        self.next = 0

    def id(self):
        self.next += 1
        return self.next

    def __call__(self, *fields):
        self.lines.append(" ".join(str(f) for f in fields))

    def text(self):
        self(f"eof {len(self.lines) + 1}")
        return "\n".join(self.lines) + "\n"


def tex(w, ident, fmt, width, height, samples=1, usage=USAGE_RT, storage=PRIVATE, ios=0):
    w("tex", ident, TEX2DMS if samples > 1 else TEX2D, fmt, width, height, 1, 1, 1, samples, usage, storage, ios)


def vectorkit(frames=60, *, encoders=4):
    w = Writer("Maps", "vectorkit-pair" if encoders == 2 else "vectorkit-fence-every-encoder")
    q = w.id(); w("queue", q)
    color, depth, tile = w.id(), w.id(), w.id()
    tex(w, color, BGRA8, 2048, 1536, samples=4)
    tex(w, depth, D32S8, 2048, 1536, samples=4)
    tex(w, tile, BGRA8, 256, 256, usage=USAGE_READ)
    drawables = [w.id() for _ in range(3)]
    for d in drawables:
        tex(w, d, BGRA8, 2048, 1536, usage=USAGE_RT | USAGE_READ, storage=SHARED, ios=1)
    vertex, index, uniforms = w.id(), w.id(), w.id()
    w("buf", vertex, 65536, 0)
    w("buf", index, 384, 0)
    w("buf", uniforms, 4096, 0)
    fence = w.id(); w("fence", fence)
    pso = w.id(); w("rpso", pso, 4, D32S8, D32S8, BGRA8)
    indexed, plain = (182, 60, 27, 0), (18, 0, 0, 0)
    enc = 1000
    for f in range(frames):
        cb = w.id(); w("cb", cb, q)
        drawable = drawables[f % 3]
        for i in range(encoders):
            enc += 1
            e = f"e{enc}"
            load = LOAD_CLEAR if i == 0 else LOAD_LOAD
            store = STORE_RESOLVE if i == 3 else STORE_STORE
            c0 = f"c0={color},{load},{store}" + (f",{drawable}" if i == 3 else "")
            w("render", enc, cb, 2048, 1536, c0, f"d={depth},{load},{STORE_STORE}", f"s={depth},{load},{STORE_STORE}")
            w(e, "pso", pso)
            w(e, "vb", 0, vertex, 0)
            for d in range(indexed[i] + plain[i]):
                w(e, "vb", 1, uniforms, (d % 64) * 64)
                w(e, "fb", 0, uniforms, (d % 64) * 64)
                w(e, "ft", 0, tile)
                if d < indexed[i]:
                    w(e, "drawi", TRIANGLE, 3, U16, index, (d % 64) * 6, 1)
                else:
                    w(e, "draw", TRIANGLE, 0, 3, 1)
            w(e, "ufence", fence, STAGE_FRAGMENT)
            w(e, "end")
        if encoders == 4:  # Only the fourth encoder resolves into the drawable.
            w("present", cb)
        w("commit", cb, 0, int(f * 1e6 / 17))
    return w.text()


def ws_loginwindow(frames=600):
    W, H = 3200, 2136
    w = Writer("WindowServer", "ws-loginwindow swaps=named")
    q = w.id(); w("queue", q)
    wallpaper, staging = w.id(), w.id()
    tex(w, wallpaper, BGRA8, W, H, usage=USAGE_READ)
    w("buf", staging, W * H * 4, 0)
    text_layer, text_staging = w.id(), w.id()
    tex(w, text_layer, BGRA8, 512, 128, usage=USAGE_READ)
    w("buf", text_staging, 512 * 128 * 4, 0)
    icons = [w.id() for _ in range(4)]
    for i in icons:
        tex(w, i, BGRA8, 256, 256, usage=USAGE_READ)
    down1, down2, blur_a, blur_b = w.id(), w.id(), w.id(), w.id()
    tex(w, down1, RGBA16F, 800, 534, usage=USAGE_RT | USAGE_READ)
    tex(w, down2, RGBA16F, 400, 267, usage=USAGE_RT | USAGE_READ)
    tex(w, blur_a, RGBA16F, 400, 267, usage=USAGE_RT | USAGE_READ)
    tex(w, blur_b, RGBA16F, 400, 267, usage=USAGE_RT | USAGE_READ)
    mask = w.id(); tex(w, mask, S8, W, H, usage=USAGE_RT)
    slots = [w.id() for _ in range(8)]
    for s in slots:
        tex(w, s, BGRA8, W, H, usage=USAGE_RT | USAGE_READ, storage=SHARED, ios=1)
    quads, pixels = w.id(), w.id()
    w("buf", quads, 16384, 0)
    w("buf", pixels, 4096, 0)
    event = w.id(); w("event", event, 1)
    blur_pso = w.id(); w("rpso", blur_pso, 1, 0, 0, RGBA16F)
    comp_pso = w.id(); w("rpso", comp_pso, 1, 0, S8, BGRA8)
    flush_pso = w.id(); w("rpso", flush_pso, 1, 0, 0, BGRA8)
    # The wallpaper is uploaded once.
    cb = w.id(); w("cb", cb, q)
    w("blit", 1, cb); w("e1", "cbt", staging, wallpaper); w("e1", "end")
    w("commit", cb, 0, 0)
    enc = 1
    t0 = 20000
    for f in range(frames):
        t = t0 + int(f * 1e6 / 60)
        # (1) layer content: the text field / clock layer.
        cb = w.id(); w("cb", cb, q)
        enc += 1; w("blit", enc, cb); w(f"e{enc}", "cbt", text_staging, text_layer); w(f"e{enc}", "end")
        w("commit", cb, 0, t)
        # (2) backdrop blur under the login panel.
        cb = w.id(); w("cb", cb, q)
        for target, source in ((down1, wallpaper), (down2, down1), (blur_a, down2), (blur_b, blur_a)):
            enc += 1; e = f"e{enc}"
            w("render", enc, cb, 0, 0, f"c0={target},{LOAD_DONTCARE},{STORE_STORE}")
            w(e, "pso", blur_pso)
            w(e, "vbytes", 0, 64)
            w(e, "ft", 0, source)
            w(e, "fbytes", 0, 32)
            w(e, "draw", TRISTRIP, 0, 4, 1)
            w(e, "end")
        w("commit", cb, 0, t + 200)
        # (3) the display composite into this frame's swap surface.
        cb = w.id(); w("cb", cb, q)
        if f:
            w("wait", cb, event, f)
        slot = slots[f % 8]
        enc += 1; e = f"e{enc}"
        w("render", enc, cb, W, H, f"c0={slot},{LOAD_DONTCARE},{STORE_STORE}", f"s={mask},{LOAD_CLEAR},{STORE_DONTCARE}")
        w(e, "pso", comp_pso)
        w(e, "vbytes", 0, 64)
        w(e, "ft", 0, wallpaper)
        w(e, "draw", TRISTRIP, 0, 4, 1)
        w(e, "vbytes", 0, 64)
        w(e, "ft", 0, blur_b)
        w(e, "draw", TRISTRIP, 0, 4, 1)   # stencil mask of the rounded panel
        w(e, "draw", TRISTRIP, 0, 4, 1)   # the blurred panel through the mask
        for i in range(12):
            w(e, "vb", 0, quads, i * 256)
            w(e, "ft", 0, icons[i % 4] if i < 8 else text_layer)
            w(e, "fbytes", 0, 48)
            w(e, "draw", TRISTRIP, 0, 4, 1)
        w(e, "end")
        enc += 1; e = f"e{enc}"
        w("render", enc, cb, W, H, f"c0={slot},{LOAD_LOAD},{STORE_STORE}")
        w(e, "end")
        enc += 1; e = f"e{enc}"
        w("blit", enc, cb); w(e, "fill", pixels, (f % 1024) * 4, 4); w(e, "end")
        w("signal", cb, event, f + 1)
        w("commit", cb, 1, t + 400)
        w("swap", cb, slot)
    return w.text()


RECORDINGS = {"vectorkit-fence-every-encoder": vectorkit, "vectorkit-pair": lambda: vectorkit(1, encoders=2),
              "ws-loginwindow": ws_loginwindow}


def main(argv):
    if len(argv) < 2 or argv[1].startswith("-"):
        print(__doc__.splitlines()[2], file=sys.stderr)
        return 2
    out = Path(argv[1])
    out.mkdir(parents=True, exist_ok=True)
    for name in argv[2:] or RECORDINGS:
        if name not in RECORDINGS:
            print(f"unknown synthetic recording {name}", file=sys.stderr)
            return 2
        (out / f"{name}.pfr").write_text(RECORDINGS[name]())
        print(out / f"{name}.pfr")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
