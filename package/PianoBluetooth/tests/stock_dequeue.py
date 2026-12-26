#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile just the worker's TX dequeue expression against a synthetic tty."""
from pathlib import Path
import subprocess
import sys
import tempfile

driver = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
worker = (driver / 'PianoBluetooth.cpp').read_text()
offset = worker.index('const uint32_t n = fLeScanClamp.hostTxReady()')
dequeue = worker[offset:worker.index('  if (n) {', offset)]
source = r'''
#include "HciH4.h"
#if __has_include("StockH4.h")
#include "StockH4.h"
static pianobt::StockH4 gStock;
#endif
#include <cstdio>
#include <cstring>
using namespace pianobt;
static H4LeScanClamp fLeScanClamp;
static uint8_t gTransportTx[512];
static const uint8_t request[] = {1,0x29,0xfe,7,1,2,1,0,0,0,0};
static size_t cursor, end;
static uint32_t qbt_transport_tx_take(uint8_t *out, uint32_t size) {
  size_t n = end - cursor < size ? end - cursor : size;
  memcpy(out, request + cursor, n);
  cursor += n;
  return uint32_t(n);
}
static unsigned pump() {
''' + dequeue + r'''
  return n;
}
int main() {
  end = 2;
  unsigned first = pump();
  end = sizeof request;
  unsigned second = pump();
  unsigned op = second >= 3 ? le16(gTransportTx + 1) : 0;
  printf("first prefix on wire=%u next length=%u opcode=%04x\n", first, second, op);
  return first || second != 10 || op != 0x2042;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / 'dequeue'
    subprocess.run(['c++', '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I', str(driver), '-x', 'c++', '-', '-o', str(binary)],
                   input=source, text=True, check=True)
    sys.exit(subprocess.run([binary]).returncode)
