#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The Direct statistics dump parser against a dump from the host bundle case dm-127, and the dump's
keys against the table in docs/drivers/gpu-userspace.md ("Direct statistics on demand")."""

import re
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import direct_stats  # noqa: E402

FIXTURE = HERE / "fixtures" / "direct_stats" / "dm127-host.txt"
DOCS = HERE.parents[4] / "docs" / "drivers" / "gpu-userspace.md"
COMMON = {"v", "pid", "proc", "group"}


def documented_keys():
    """{group: {key}} from the "Groups and keys" table."""
    text = DOCS.read_text()
    start = text.index("**Groups and keys.**")
    keys = {}
    for line in text[start:].splitlines()[2:]:
        if not line.startswith("|"):
            if keys:
                break
            continue
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        if cells[0] in ("group", "---"):
            continue
        keys.setdefault(cells[0], set()).update(re.findall(r"`([a-z0-9_]+)`", cells[1]))
    return keys


class DirectStatsTests(unittest.TestCase):
    def setUp(self):
        self.lines = FIXTURE.read_text().splitlines()

    def test_host_dump_keys_match_the_docs(self):
        documented = documented_keys()
        self.assertEqual(set(documented), set(direct_stats.GROUPS))
        dumps = direct_stats.parse(self.lines)
        self.assertEqual(len(dumps), 1)
        dump = dumps[0]
        self.assertTrue(dump["complete"])
        seen = {group: set(fields) - COMMON for group, fields in dump["groups"].items()}
        for queue in dump["queues"]:
            self.assertEqual(set(queue) - COMMON, documented["queue"])
        seen["queue"] = set(dump["queues"][0]) - COMMON
        self.assertEqual(seen, documented)

    def test_values(self):
        dump = direct_stats.parse(self.lines)[0]
        queue = max(dump["queues"], key=lambda q: q["queue"])
        self.assertNotIn("label", queue)
        self.assertEqual(dump["groups"]["end"]["truncated"], 0)
        self.assertEqual(queue["records"], 6)
        self.assertEqual(queue["passes"], [2, 2])
        self.assertEqual(queue["draws"], [24, 24])
        for name in ("encode_us", "submit_us", "schedule_us", "gpu_us", "retire_us", "callback_us", "total_us"):
            self.assertEqual(len(queue[name]), 4)
            self.assertEqual(queue[name], sorted(queue[name]), name)
        for cause in ("replace", "get_bytes", "blit_upload", "blit_readback", "texture_copy", "mipmap", "staging"):
            self.assertEqual(len(dump["groups"]["cpu_copy"][cause]), 4)
        self.assertGreaterEqual(dump["groups"]["cpu_copy"]["replace"][0], 1)
        self.assertIsInstance(dump["groups"]["header"]["uptime_s"], float)
        self.assertEqual(dump["groups"]["end"]["lines"], len([line for line in self.lines if "group=end" not in line
                                                             and "direct_stats " in line]))

    def test_log_prefix_interleaving_and_cadence_lines(self):
        prefixed = []
        other = [line.replace(f"pid={self.pid()}", "pid=7").replace("dump=1", "dump=4") for line in self.lines]
        for mine, theirs in zip(self.lines, other):
            prefixed.append(f"2026-12-23 22:50:01.000 I  WindowServer[1] [com.unixnu.piano.direct:stats] {mine}")
            prefixed.append("2026-12-23 22:50:01.000 I  WindowServer[1] native-metal direct: batched_jobs=1 x=2")
            prefixed.append(theirs)
        dumps = direct_stats.parse(prefixed)
        self.assertEqual([d["pid"] for d in dumps], [self.pid(), 7])
        self.assertEqual([d["dump"] for d in dumps], [1, 4])
        self.assertTrue(all(d["complete"] for d in dumps))
        self.assertEqual(dumps[0]["groups"]["pipeline"], dumps[1]["groups"]["pipeline"] | {"pid": self.pid()})

    def test_errors(self):
        with self.assertRaises(ValueError):
            direct_stats.parse(["direct_stats v=1 pid=1 proc=a group=header junk"])
        with self.assertRaises(ValueError):
            direct_stats.parse(["direct_stats v=2 pid=1 proc=a group=header dump=1"])
        with self.assertRaises(ValueError):
            direct_stats.parse(["direct_stats v=1 pid=1 proc=a group=submit a=1 a=2"])
        with self.assertRaises(ValueError):
            direct_stats.parse(["direct_stats v=1 pid=1 proc=a group=header dump=1",
                                "direct_stats v=1 pid=1 proc=a group=submit a=1",
                                "direct_stats v=1 pid=1 proc=a group=submit a=1"])
        with self.assertRaises(ValueError):
            direct_stats.parse(["direct_stats v=1 pid=1 proc=a group=other"])

    def test_cli(self):
        result = subprocess.run([sys.executable, str(HERE / "direct_stats.py"), str(FIXTURE)],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("queue ", result.stdout)
        self.assertIn("cpu_copy replace", result.stdout)

    def pid(self):
        return direct_stats.parse_line(self.lines[0])["pid"]


if __name__ == "__main__":
    unittest.main()
