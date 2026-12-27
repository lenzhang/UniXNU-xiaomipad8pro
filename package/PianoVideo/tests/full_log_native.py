# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the actual native varargs, stage and first-error text sinks with a recording IOLog."""
from pathlib import Path
import os
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1]).resolve()
source = (video / 'PianoVideo.cpp').read_text()


def section(start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


fixture = r'''
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
static std::vector<std::string> records;
static void IOLog(const char *fmt, ...) {
  char line[2048];
  va_list ap;
  va_start(ap,fmt);
  vsnprintf(line,sizeof line,fmt,ap);
  va_end(ap);
  records.emplace_back(line);
}
#define PIANO_LOG_HAVE_IOLOG 1
#if __has_include("LogLine.h")
#include "LogLine.h"
#endif
volatile int32_t piano_video_stage;
''' + section('void note(const char *fmt, ...) __attribute__', '// Explicit ldr/str') + section(
    'struct SnapshotText {', 'diagnostic::Hardware gTimeoutHardware;') + r'''
static SnapshotText gTimeoutText;
static bool complete(const std::string &body) {
  std::string joined;
  for (const auto &line : records) {
    const std::string prefix=joined.empty()?"PianoVideo: ":"PianoVideo: + ";
    if (line.size()>255 || line.find('\n')!=line.size()-1 || !line.starts_with(prefix)) return false;
    joined+=line.substr(prefix.size(),line.size()-prefix.size()-1);
  }
  return joined==body;
}
int main() {
  const std::string message(960,'m');
  note("%s",message.c_str());
  const bool lineOK=complete(message);
  records.clear();
  gTimeoutText.note("%s",message.c_str());
  const bool snapshotOK=complete(message) && !gTimeoutText.truncated &&
    gTimeoutText.text=="PianoVideo: "+message+"\n";
  records.clear();
  stage(41,"tables");
  const bool quiet=piano_video_stage==41 && records.empty();
  records.clear();
  stage(-41,"unmanaged");
  const bool fail=piano_video_stage==-41 && records.size()==1 &&
    records[0]=="PianoVideo: FAILED at stage 41: unmanaged\n";
  std::printf("native line %d snapshot %d quiet %d failed-stage %d\n",lineOK,snapshotOK,quiet,fail);
  return !(lineOK && snapshotOK && quiet && fail);
}
'''
cpp = build / 'full_log_native.cpp'
cpp.write_text(fixture)
binary = build / 'full_log_native'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                '-I', video, cpp, '-o', binary], check=True)
subprocess.run([binary], check=True)
