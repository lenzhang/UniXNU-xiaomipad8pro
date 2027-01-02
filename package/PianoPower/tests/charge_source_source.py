# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""The charger worker's decision and publication, cut out of PianoPower.cpp for charge_source_host.cpp beside portcharge_source.py's
transport: nothing is retyped, so the test runs what ships. A tree without a piece gets an empty one."""
import pathlib
import re
import sys

source, out = pathlib.Path(sys.argv[1]).read_text(), pathlib.Path(sys.argv[2])


def function(name, optional=False):
    found = re.search(r"^(?:__attribute__\(\(noinline\)\) )?[\w :*]+[ *]PianoPower::" + name + r"\([^;{]*\)(?: const)?\n\{", source, re.M)
    if not found:
        if optional:
            return ""
        raise SystemExit(f"PianoPower::{name} not found")
    return source[found.start():source.index("\n}\n", found.end()) + 3] + "\n"


awake = re.search(r"^static IOPMDriverAssertionID gAwakeId;.*?^\}\n", source, re.M | re.S)
(out / "charge_source_code.inc").write_text((awake.group() + "#define KEEP_AWAKE 1\n" if awake else "") + "".join(
    [function("recordCharge"), function("setHold"), function("stepPolicy"), function("stepQuiet"), function("publishBattery"),
     function("debounceExternal"), function("heatPacks", True), function("heatOthers", True)]))
# mipps_attach_host.cpp's: the authentication's whole way from the attach to ordinary PD
(out / "mipps_attach_code.inc").write_text("".join(function(n, True) for n in (
    "mippsWait", "mippsEligibleNow", "mippsFirstTurn", "mippsResultCurrent", "mippsExchangeCurrent", "mippsFailedCurrent", "serviceMipps",
    "mippsText", "cpMcaAuthPending", "cpMcaAuthCurrent", "cpStandardCurrent", "buckStandardCurrent", "offerFirmwarePdos",
    "pumpText", "pumpInputMw", "runCpSession", "followOffers")))
