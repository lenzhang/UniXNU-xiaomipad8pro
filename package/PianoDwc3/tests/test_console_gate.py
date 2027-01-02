#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The kernel console on the USB port asks for no password: whoever holds the other end of the cable reads no memory and starts no
panic, unless the tablet was started for development (piano-usb-shell=1). The monitor's own function runs here, cut from the source."""
import re
import subprocess
import tempfile
from pathlib import Path

source = (Path(__file__).resolve().parents[1] / 'PianoDwc3.cpp').read_text()
word = re.search(r'^(?:static |inline )*bool word\(.*?^\}\n', source, re.M | re.S)[0]
start = source.index('if (word(s, "help")')
monitor = source[start:source.index('\n}\n', start)]
help_text = monitor[monitor.index('{') + 1:monitor.index('} else if (word(s, "log"))')]
# The branches with a body of their own here: the help, memory and the panic. Every other command is only named.
branches = re.findall(r'else if \(((?:gArgs\.\w+ && )?word\(s, "(peek|poke|panic|args|reset)"\))\)', monitor)
assert [name for _, name in branches] == ['peek', 'poke', 'args', 'reset', 'panic'], branches
chain = ''.join(f'if ({condition}) return "{name}";\n' for condition, name in branches)

program = r'''
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
static struct { uint32_t shell, poke; } gArgs;
static std::string out;
__attribute__((format(printf, 1, 2))) static void cprintf(const char *fmt, ...)
{
  char text[8192];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(text, sizeof text, fmt, ap);
  va_end(ap);
  out += text;
}
''' + word + 'static std::string run(const char *s)\n{\n' + chain + 'return "unknown";\n}\nstatic void help()\n{\n' + help_text + r'''}
int main()
{
  for (uint32_t shell : {0u, 1u}) {
    gArgs = {shell, 0};
    out.clear();
    help();
    assert(run("peek 0x80000000 256") == (shell ? "peek" : "unknown"));
    assert(run("panic") == (shell ? "panic" : "unknown"));
    assert(run("args") == "args" && run("reset fastboot") == "reset");
    assert((out.find("peek PA") != std::string::npos) == (shell != 0));
    assert((out.find("panic on purpose") != std::string::npos) == (shell != 0));
    assert(out.find("ioreg [depth]") != std::string::npos);
  }
}
'''


def passes(text):
    with tempfile.TemporaryDirectory() as scratch:
        path, binary = Path(scratch) / 'test.cpp', Path(scratch) / 'test'
        path.write_text(text)
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-fsanitize=address,undefined', path, '-o', binary], check=True)
        return subprocess.run([binary], capture_output=True).returncode == 0


assert passes(program)
for name in ('peek', 'panic'):   # the control: the command as it was, for everybody
    assert not passes(program.replace(f'gArgs.shell && word(s, "{name}")', f'word(s, "{name}")'))
print('console gate: memory and panic only with piano-usb-shell=1')
