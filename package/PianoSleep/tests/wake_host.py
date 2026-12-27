# SPDX-License-Identifier: GPL-2.0-or-later
"""Run on an isolated, already applied source tree. No kernel execution."""
import pathlib
import subprocess
import sys
import tempfile

here = pathlib.Path(__file__).resolve().parent
tree = pathlib.Path(sys.argv[1])
arm = tree / "osfmk/arm64"
pm = (arm / "piano_pm.c").read_text() if "idle" in sys.argv or "supply" in sys.argv else ""


def function(name, src=pm):
    start = src.index("\n" + name + "(")
    return src[src.rindex("\n", 0, start) + 1:src.index("\n}", start) + 3]


def run(source, includes):
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp)
        for name, body in includes.items():
            (path / name).write_text(body)
        subprocess.run(["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(path), "-I", str(arm), str(here / source),
                        "-o", str(path / "host")], check=True)
        subprocess.run([path / "host"], check=True)


if "idle" in sys.argv[2:]:
    names = ("piano_idle_gate_every_cpu_up", "piano_idle_live_level", "piano_cpuidle_level",
             "piano_cpuidle_set_level", "piano_pm_domains_setup", "piano_idle_start_mode",
             "piano_idle_gate_tick", "piano_idle_launchd", "piano_idle_primes", "piano_cpuidle_init",
             "piano_idle_cpu_setup", "piano_domain_until", "piano_idle_pick", "piano_cpuidle_enter")
    vm = (tree / "osfmk/vm/vm_resident.c").read_text()
    assert vm.count("piano_idle_launchd();") == 1
    assert vm.rindex("vm_page_unlock_queues();", 0, vm.index("piano_idle_launchd();")) < vm.index(
        "piano_idle_launchd();") < vm.index('"piano-mem-row"')
    assert pm.count("piano_pm_call(PSCI_SET_SUSPEND_MODE,") == 1
    assert "piano_pm_call(PSCI_SET_SUSPEND_MODE," in function("piano_idle_start_mode")
    assert pm.count("piano_idle_gate_arm(") == 1 and "piano_idle_gate_arm(" in function("piano_idle_launchd")
    assert "piano_pm_domains_setup(" in function("piano_sleep_init")
    assert "piano_idle_osi_wanted(" in function("piano_pm_domains_setup")
    assert "piano_idle_live_level(max)" in function("piano_cpuidle_enter")
    assert "piano_park_level" in function("piano_park_here")
    run("idle_gate_host.c", {
        "piano_prime_idle.h": (tree / "osfmk/kern/piano_prime_idle.h").read_text(),
        "structures.inc": pm[pm.index("struct piano_idle_cpu {"):pm.index("\nbool piano_cpuidle_on;")],
        "gate.inc": "\n".join(map(function, names)),
    })

if "supply" in sys.argv[2:]:
    clocked = "uint64_t frq" in function("piano_wake_poll")
    latched = "bool supply" in function("piano_wake_poll")
    poll = "piano_wake_poll(b, " + "true, " * latched + "1000, &now)" if clocked else "piano_wake_poll(b)"
    code = "static uint64_t tick;\n"
    if latched:
        # k27 0206 also latches these sources by their PMIC interrupts (tooling/k27/test-piano-suspend.py). The levels read here
        # are what a suspend without them has: nothing arms.
        code += """
typedef int boolean_t;
#define PIANO_PON_KPDPWR 0x80
#define PIANO_PON_RESIN 0x40
#define PIANO_USBIN_PLUG_BIT 0x10
static uint8_t piano_spmi_quieted[1];
static struct { int apid; } piano_wake_pon, piano_wake_usbin;
static bool piano_spmi_bus_take(boolean_t *i) { *i = 1; return true; }
static void piano_spmi_bus_give(boolean_t i) { assert(i); }
static bool piano_spmi_wake_arm(void *w, uint8_t bits, uint8_t high, uint8_t low)
{ (void)w; (void)bits; (void)high; (void)low; return false; }
"""
    if clocked:
        code += "static uint64_t piano_counter(void) { return tick; }\n"
    if "\npiano_supply_read(" in pm:
        code += function("piano_supply_read")
    code += function("piano_wake_baseline") + function("piano_wake_poll")
    code += ("static int observe(struct piano_pm_wake *b, uint64_t now) "
             "{ tick = now; return " + poll + "; }\n")
    run("supply_host.c", {"poll.inc": code})

if "charge" in sys.argv[2:]:
    power = (tree / "package/PianoPower/PianoPower.cpp").read_text()
    assert 'setProperty("PianoLastCharge"' in power, 'no completed session survives reconnect'
    header = tree / "package/PianoPower/ChargeHistory.h"
    code = f'#include "{header.resolve()}"\nusing pianopower::ChargeHistory;\n'
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp)
        (path / "session.inc").write_text(code)
        subprocess.run(["clang++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(path), str(here / "charge_session_host.cpp"),
                        "-o", str(path / "charge")], check=True)
        subprocess.run([path / "charge"], check=True)

if "display" in sys.argv[2:]:
    import re
    power = (tree / "package/PianoPower/PianoPower.cpp").read_text()
    body = power.split("void PianoPower::wakeOnPlug(", 1)[1].split("\n}", 1)[0]
    clock = re.search(r'in.nowMs = (.*?);', body)[1]
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp)
        helper = ""
        if "sessionTimeMs()" in clock:
            start = power.index("uint64_t sessionTimeMs()")
            helper = power[start:power.index("\n}", start) + 2]
        (path / "clock.inc").write_text(helper + "\nuint64_t policyClock(uint64_t now) { (void)now; return " + clock + "; }")
        subprocess.run(["clang++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(path), "-I", str(here.parents[1] / "PianoPower"),
                        str(here / "wake_on_plug_host.cpp"), "-o", str(path / "display")], check=True)
        subprocess.run([path / "display"], check=True)
