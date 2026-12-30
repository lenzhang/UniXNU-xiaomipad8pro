#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test for PianoA830Board.cpp image(): verifies OS3 build pin, OS4 known-set match, minor-OTA non-empty stock
firmware acceptance into S0, and zero-length PIANO_GPU_NO_FIRMWARE=1 refusal."""
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parents[1]
REPO = PACKAGE.parents[1]


def extract_image_fn(source):
    sig = 'Adreno830Firmware image(const char *name, const uint8_t *bytes, uint64_t length, const uint8_t (&pin)[32])'
    start = source.index(sig)
    end = source.index('\n}\n', start) + 3
    return source[start:end]


HARNESS = r"""
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "Adreno830Board.h"
#include "NativeAdrenoSha256.h"
#include "PianoFwSets.h"

static std::vector<std::string> gNotes;
static void piano_a830_note(const char *fmt, ...)
{
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  gNotes.emplace_back(buf);
}

@IMAGE_FN@

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main()
{
  const uint8_t buildBytes[128] = {'o', 's', '3', '-', 's', 'q', 'e'};
  uint8_t buildPin[32];
  NativeAdrenoSha256::hash(buildBytes, sizeof buildBytes, buildPin);

  // 1) Build-pinned bytes -> silent, carries buildPin
  gNotes.clear();
  piano_fwset_use("os3");
  Adreno830Firmware fw1 = image("gen80000_sqe.fw", buildBytes, sizeof buildBytes, buildPin);
  CHECK(std::memcmp(fw1.sha256, buildPin, 32) == 0 && gNotes.empty());

  // 2) Minor-OTA non-empty stock firmware embedded in Boot KC -> carries embedded digest with diagnostic note
  const uint8_t otaBytes[192] = {'o', 's', '4', '0', '6', '-', 'm', 'i', 'n', 'o', 'r', '-', 'o', 't', 'a'};
  uint8_t otaSha[32];
  NativeAdrenoSha256::hash(otaBytes, sizeof otaBytes, otaSha);
  gNotes.clear();
  piano_fwset_use("os4");
  Adreno830Firmware fw2 = image("gen80000_sqe.fw", otaBytes, sizeof otaBytes, buildPin);
  CHECK(std::memcmp(fw2.sha256, otaSha, 32) == 0);
  CHECK(gNotes.size() == 1 && gNotes[0].find("embedded from tablet stock firmware") != std::string::npos);

  // 3) Zero-length weak default (PIANO_GPU_NO_FIRMWARE=1) -> keeps buildPin so S0 refuses empty firmware
  const uint8_t emptyByte = 0;
  uint8_t emptySha[32];
  NativeAdrenoSha256::hash(&emptyByte, 0, emptySha);
  gNotes.clear();
  Adreno830Firmware fw3 = image("gen80000_sqe.fw", &emptyByte, 0, buildPin);
  CHECK(std::memcmp(fw3.sha256, buildPin, 32) == 0 && std::memcmp(fw3.sha256, emptySha, 32) != 0 && gNotes.empty());

  std::printf("PASS: gpu_firmware_pin (build pin, minor-OTA stock embedded, zero-length refusal)\n");
  return 0;
}
"""


def main():
    board_src = (PACKAGE / 'board/PianoA830Board.cpp').read_text()
    fn_code = extract_image_fn(board_src)
    with tempfile.TemporaryDirectory(prefix='gpu-fw-pin-') as tmp:
        work = Path(tmp)
        gen = work / 'gen'
        gen.mkdir()
        subprocess.run([sys.executable, str(REPO / 'tooling/firmware/make-fwset-header.py'), '--out-dir', str(gen)],
                       check=True)
        fwsets_o = work / 'PianoFwSets.o'
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', str(gen), '-c', str(gen / 'PianoFwSets.c'), '-o', str(fwsets_o)], check=True)
        cpp = work / 'test.cpp'
        exe = work / 'test_gpu_firmware_pin'
        cpp.write_text(HARNESS.replace('@IMAGE_FN@', fn_code))
        subprocess.run([
            'c++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I', str(HERE / 'host-include'),
            '-I', str(PACKAGE / 'adreno830/tests'),
            '-I', str(PACKAGE / 'adreno830'),
            '-I', str(gen),
            str(cpp),
            str(PACKAGE / 'adreno830/NativeAdrenoSha256.cpp'),
            str(fwsets_o),
            '-o', str(exe),
        ], check=True)
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
        print((ran.stdout + ran.stderr).strip())
        return ran.returncode


if __name__ == '__main__':
    sys.exit(main())
