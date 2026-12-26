#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""No kext writes GICD_ISENABLER / GICD_ICENABLER itself.

ArmCpu keeps two owners per interrupt line, the driver (armcpu_spi_mask) and its storm guard (docs/power-irq.md §2.5). A direct write
is unknown to both: the end of a guard's pause would enable the line again. Reading the registers is allowed.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
ENABLE = r'(?:gicdI[sc]enabler|k(?:Set|Clear)Enable\b|GICD_I[SC]ENABLER|0x1[08]0\s*\+\s*(?:4\s*\*|kWord)|0x1[08]0U?\s*\)?\s*\+\s*\(\w+\s*/\s*32\))'
READ = re.compile(r'(?:\brd32|\bread32)\s*\(|constexpr uint32_t kEnabled\b')


def writers(text):
    """(line number, line) of every use of an enable register's address outside comments that is not a read."""
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m[0]), text, flags=re.DOTALL)
    lines = [re.sub(r'"(?:\\.|[^"\\])*"', '""', re.sub(r'//.*', '', line)) for line in text.split('\n')]
    return [(n, line.strip()) for n, line in enumerate(lines, 1) if re.search(ENABLE, line) and not READ.search(line)]


def main():
    for bad in ('  wr32(gicd + gicdIcenabler(id), gicdBit(id));', '  wr32(gicd + gicdIsenabler(id), gicdBit(id));',
                '  const uint32_t reg = enable ? 0x100 + 4 * (intid / 32) : other;', '  pianoirq::wr32(gic + kSetEnable, kBit);'):
        assert writers(bad), bad
    for good in ('  // wr32(gicd + gicdIcenabler(id), 1)', '  const uint32_t en = (read32(cookie, GICD, 0x100 + 4 * w) >> b) & 1u;',
                 '  armcpu_spi_mask(id, true);'):
        assert not writers(good), good
    found, seen = [], 0
    for path in sorted((ROOT / 'package').rglob('*')):
        if path.suffix not in ('.c', '.cpp', '.h', '.inc') or 'tests' in path.parts or not path.is_file():
            continue
        text = path.read_text(errors='replace')
        if 'kGicd' not in text and 'GICD' not in text and 'armcpu_spi' not in text:
            continue
        seen += 1
        found += [f'{path.relative_to(ROOT)}:{n}: {line}' for n, line in writers(text)]
    if found:
        print('an interrupt line is switched past ArmCpu (use armcpu_spi_mask):', *found, sep='\n  ')
        return 1
    assert seen >= 10, seen
    print(f'PASS: {seen} sources that use the GIC, none writes an enable register')
    return 0


if __name__ == '__main__':
    sys.exit(main())
