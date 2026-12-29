# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the production PAS, charger poll and GLINK dispatch paths for a host build with IOKit adapters."""

import json
from pathlib import Path
import sys

path = Path(sys.argv[1])
source = path.read_text()


def emit(path, source, start, end):
    first = source.index("\n" + start) + 1
    last = source.index("\n" + end, first)
    if end == "}":
        last += 2
    line = source.count("\n", 0, first) + 1
    print(f"#line {line} {json.dumps(str(path))}")
    print(source[first:last])


for start, end in (
    ("void say(const char *fmt", "void fail("),
    ("bool begin(int step", "void note("),
    ("bool readCmdDb(", "}"),
    ("bool soccpProxy(", "// SMP2P with the SoCCP"),
    ("const Sm8750RpmhIo kAdspIccIo", "// ---- secure world calls"),
    ("template <typename F> bool secure(", "bool shutdownPas("),
    ("int startImageHeld(", "int startImage("),
    ('extern "C" const char *piano_adsp_stage_name(', "}"),
):
    emit(path, source, start, end)

# Include the real queue, doorbell wakeup, service loop and TX pump.
for start, end in (
    ("constexpr uint32_t kEvSmp2p =", "// The IPCC receive"),
    ("constexpr unsigned kClients =", "static_assert(kClients"),
    ("struct Message {", "// Health (piano_adsp_health)"),
    ("volatile uint32_t gTracePort;", "void traceBell("),
    ("void wake(uint32_t bits)", "}"),
    ("void pumpSends();", "// Runs events until"),
    ("void pumpSends() {", "}"),
):
    emit(path, source, start, end)
print("}  // namespace")
for name in ("piano_adsp_send_keep", "piano_adsp_send"):
    emit(path, source, 'extern "C" int ' + name + '(', "}")
power = path.with_name("PianoPower.cpp")
emit(power, power.read_text(), 'extern "C" uint32_t piano_power_offer_poll(', "}")
print("namespace {")

# Run the DSP thread from the SoCCP startup call through its real waits.
print("void runSoccpThread(bool dsp) {")
first = source.index("    startSoccp(dsp);")
print(source[first:source.index("\n}", first) + 2])
