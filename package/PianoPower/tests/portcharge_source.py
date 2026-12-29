# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""The charger worker's own code, cut out of PianoPower.cpp for portcharge_host.cpp: nothing is retyped, so the test runs what ships."""
import pathlib
import re
import sys

source, out = pathlib.Path(sys.argv[1]).read_text(), pathlib.Path(sys.argv[2])


def between(start, end, keep_end=True):
    at = source.index(start)
    stop = source.index(end, at)
    return source[at:stop + (len(end) if keep_end else 0)] + "\n"


def function(name, optional=False):
    found = re.search(r"^[\w :*]+ PianoPower::" + name + r"\([^;{]*\)(?: const)?\n\{", source, re.M)
    if not found:
        if optional:
            return ""
        raise SystemExit(f"PianoPower::{name} not found")
    return source[found.start():source.index("\n}\n", found.end()) + 3]


(out / "portcharge_types.inc").write_text(
    between("struct SourcePower {", "SourcePower gSourcePower;") +
    between("struct CpSession {", "constexpr size_t kPumpText", False) +
    between('extern "C" uint32_t piano_power_offer_poll(void)', "\n}\n"))
logged = re.search(r"^static bool panLogged.*$", source, re.M)
(out / "portcharge_code.inc").write_text((logged.group() + "\n" if logged else "") + "".join(
    function(n) for n in ("cancelPan", "requeuePan", "serviceMca", "pumpMca", "cpAnswered", "filterCpWrites", "relinkMca",
                          "sourceSettleView", "channelReceive")) +
    "".join(function(n, True) for n in ("panUnanswered", "pumpCharger")))
(out / "portcharge_pen.inc").write_text(function("servicePen", True))
votes = function("publishVotes", True)
(out / "portcharge_votes.inc").write_text(
    "#define PORTCHARGE_VOTES 1\n" + between("static const char *iclVote(", "\n}\n") + votes if votes else "")
(out / "portcharge_next.inc").write_text(
    between("if (fCycleDue && fCycleDue < next) next = fCycleDue;", "if (fPolicyOn && now + floorMs < next) next = now + floorMs;"))
(out / "portcharge_fwset.inc").write_text(
    between("const PianoFwSet *fw = piano_fwset_active();", "\n}\n", False))
last = re.search(r"^  if \(!gMippsKeys\.count && .*$", source, re.M)
(out / "portcharge_admission.inc").write_text((last.group() + "\n" if last else "") + between("o.mippsRequired = ", ";"))
