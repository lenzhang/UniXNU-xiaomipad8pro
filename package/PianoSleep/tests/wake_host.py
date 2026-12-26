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
    run("idle_gate_host.c", {"tick.inc": function("piano_idle_gate_tick")})
    assert "piano_idle_launchd();" in (tree / "osfmk/vm/vm_resident.c").read_text()
    assert "thread_call_enter_delayed" in function("piano_idle_launchd")
    assert "thread_call_enter_delayed(piano_idle_gate_call" not in function("piano_cpuidle_init")
    assert "piano_pm_call(PSCI_SET_SUSPEND_MODE" not in function("piano_pm_domains_setup")

if "supply" in sys.argv[2:]:
    clocked = "uint64_t frq" in function("piano_wake_poll")
    poll = "piano_wake_poll(b, 1000, &now)" if clocked else "piano_wake_poll(b)"
    code = "static uint64_t tick;\n"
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
    start = power.index("struct ChargeHistory {")
    code = power[start:power.index("\n};", start) + 3]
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
