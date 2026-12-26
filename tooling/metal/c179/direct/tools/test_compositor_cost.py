#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""compositor-cost.py's rows of a process that never stops drawing, on made-up lines."""
import importlib.util
import tempfile
from pathlib import Path

spec = importlib.util.spec_from_file_location("cost", Path(__file__).resolve().parents[1] / "compositor-cost.py")
cost = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cost)


def side(cold_heap, warm_heap, left=0, scenes=("weather_cold", "weather_warm")):
    heap = {"weather_cold": cold_heap, "weather_warm": warm_heap}
    lines = "".join(
        f"compositor-cost scene={scene} frames=900 in_flight=2 size=1x1 failed=0 motion_mib=54.0 motion_heap_mib={heap[scene]} slow_mib=54.0 "
        f"slow_heap_mib={heap[scene]} rest_mib=6.0 rest_heap_mib={heap[scene]} frees_refused=4 refused_left={left}\n" for scene in scenes)
    with tempfile.NamedTemporaryFile("w") as file:
        file.write(lines)
        file.flush()
        return cost.read(file.name)


def over(old, new):
    return [name for name, *_, holds in cost.compare(old, new) if not holds]


good, graphs = side(17.6, 12.9), side(71.2, 12.8)    # the measured pair: without and with the compiler's graphs kept
row = "weather_cold/2 heap over warm"
assert over(good, good) == [], over(good, good)
assert over(graphs, good) == [], over(graphs, good)
assert over(graphs, graphs) == [row], over(graphs, graphs)    # a defect the installed bundle has too
assert row in over(good, graphs) and "weather_cold/2 motion_heap_mib" in over(good, graphs)
assert over(good, side(17.6, 12.9, left=1)) == ["weather_cold/2 refused_left", "weather_warm/2 refused_left"]
assert row in over(good, side(17.6, 12.9, scenes=("weather_cold",)))    # nothing to compare with is no pass
print("PASS compositor cost rows")
