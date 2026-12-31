#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage Piano touch into build-fd's temporary UniXNUPkg overlay only.

Origin: tools/boot-stage-darwin.py, yzddmr6/onepluspad-2pro-macos.
Use the same images, pins and unit mapping as build-native-piano-touch.sh.
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tooling/firmware"))
import fwsets


def render_touch_firmware(source):
    rows = ["/* Private Piano panel images. Never commit or redistribute. */"]
    for panel in ("boe", "csot"):
        name = f"novatek_nt36532_piano_fw_{panel}.bin"
        data = (source / name).read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if not fwsets.matches(fwsets.find(fwsets.load("os3"), name), len(data), digest):
            active = fwsets.active_set()
            if not fwsets.matches(fwsets.find(active, name), len(data), digest):
                raise ValueError(f"{name} does not match the PianoTouch firmware pins")
            print(f"Picker touch: {name} from {active['id']}", file=sys.stderr)
        rows.append(f"static const uint8_t {panel}[] = {{")
        rows.extend(",".join(map(str, data[i:i+32])) + "," for i in range(0, len(data), 32))
        rows.append("};")
    return "\n".join(rows) + "\n"


def stage(picker):
    directory = Path(os.environ.get("PIANO_TOUCH_FW_DIR") or
                     ROOT.parent / "xiaomipad-8pro-mainline/firmware/novatek/piano")
    if not directory.is_dir() and not os.environ.get("PIANO_TOUCH_FW_DIR"):
        directory = Path.home() / "Downloads/XiaomiPad8Pro-Ubuntu/xiaomipad-8pro-mainline/firmware/novatek/piano"
    dest = picker / "touch"
    dest.mkdir(exist_ok=True)
    for filename in ("controller.h", "pointer.c", "pointer.h", "confirm.h"):
        shutil.copyfile(HERE / filename, dest / filename)
    (dest / "TouchFirmware.h").write_text(render_touch_firmware(directory))
    cal = os.environ.get("PIANO_TOUCH_CALIBRATION")
    args = [] if cal is None else [cal or "--none"]
    subprocess.run([sys.executable, ROOT / "tooling/k27/gen-touch-calibration.py",
                    "--out", dest / "PianoTouchCalibration.h", *args], check=True)

    # CLANGPDB's EDK source rules take C and .S. Lower just the freestanding
    # C++ (and GeniSpi.c) used by PianoTouch to the assembler input of that same target.
    # Keep the compiler's COFF directives out of the EDK C preprocessor.
    touch = ROOT / "package/PianoTouch"
    cxx = ["clang++", "-std=c++17", "-fno-exceptions", "-fno-rtti"]
    for unit, compiler, source in (("bus", cxx, HERE / "bus.cpp"), ("controller", cxx, HERE / "controller.cpp"),
                                   ("engine", cxx, HERE / "engine.cpp"), ("geni", ["clang", "-std=c11"], touch / "GeniSpi.c")):
        assembly = dest.resolve() / f"panel_{unit}.inc"
        subprocess.run([*compiler, "--target=aarch64-unknown-windows-msvc",
                        "-ffreestanding", "-fno-stack-protector",
                        "-mgeneral-regs-only", "-mno-implicit-float", "-fno-asynchronous-unwind-tables",
                        "-O2", "-S", "-I", touch, "-I", dest, source, "-o", assembly], check=True)
        (dest / f"panel_{unit}.S").write_text(f'.include "{assembly}"\n')


if __name__ == "__main__":
    stage(Path(sys.argv[1]))
