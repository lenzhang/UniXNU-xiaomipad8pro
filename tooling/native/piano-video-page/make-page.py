#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""make-page.py OUT.html: the test page with its made-up clips inside (README.md). Needs ffmpeg with VideoToolbox, on a Mac."""
import base64
import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SECONDS, RATE = 6, 30
FRAGMENTS = ["-movflags", "+frag_keyframe+empty_moov+default_base_moof"]
# name: encoder, size, frames a group, extra arguments. Two reordered pictures make HEVC's later groups open (CRA and RASL).
PICTURES = {
    "h264-720": ("h264_videotoolbox", "1280x720", 60, ["-profile:v", "high"]),
    "h264-1080": ("h264_videotoolbox", "1920x1080", 60, ["-profile:v", "high"]),
    "hevc-1080": ("hevc_videotoolbox", "1920x1080", 60, ["-tag:v", "hvc1"]),
    "hevc-720-open": ("hevc_videotoolbox", "1280x720", 60, ["-tag:v", "hvc1", "-bf", "2"]),
}


def codec(data: bytes) -> str:
    """The codecs string of a clip, from its avcC or hvcC."""
    at = data.find(b"avcC")
    if at >= 0:
        return "avc1." + data[at + 5:at + 8].hex()
    at = data.find(b"hvcC")
    if at < 0:
        raise ValueError("no avcC or hvcC")
    record = data[at + 4:]
    profile, tier = record[1] & 31, "H" if record[1] & 32 else "L"
    compatible = int(f"{int.from_bytes(record[2:6], 'big'):032b}"[::-1], 2)
    return f"hvc1.{profile}.{compatible:X}.{tier}{record[12]}.B0"


def ffmpeg(*arguments):
    subprocess.run(["ffmpeg", "-v", "error", "-y", *map(str, arguments)], check=True)


def clips(folder: Path) -> dict:
    made = {}
    def add(name, path, kind, seconds):
        made[name] = {"type": kind, "seconds": seconds, "data": base64.b64encode(path.read_bytes()).decode()}
    for name, (encoder, size, group, extra) in PICTURES.items():
        path = folder / f"{name}.mp4"
        ffmpeg("-f", "lavfi", "-i", f"testsrc2=s={size}:r={RATE}", "-t", SECONDS, "-pix_fmt", "nv12", "-c:v", encoder, "-g", group, "-b:v", "2M",
               *extra, *FRAGMENTS, path)
        add(name, path, f'video/mp4; codecs="{codec(path.read_bytes())}"', SECONDS)
    sound = folder / "sound.mp4"
    ffmpeg("-f", "lavfi", "-i", "sine=f=330:beep_factor=4:r=48000", "-t", 5 * SECONDS, "-c:a", "aac", "-b:a", "96k", *FRAGMENTS, sound)
    add("sound", sound, 'audio/mp4; codecs="mp4a.40.2"', 5 * SECONDS)
    for name, size in (("plain-720", "1280x720"), ("plain-1080", "1920x1080")):
        path = folder / f"{name}.mp4"
        ffmpeg("-f", "lavfi", "-i", f"testsrc2=s={size}:r={RATE}", "-f", "lavfi", "-i", "sine=f=440:beep_factor=4:r=48000", "-t", 4,
               "-pix_fmt", "nv12", "-c:v", "h264_videotoolbox", "-g", 60, "-b:v", "2M", "-c:a", "aac", "-movflags", "+faststart", path)
        add(name, path, "video/mp4", 4)
    return made


def page(made: dict) -> str:
    text = (HERE / "page.html").read_text()
    for mark, value in (("/*JUDGE*/", (HERE / "judge.js").read_text()), ("/*CLIPS*/{}", json.dumps(made))):
        if text.count(mark) != 1:
            raise ValueError(f"page.html has no single {mark}")
        text = text.replace(mark, value)
    return text


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: make-page.py OUT.html")
    with tempfile.TemporaryDirectory() as folder:
        text = page(clips(Path(folder)))
    Path(sys.argv[1]).write_text(text)
    print(f"{sys.argv[1]}: {len(text) / 1e6:.1f} MB")
