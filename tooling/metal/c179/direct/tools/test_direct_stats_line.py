#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Format the Direct 10 s batch line exactly as DirectCommands.inc does, then parse every field."""

import io
import json
import re
import shutil
import subprocess
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import direct_stats_line as dsl  # noqa: E402

COMMANDS = HERE.parent / "DirectCommands.inc"
ENGINE = HERE.parents[2] / "direct-a830" / "render" / "DirectRenderEngine.hpp"


def batch_stats_members() -> set:
    text = ENGINE.read_text()
    body = text[text.index("struct BatchStats {"):]
    body = body[:body.index("\n};")]
    members = set()
    for declaration in re.findall(r"^\s*uint64_t ([^;\[]+)(?:\[[^\]]*\])?(?:\s*=\s*[^;]*)?;", body, re.M):
        for item in declaration.split(","):
            members.add(item.split("=")[0].strip())
    return members


class DirectStatsLineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fmt, cls.args = dsl.extract_format(COMMANDS.read_text())

    def test_format_names_match_arguments(self):
        names = re.findall(r"([a-z_][a-z0-9_]*)=%\{public\}llu", self.fmt)
        self.assertEqual(self.fmt.count("%"), len(names), "every specifier is a name=%{public}llu pair")
        self.assertEqual(names, self.args, "each name= is followed by the BatchStats member of that name")
        self.assertTrue(self.fmt.startswith(dsl.PREFIX))

    def test_old_fields_first_new_fields_appended(self):
        self.assertEqual(tuple(self.args), dsl.FIELDS)
        self.assertEqual(tuple(self.args[:len(dsl.OLD_FIELDS)]), dsl.OLD_FIELDS)
        self.assertEqual(len(set(self.args)), len(self.args))

    def test_arguments_are_batch_stats_members(self):
        missing = set(self.args) - batch_stats_members()
        self.assertFalse(missing, f"not BatchStats members: {sorted(missing)}")

    def test_format_then_parse_every_field(self):
        values = [(i + 1) * 1000003 + (1 << 40 if name.endswith("_bytes") else 0) for i, name in enumerate(self.args)]
        message = dsl.format_line(self.fmt, values)
        shown = ("2026-12-23 20:10:00.000000+0800 0x1a2b     Default     0x0                  123    0    "
                 "WindowServer: (piano_direct) [com.unixnu.piano.direct:submit] " + message)
        self.assertTrue(dsl.is_batch_line(shown))
        parsed = dsl.parse_line(shown)
        self.assertEqual(list(parsed), list(dsl.FIELDS))
        self.assertEqual(parsed, dict(zip(self.args, values)))
        # Older consumers search one name=value at a time: each name matches only itself, and the
        # appended fields add no hit to a naive substring search for any name (batched_passes= was
        # already a suffix of unbatched_passes= before them).
        old_part = message[:message.index(" " + dsl.NEW_FIELDS[0] + "=")]
        for name, value in zip(self.args, values):
            hits = re.findall(rf"(?<![a-z0-9_]){name}=(\d+)", message)
            self.assertEqual(hits, [str(value)], name)
            expected = old_part.count(f"{name}=") if name in dsl.OLD_FIELDS else 1
            self.assertEqual(message.count(f"{name}="), expected, f"{name}= gains no naive match")

    @unittest.skipUnless(shutil.which("xcrun"), "needs the macOS toolchain")
    def test_os_log_call_compiles_and_c_formatting_matches(self):
        """The verbatim os_log call passes clang's os_log format check; printf renders the same line."""
        call = dsl.extract_call(COMMANDS.read_text())
        members = "".join(f" uint64_t {name};" for name in self.args)
        values = [(i + 7) * 999983 for i in range(len(self.args))]
        init = ", ".join(f"{v}ull" for v in values)
        printf_call = call.replace("os_log(log, ", "std::printf(").replace("%{public}llu", "%llu")
        source = f"""#include <os/log.h>
#include <cstdint>
#include <cstdio>
struct S {{{members} }};
void logged(const S& s) {{ static os_log_t log = os_log_create("test", "submit");
{call}
}}
int main() {{ const S s{{{init}}};
{printf_call}
    return 0; }}
"""
        with TemporaryDirectory() as work:
            path = Path(work) / "line.mm"
            path.write_text(source)
            build = subprocess.run(["xcrun", "--sdk", "macosx", "clang++", "-std=c++20", "-Wformat", "-Werror",
                                    "-framework", "Foundation", str(path), "-o", str(Path(work) / "line")],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(Path(work) / "line")], capture_output=True, text=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout, dsl.format_line(self.fmt, values))
        self.assertEqual(dsl.parse_line(run.stdout), dict(zip(self.args, values)))

    def test_other_direct_lines_are_not_batch_lines(self):
        self.assertFalse(dsl.is_batch_line("native-metal direct: fence_wait_calls=1 fence_poll_calls=2"))
        self.assertFalse(dsl.is_batch_line("unrelated batched_jobs=1"))

    def test_cli_prints_one_json_row_per_batch_line(self):
        values = list(range(len(self.args)))
        log = "x native-metal direct: fence_wait_calls=4\n" + "y " + dsl.format_line(self.fmt, values) + "\n"
        result = subprocess.run([sys.executable, "-I", str(HERE / "direct_stats_line.py")], input=log,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(rows, [dict(zip(self.args, values))])


if __name__ == "__main__":
    unittest.main()
