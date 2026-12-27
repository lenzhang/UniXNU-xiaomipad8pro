#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# The gadget's notes and its network's counters line reach the serial console whole: XNU keeps 254 characters of a line and glues the
# next one onto a longer one. The driver's own functions run here, cut from the source.
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

package = Path(__file__).resolve().parents[1]
driver = (package / 'PianoDwc3.cpp').read_text()
net = (package / 'PianoUsbNet.cpp').read_text()


def function(source, start):
    at = source.index(start)
    indent = re.match(r' *', source[source.rfind('\n', 0, at) + 1:]).group()
    return source[at:source.index('\n' + indent + '}\n', at)] + '\n' + indent + '}\n'


note = function(driver, 'void note(const char *fmt, ...)\n{')
hal = function(driver[driver.index('struct ColdHal {'):], '__attribute__((format(printf, 2, 3))) void note(const char *fmt, ...)')
early = re.search(r'if \(!gNotes\.buf\) \{ (.*?); return; \}', driver).group(1)
queued = re.search(r'line\[n\] = 0;\n(.*?;)', driver).group(1)
counters = re.search(r'counts\(line, sizeof line\);\n(.*?;)', net).group(1)

program = r'''
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#define PIANO_LOG_HAVE_IOLOG 1
static std::string gConsole;
static int gFailures;
static void IOLog(const char *fmt, ...)
{
  char line[2048];
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n > 255) { std::printf("a line of %d bytes\n", n); ++gFailures; }
  gConsole += line;
}
#include "../common/LogLine.h"
''' + note + 'struct Hal {\n' + hal + '};\n' + '''
static void lateEarly(const char *line) { ''' + early + '''; }
static void lateQueued(const char *line) { ''' + queued + ''' }
static void netCounters(const char *line) { ''' + counters + ''' }

static void whole(const char *what, const std::string &text)
{
  std::string joined;
  size_t at = 0;
  while (at < gConsole.size()) {
    const size_t end = gConsole.find('\\n', at);
    std::string line = gConsole.substr(at, end - at);
    const size_t body = line.find('+') == std::string::npos ? line.rfind(": ") + 2 : line.find("+ ") + 2;
    joined += line.substr(body);
    at = end + 1;
  }
  if (joined != text) { std::printf("%s: %zu of %zu characters\\n", what, joined.size(), text.size()); ++gFailures; }
  gConsole.clear();
}

int main()
{
  std::string text;
  while (text.size() < 500) text += char('a' + text.size() % 26);
  note("%s", text.c_str());        whole("note", text);
  Hal().note("%s", text.c_str());  whole("the hardware layer's note", text);
  lateEarly(text.c_str());         whole("a note before the queue", text);
  lateQueued(text.c_str());        whole("a queued note", text);
  netCounters(text.c_str());       whole("the network's counters", text);
  std::printf("log lines: %d failures\\n", gFailures);
  return gFailures != 0;
}
'''
with tempfile.TemporaryDirectory() as temporary:
    source = Path(temporary) / 'lines.cpp'
    source.write_text(program)
    subprocess.run([*shlex.split(os.environ.get('CXX', 'c++')), '-std=c++20', '-Wall', '-Wextra', '-Wno-format-security',
                    *shlex.split(os.environ.get('CXXFLAGS', '')), '-I', str(package), str(source), '-o', temporary + '/lines'], check=True)
    sys.exit(subprocess.run([temporary + '/lines']).returncode)
