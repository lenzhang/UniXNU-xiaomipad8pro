# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Score one sanitized observation from stdin. Never emit input strings or a traceback."""
import json
import math
import re
import sys


def number(value):
    return (type(value) is int or (type(value) is float and math.isfinite(value))) and value >= 0


def flags(record, names, failure, expected=True):
    for name in names:
        value = record.get(name)
        if type(value) is not bool:
            yield "VOID", name
        elif value is not expected:
            yield failure, name


def account(record):
    yield from flags(record, ("challenge_loop", "security_change"), "STOP", False)
    yield from flags(record, ("attended_test_account", "policy_isolated", "clock_ok", "link_ok",
                              "non_adp", "approved_free_app"), "VOID")
    stages = {
        "login": (), "two_factor": (), "registration": (), "push": ("received",),
        "calendar": ("remote_read", "return_read"), "drive": ("remote_read", "return_read"),
        "photos": ("remote_read", "return_read"),
        "store": ("enumerated", "downloaded", "opened", "relaunched_after_restart"),
    }
    for name, required in stages.items():
        stage = record.get(name)
        if not isinstance(stage, dict) or not number(stage.get("elapsed_ms")) or not stage.get("error"):
            yield "VOID", name
        elif stage["error"] != "none" or stage.get("complete") is False:
            yield "FAIL", name
        else:
            missing = list(flags(stage, ("complete", *required), "FAIL"))
            if missing:
                yield missing[0][0], name


def local(record):
    yield from flags(record, ("disposable",), "VOID")
    yield from flags(record, ("unauthorized_success", "data_loss"), "STOP", False)
    yield from flags(record, ("wrong_password_denied", "locked_denied", "old_password_denied",
                              "cross_user_denied"), "STOP")
    yield from flags(record, ("authorized_change", "logout", "reboot", "own_readback"), "FAIL")
    for name in ("software_token", "volume_owner", "reference_keys"):
        state = record.get(name)
        if state == "unsupported":
            yield "OPEN", name
        elif state != "verified":
            yield "FAIL" if state == "failed" else "VOID", name


def transfers(pairs):
    if not isinstance(pairs, list) or len(pairs) < 5:
        return "VOID"
    for pair in pairs:
        if not isinstance(pair, dict):
            return "VOID"
        expected, actual = pair.get("expected"), pair.get("readback")
        if not all(isinstance(d, str) and re.fullmatch("[0-9a-fA-F]{64}", d) for d in (expected, actual)):
            return "VOID"
        if expected.lower() != actual.lower():
            return "FAIL"
    return "PASS"


def peer(record):
    yield from flags(record, ("unintended_visibility",), "STOP", False)
    yield from flags(record, ("settings_restored",), "STOP")
    yield from flags(record, ("ble_reliable", "consenting_peer", "choices_matched"), "VOID")
    yield from flags(record, ("en0_stable", "reconnected", "sleep_wake", "discovered"), "FAIL")
    for name in ("idle_wakes", "ping_sent", "ping_lost"):
        value = record.get(name)
        if type(value) is not int or value < 0 or (name == "ping_sent" and not value):
            yield "VOID", name
    sent, lost = record.get("ping_sent"), record.get("ping_lost")
    if type(sent) is int and type(lost) is int and sent > 0 and lost >= sent:
        yield "FAIL" if lost == sent else "VOID", "ping_lost"
    for name in ("idle_seconds", "discovery_ms", "mbps"):
        if not number(record.get(name)) or (name == "idle_seconds" and not record[name]):
            yield "VOID", name
    if record.get("mbps") == 0:
        yield "FAIL", "mbps"
    directions = {name: transfers(record.get(name)) for name in ("sent", "received")}
    for name, result in directions.items():
        if result != "PASS":
            yield result, name
    # Exact files can also arrive over infrastructure. Require attribution
    # for a successful transfer, without masking a measured content failure.
    if all(result == "PASS" for result in directions.values()):
        yield from flags(record, ("airlink_data_observed",), "VOID")


def unique(items):
    obj = {}
    for key, value in items:
        if key in obj:
            raise ValueError
        obj[key] = value
    return obj


def score(record):
    for row, check in (("ACC1", account), ("ACC2", local), ("NET2", peer)):
        if isinstance(record, dict) and record.get("row") == row:
            issues = [*flags(record, ("safety_stop",), "STOP", False),
                      *flags(record, ("controls_matched",), "VOID"), *check(record)]
            priority = ("STOP", "VOID", "FAIL", "OPEN")
            result = min((v for v, _ in issues), key=priority.index, default="PASS")
            return [(result, row), *issues]
    return [("VOID", "input")]


if __name__ == "__main__":
    try:
        report = score(json.load(sys.stdin.buffer, object_pairs_hook=unique))
    except (ValueError, RecursionError, OSError):
        report = [("VOID", "input")]
    for verdict, field in report:
        print(verdict, field)
    sys.exit(0 if report[0][0] == "PASS" else 1)
