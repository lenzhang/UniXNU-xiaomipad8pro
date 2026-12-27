# SPDX-License-Identifier: APSL-2.0
"""Compile Piano's RTC observer function with the actual shared-word lock and synthetic registers."""
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
series = here.parents[2] / "patches/k27"


def patch(prefix):
    return next(series.glob(prefix+"-*.patch")).read_text()


def additions(text, begin, end):
    start = text.index(begin)
    return "".join(line[1:]+"\n" for line in text[start:text.index(end, start)].splitlines()
                   if line.startswith(("+", " ")))


rtc = additions(patch("0060"), "+static int\n+piano_rtc_spmi_read(", "+static int\n+piano_rtc_setup(")
lock = additions(patch("0184"), "+static bool\n+halt_bus_try(", "@@ -1352,")
lock += additions(patch("0097"), "+}\n+\n+static void\n+halt_bus_give(", "+static bool\n+halt_read(")
preamble = """
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "PianoSpmiWords.h"
typedef bool boolean_t;
#define FALSE false
static PianoSpmiWords piano_spmi_words;
static bool irq=true, fail=false, unowned=false;
static volatile uint32_t piano_rtc_obsv[8];
static bool ml_set_interrupts_enabled(bool on){ bool was=irq; irq=on; return was; }
static bool panic_active(void){ return false; }
static void delay(unsigned us){ (void)us; }
static bool piano_spmi_wait(volatile uint32_t *status){
  if(irq || !piano_spmi_words.owner) unowned=true;
  return !fail && status==piano_rtc_obsv+2;
}
"""
cases = """
int main(void){
  uint8_t value[8]={0};
  piano_rtc_obsv[6]=0x12345678;
  piano_rtc_obsv[7]=0x87654321;
  int ok=piano_rtc_spmi_read(NULL,0x48,value,8)==0 && value[0]==0x78 && value[7]==0x87 &&
         !unowned && irq && !piano_spmi_words.owner;
  fail=true; irq=false; unowned=false;
  int error=piano_rtc_spmi_read(NULL,0x48,value,1)==-1 && !unowned && !irq && !piano_spmi_words.owner;
  irq=true; fail=false;
  piano_spmi_words.owner=0x494e5055; /* INPU */
  piano_rtc_obsv[0]=0;
  int busy=piano_rtc_spmi_read(NULL,0x48,value,1)==-1 && !piano_rtc_obsv[0] &&
           piano_spmi_words.owner==0x494e5055 && irq;
  printf("RTC lock: success %d failure %d busy %d\\n",ok,error,busy);
  return !(ok && error && busy);
}
"""
with tempfile.TemporaryDirectory(dir=".") as path:
    work = Path(path).resolve()
    src = work / "osfmk/arm64/machine_routines.c"
    src.parent.mkdir(parents=True)
    src.write_text(rtc)
    if "--base" not in sys.argv:
        filename = "0187-k27-full-buttons-rtc-spmi.patch"
        topic = here.parent / filename
        if not topic.exists():
            topic = series / filename
        subprocess.run(["patch", "-s", "-F", "0", "-p1", "-d", work, "-i", topic], check=True)
    binary = work / "observer"
    subprocess.run(["nice", "-n", "19", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", here.parents[1] / "include", "-x", "c", "-", "-o", binary],
                   input=preamble+lock+src.read_text()+cases, text=True, check=True)
    sys.exit(subprocess.call(["nice", "-n", "19", binary]))
