# SPDX-License-Identifier: MIT
"""Local test content for the scorecard (generated on the host, pushed to the pad, deleted afterwards) and the
wallpaper store edit (the aerial choice the overnight S36p29b check used: Index.plist + a WallpaperAgent restart)."""
import copy
import math
import plistlib
import struct
import wave

WORDS = ("display panel latch frame composition window server scroll pointer refresh surface buffer vsync tablet "
         "native kernel driver input photon cadence wallpaper aerial video decode settings terminal preview").split()


def long_html(path, paragraphs=600):
    """A long news-style page: headings, paragraphs, a few inline SVG figures (no network)."""
    out = ["<!doctype html><html><head><meta charset='utf-8'><title>ui-score long page</title>",
           "<style>body{font:17px/1.55 -apple-system,Helvetica;max-width:880px;margin:24px auto;padding:0 24px}"
           "h2{margin-top:40px}figure{margin:24px 0}.card{border:1px solid #ccc;border-radius:12px;padding:12px;"
           "box-shadow:0 2px 8px rgba(0,0,0,.15)}</style></head><body><h1>ui-score: long scrolling page</h1>"]
    for i in range(paragraphs):
        words = " ".join(WORDS[(i * 7 + j * 3) % len(WORDS)] for j in range(90))
        if i % 12 == 0:
            out.append(f"<h2>Section {i // 12 + 1}</h2>")
        if i % 25 == 5:
            hue = (i * 37) % 360
            out.append(f"<figure class='card'><svg width='800' height='220'><rect width='800' height='220' "
                       f"fill='hsl({hue},60%,70%)'/><circle cx='{100 + i % 600}' cy='110' r='80' fill='hsl({(hue + 120) % 360},"
                       f"70%,45%)'/></svg><figcaption>Figure {i}</figcaption></figure>")
        out.append(f"<p>{words.capitalize()}.</p>")
    out.append("</body></html>")
    with open(path, "w") as f:
        f.write("\n".join(out))


def pdf(path, pages=50):
    """A plain PDF of text pages with a coloured box each (no external tools)."""
    objs = []

    def add(body):
        objs.append(body)
        return len(objs)

    font = add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    kids = []
    content_ids = []
    for p in range(pages):
        lines = [f"BT /F1 28 Tf 72 720 Td (ui-score test document page {p + 1}) Tj ET"]
        r, g, b = (p * 0.13) % 1, (p * 0.29) % 1, (p * 0.47) % 1
        lines.append(f"{r:.2f} {g:.2f} {b:.2f} rg 72 380 468 260 re f 0 g")
        y = 340
        for j in range(18):
            text = " ".join(WORDS[(p * 5 + j * 11 + k) % len(WORDS)] for k in range(12))
            lines.append(f"BT /F1 12 Tf 72 {y} Td ({text}) Tj ET")
            y -= 16
        stream = "\n".join(lines).encode()
        content_ids.append(add(b"<< /Length %d >>\nstream\n" % len(stream) + stream + b"\nendstream"))
    pages_id = len(objs) + pages + 1
    for c in content_ids:
        kids.append(add(b"<< /Type /Page /Parent %d 0 R /MediaBox [0 0 612 792] /Contents %d 0 R "
                        b"/Resources << /Font << /F1 %d 0 R >> >> >>" % (pages_id, c, font)))
    assert add(b"<< /Type /Pages /Kids [" + b" ".join(b"%d 0 R" % k for k in kids) + b"] /Count %d >>" % pages) == pages_id
    catalog = add(b"<< /Type /Catalog /Pages %d 0 R >>" % pages_id)
    data = b"%PDF-1.4\n"
    offsets = []
    for i, body in enumerate(objs, 1):
        offsets.append(len(data))
        data += b"%d 0 obj\n" % i + body + b"\nendobj\n"
    xref = len(data)
    data += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    data += b"".join(b"%010d 00000 n \n" % o for o in offsets)
    data += b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, catalog, xref)
    with open(path, "wb") as f:
        f.write(data)


def wav(path, seconds=30, rate=48000):
    """A quiet two-tone stereo WAV (audible but low level)."""
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        frames = bytearray()
        for i in range(seconds * rate):
            t = i / rate
            v = int(3000 * (math.sin(2 * math.pi * 440 * t) * 0.6 + math.sin(2 * math.pi * 660 * t) * 0.4))
            frames += struct.pack("<hh", v, v)
        w.writeframes(bytes(frames))


def aerial_index(orig_bytes, asset_id):
    """Index.plist with every desktop's choice set to one aerial (the S36p29b overnight method)."""
    d = plistlib.loads(orig_bytes)
    cfg = plistlib.dumps({"assetID": asset_id}, fmt=plistlib.FMT_BINARY)
    choice = {"Configuration": cfg, "Files": [], "Provider": "com.apple.wallpaper.choice.aerials"}
    n = 0

    def fix(desk):
        nonlocal n
        desk["Content"]["Choices"] = [copy.deepcopy(choice)]
        desk["Content"]["EncodedOptionValues"] = "$null"
        n += 1

    for disp in d.get("Displays", {}).values():
        if "Desktop" in disp:
            fix(disp["Desktop"])
    for sp in d.get("Spaces", {}).values():
        if "Default" in sp and "Desktop" in sp["Default"]:
            fix(sp["Default"]["Desktop"])
        for disp in sp.get("Displays", {}).values():
            if "Desktop" in disp:
                fix(disp["Desktop"])
    return plistlib.dumps(d, fmt=plistlib.FMT_BINARY), n


def wallpaper_providers(index_bytes):
    """The desktop choices' providers (to tell static from aerial)."""
    d = plistlib.loads(index_bytes)
    out = []

    def walk(x):
        if isinstance(x, dict):
            if "Provider" in x:
                out.append(x["Provider"])
            for v in x.values():
                walk(v)
        elif isinstance(x, list):
            for v in x:
                walk(v)

    walk({k: v for k, v in d.items() if k != "AllSpacesAndDisplays"})
    return out
