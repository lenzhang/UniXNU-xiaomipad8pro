# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic records only. Run directly with -I or emit a fixture with --example ROW."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import unittest


def example(row):
    record = dict(row=row, controls_matched=True, safety_stop=False)
    if row == "ACC1":
        record.update(attended_test_account=True, policy_isolated=True, clock_ok=True, link_ok=True,
                      non_adp=True, approved_free_app=True, challenge_loop=False, security_change=False)
        for name in ("login", "two_factor", "registration", "push", "calendar", "drive", "photos", "store"):
            record[name] = dict(complete=True, elapsed_ms=250, error="none")
        record["push"]["received"] = True
        for name in ("calendar", "drive", "photos"):
            record[name].update(remote_read=True, return_read=True)
        record["store"].update(enumerated=True, downloaded=True, opened=True, relaunched_after_restart=True)
    elif row == "ACC2":
        record.update(disposable=True, wrong_password_denied=True, locked_denied=True,
                      authorized_change=True, old_password_denied=True, logout=True,
                      reboot=True, own_readback=True, cross_user_denied=True,
                      unauthorized_success=False, data_loss=False,
                      software_token="verified", volume_owner="verified", reference_keys="verified")
    elif row == "NET2":
        record.update(ble_reliable=True, consenting_peer=True, choices_matched=True,
                      settings_restored=True, unintended_visibility=False, en0_stable=True,
                      reconnected=True, sleep_wake=True, discovered=True, discovery_ms=450,
                      airlink_data_observed=True,
                      idle_wakes=0, idle_seconds=60, ping_sent=50, ping_lost=0, mbps=12.5)
        for direction in ("sent", "received"):
            record[direction] = []
            for i in range(5):
                digest = hashlib.sha256(f"example-{direction}-{i}".encode()).hexdigest()
                record[direction].append(dict(expected=digest, readback=digest))
    else:
        raise ValueError("use ACC1, ACC2 or NET2")
    return record


def evaluate(data):
    return subprocess.run([sys.executable, "-I", "-B", str(Path(__file__).with_name("service_readiness.py"))],
                          input=data, capture_output=True, check=False)


class ServiceTests(unittest.TestCase):
    def check(self, record, verdict, label):
        result = evaluate(json.dumps(record).encode())
        self.assertEqual(result.stderr, b"")
        self.assertEqual(result.returncode, 0 if verdict == "PASS" else 1)
        self.assertIn(f"{verdict} {label}\n".encode(), result.stdout)

    def test_complete(self):
        for row in ("ACC1", "ACC2", "NET2"):
            self.check(dict(example(row), extra={"optional": True}), "PASS", row)

    def test_prompt_or_discovery_only(self):
        for row in ("ACC1", "ACC2", "NET2"):
            self.check(dict(row=row, prompt=True, discovered=True), "VOID", row)

    def test_prerequisites(self):
        for name in ("clock_ok", "link_ok", "policy_isolated", "attended_test_account", "non_adp"):
            self.check({**example("ACC1"), name: False}, "VOID", name)
        for name in ("ble_reliable", "choices_matched", "controls_matched"):
            self.check({**example("NET2"), name: False}, "VOID", name)

    def test_service_errors(self):
        for name, error in (("push", "unavailable"), ("login", "locked"), ("drive", "offline"),
                            ("calendar", "time"), ("photos", "denied"), ("store", "unsupported")):
            record = example("ACC1")
            record[name]["error"] = error
            self.check(record, "FAIL", name)

    def test_incomplete_round_trip(self):
        for name, flag in (("login", "complete"), ("registration", "complete"), ("two_factor", "complete"),
                           ("push", "received"), ("calendar", "remote_read"), ("drive", "return_read"),
                           ("photos", "return_read"), ("store", "enumerated"), ("store", "opened"),
                           ("store", "downloaded"), ("store", "relaunched_after_restart")):
            record = example("ACC1")
            record[name][flag] = False
            self.check(record, "FAIL", name)
            del record[name][flag]
            self.check(record, "VOID", name)

    def test_measurements(self):
        for value in (True, -1, "250", None, float("inf"), float("nan")):
            record = example("ACC1")
            record["push"]["elapsed_ms"] = value
            self.check(record, "VOID", "push")
        for name, value in (("idle_wakes", -1), ("ping_sent", 0), ("ping_lost", 51),
                            ("discovery_ms", False), ("idle_seconds", 0), ("mbps", "fast")):
            self.check({**example("NET2"), name: value}, "VOID", name)

    def test_ownership_open(self):
        for name in ("software_token", "volume_owner", "reference_keys"):
            self.check({**example("ACC2"), name: "unsupported"}, "OPEN", name)
        for name in ("authorized_change", "logout", "reboot", "own_readback"):
            self.check({**example("ACC2"), name: False}, "FAIL", name)

    def test_stop(self):
        for row, name in (("ACC1", "challenge_loop"), ("ACC1", "security_change"),
                          ("ACC2", "unauthorized_success"), ("ACC2", "data_loss"),
                          ("NET2", "unintended_visibility"), ("NET2", "safety_stop")):
            self.check({**example(row), name: True, "controls_matched": False}, "STOP", name)
        for name in ("wrong_password_denied", "locked_denied", "cross_user_denied", "old_password_denied"):
            self.check({**example("ACC2"), name: False}, "STOP", name)

    def test_station(self):
        for name in ("en0_stable", "reconnected", "sleep_wake", "discovered"):
            self.check({**example("NET2"), name: False}, "FAIL", name)
        self.check(dict(example("NET2"), settings_restored=False), "STOP", "settings_restored")
        self.check(dict(example("NET2"), ping_lost=50), "FAIL", "ping_lost")
        self.check(dict(example("NET2"), mbps=0), "FAIL", "mbps")

    def test_transfer_without_airlink_evidence(self):
        # Successful transfers over an unknown route cannot qualify the peer path.
        record = example("NET2")
        record["airlink_data_observed"] = False
        self.check(record, "VOID", "airlink_data_observed")
        del record["airlink_data_observed"]
        self.check(record, "VOID", "airlink_data_observed")

    def test_both_directions(self):
        for name in ("sent", "received"):
            record = example("NET2")
            pairs = record[name]
            pairs[-1]["readback"] = "a" * 64
            self.check(record, "FAIL", name)
            pairs[-1] = dict(expected="", readback="")
            self.check(record, "VOID", name)
            del pairs[-1]["readback"]
            self.check(record, "VOID", name)
            pairs.pop()
            self.check(record, "VOID", name)

    def test_no_echo(self):
        marker = "invented-private-value"
        record = example("ACC1")
        record[marker] = {"note": marker}
        record["store"]["error"] = marker
        for data in (json.dumps(record).encode(), json.dumps(dict(row=marker)).encode(),
                     b'{"row":"ACC1","row":"ACC2"}', b'{"row":[]}', b'\xff', marker.encode()):
            result = evaluate(data)
            self.assertEqual(result.returncode, 1)
            self.assertNotIn(marker.encode(), result.stdout)
            self.assertEqual(result.stderr, b"")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--example":
        print(json.dumps(example(sys.argv[2]), indent=2))
    else:
        unittest.main()
