# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""PianoPower's own battery publication, cut out of PianoPower.cpp for gauge_owner_host.cpp: nothing is retyped."""
import pathlib
import re
import sys

source, out = pathlib.Path(sys.argv[1]).read_text(), pathlib.Path(sys.argv[2])


def function(name, optional=False):
    found = re.search(r"^[\w :*]+ PianoPower::" + name + r"\([^;{]*\)(?: const)?\n\{", source, re.M)
    if not found:
        if optional:
            return ""
        raise SystemExit(f"PianoPower::{name} not found")
    return source[found.start():source.index("\n}\n", found.end()) + 3] + "\n"


# The publication's own globals; a tree from before GaugeOwner.h has none.
owner = re.search(r"^// The battery publication's gauge half.*?(?=^// ----)", source, re.M | re.S)
(out / "gauge_owner_globals.inc").write_text("#define GAUGE_OWNER 1\n" + owner.group() if owner else "")
(out / "gauge_owner_code.inc").write_text("".join(
    [function("sampleGauges"), function("heatPacks", True), function("givePacks", True), function("publishBattery"), function("debounceExternal")]))
# How startCharger opens the codec: the init, and who owns which field.
start = re.search(r"^  piano_mca_init\(&fMca,.*\n(?:  if \(fGauges\) piano_mca_own\(.*\n)?", source, re.M)
hand = re.search(r"^  if \(\w+(?:\.ok)?\) (?:givePacks\(\)|piano_mca_battery_temperature\(&fMca, 1.*);\n", source, re.M)
(out / "gauge_owner_start.inc").write_text(start.group() + hand.group())
