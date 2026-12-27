# SPDX-License-Identifier: MIT
"""Host tests with synthetic directory records (no AIR or system data)."""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
DISCOVER = TOOLS / "corpus/inventory.py"


def container(*entries):
    directory = b""
    for symbol, kind in entries:
        name = symbol.encode() + b"\0"
        tags = b"NAME" + struct.pack("<H", len(name)) + name + b"TYPE\1\0" + bytes([kind]) + b"ENDT"
        directory += struct.pack("<I", len(tags) + 4) + tags
    header = bytearray(88)
    header[:8] = b"MTLB\0\0\2\0"
    struct.pack_into("<QQQ", header, 16, 92 + len(directory), 88, len(directory))
    return bytes(header) + struct.pack("<I", len(entries)) + directory


class System(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        self.root = self.work / "system"
        self.root.mkdir()
        self.a = self.root / "A/default.metallib"
        self.a.parent.mkdir()
        self.a.write_bytes(container(("shared", 0), ("shared", 1), ("shared", 1), ("repair", 2)))

    def invoke(self, *args, status=0):
        run = subprocess.run([sys.executable, "-B", *args], capture_output=True, text=True)
        self.assertEqual(run.returncode, status, run.stdout + run.stderr)
        return run.stdout

    def scan(self, status=0):
        path = self.work / "manifest.json"
        self.invoke(DISCOVER, "--root", self.root, "--out", path, status=status)
        self.assertNotIn(str(self.work), path.read_text())
        return json.loads(path.read_text())

    def test_discovery(self):
        self.assertNotIn("/A/default.metallib", (TOOLS / "corpus/libraries.txt").read_text())
        (self.root / "B").mkdir()
        (self.root / "B/default.metallib").write_bytes(self.a.read_bytes())
        (self.work / "outside.metallib").write_bytes(self.a.read_bytes())
        (self.root / "link.metallib").symlink_to(self.work / "outside.metallib")
        embedded = container(("embedded", 2))
        (self.root / "dyld_shared_cache_arm64e.01.data").write_bytes(b"stub" + embedded + embedded)
        manifest = self.scan()
        self.assertEqual(manifest, self.scan())
        libs = manifest["libraries"]
        self.assertEqual(len(libs), 4)
        self.assertEqual(len({lib["table"] for lib in libs}), 4)
        self.assertEqual(libs[0]["sha256"], libs[1]["sha256"])
        self.assertEqual([lib["offset"] for lib in libs[2:]], [4, 4 + len(embedded)])
        self.assertEqual(libs[0]["entries"][:3], [["shared", 0], ["shared", 1], ["shared", 1]])

    def test_directory_loss(self):
        (self.root / "empty.metallib").write_bytes(b"")
        (self.root / "zero.metallib").write_bytes(container())
        (self.root / "cut.metallib").write_bytes(self.a.read_bytes()[:-1])
        (self.root / "dyld_shared_cache_arm64e").write_bytes(b"stub" + container())
        libs = self.scan(1)["libraries"]
        self.assertEqual([lib["state"] for lib in libs], ["ok", "parse-loss", "parsed-zero", "empty", "parsed-zero"])
        self.assertEqual(libs[1]["count"], 4)

    def test_default_and_alternate_counts(self):
        from score import reconcile, totals
        lib = self.scan()["libraries"][0]
        lib["options"] = [["repair", "one", "125:33:01000000"]]
        rows = [ok("shared", "fragment"), ok("shared", "vertex"),
                "shared\tfragment\tFAIL\tir3\tregisters\t",
                "repair\tkernel\tFAIL\tAIR->SPIR-V\ttranslation\t"]
        records, faults = reconcile(lib, False, rows)
        self.assertFalse(faults)
        self.assertEqual([r["ordinal"] for r in records], [0, 1, 2, 3])
        self.assertEqual([r["category"] for r in records], ["pass", "pass", "compile-failure", "compile-failure"])
        self.assertTrue(all("125=1" in r["constants"] for r in records))
        alternate, faults = reconcile(lib, True, [ok("repair#one", "kernel")])
        self.assertFalse(faults)
        self.assertEqual((alternate[0]["ordinal"], alternate[0]["constants"]), (3, "125:33:01000000"))
        before = totals(records)
        self.assertEqual((before["raw"], before["eligible"], before["passed"]), (4, 4, 2))
        self.assertEqual(totals(alternate)["passed"], 1)

    def test_loss_and_exclusions(self):
        from score import reconcile, totals
        self.a.write_bytes(container(("table", 4), ("mesh", 7), ("ray_query", 2), ("late", 0),
                                     ("broken", 1), ("skip", 2), ("gone", 0), ("bad", 2), ("unlisted", 2)))
        lib = self.scan()["libraries"][0]
        rows = ["table\tvisible\tSKIP\tstage\tvisible\t", "mesh\tmesh\tSKIP\tstage\tmesh\t",
                ok("ray_query", "kernel"), "late\tvertex\tFAIL\ttimeout\tlate\t",
                "broken\tfragment\tFAIL\tcrash\tsignal\t", "skip\tkernel\tSKIP\tstage\tskipped\t",
                "bad\tkernel\tOK\t\t\tcs:hash=2,instrs=x", "unlisted\tkernel\tFAIL\tAIR-list\tmissing\t",
                "corrupt"]
        records, faults = reconcile(lib, False, rows)
        self.assertTrue(faults)
        self.assertEqual([r["category"] for r in records], ["non-stage", "skipped", "pass", "timeout",
                                                            "crash", "skipped", "missing", "parse-loss", "parse-loss"])
        stats = totals(records)
        self.assertEqual((stats["raw"], stats["eligible"], stats["passed"]), (9, 7, 1))
        self.assertEqual(stats["non_rt"], {"eligible": 6, "passed": 0})
        self.assertEqual(stats["categories"]["skipped"], 2)
        # Replacing missing rows with a repeated success must not repair the table.
        extra, faults = reconcile(lib, False, rows[:-1] + [rows[2]])
        self.assertTrue(faults)
        self.assertEqual(totals(extra)["passed"], 0)

    def prepare_batch(self):
        # Pure TSV producer for CLI tests only. It checks the real batch
        # protocol, including option input and SHARD, without compiling AIR.
        self.driver = self.work / "fixture"
        self.driver.write_text(f"#!{sys.executable}\n" + BATCH)
        self.driver.chmod(0o700)
        self.options = self.work / "sets"
        self.options.mkdir()
        self.sets = self.options / "default.options.tsv"
        self.sets.write_text("repair\tone\t125:33:01000000\n")
        (self.root / "dyld_shared_cache_arm64e").write_bytes(b"prefix" + container(("external", 5)))
        (self.root / "rays.metallib").write_bytes(container(("ray_query", 2), ("mesh", 7)))
        self.fixed = self.work / "fixed.json"
        self.invoke(DISCOVER, "--root", self.root, "--out", self.fixed, "--options", self.options)

    def batch(self, name, *args, status=0):
        return self.invoke(TOOLS / "run-corpus.py", "--driver", self.driver, "--root", self.root,
                           "--out", self.work / name, "--options", self.options, *args, status=status)

    def test_runner(self):
        self.prepare_batch()
        self.batch("before", "--manifest", self.fixed)
        results = self.work / "before"
        summary = json.loads((results / "summary.json").read_text())
        self.assertEqual(summary["libraries"], 3)
        default = summary["default"]
        self.assertEqual((default["raw"], default["eligible"], default["passed"]), (7, 5, 4))
        self.assertEqual(default["non_rt"], {"eligible": 4, "passed": 3})
        self.assertEqual(default["categories"], {"pass": 4, "non-stage": 1, "skipped": 1, "compile-failure": 1})
        self.assertEqual(summary["alternate"]["passed"], 1)
        records = [json.loads(line) for line in (results / "results.jsonl").read_text().splitlines()]
        self.assertEqual(len(records), 8)
        self.assertTrue(all(r["interval_ns"] >= 0 and r["compiler"] for r in records))
        self.assertEqual(next(r["reason"] for r in records if r["category"] == "compile-failure"), "translation")
        self.assertEqual((results / "manifest.json").read_bytes(), self.fixed.read_bytes())
        self.assertFalse(list(results.glob("**/*.metallib")))
        for path in results.iterdir():
            if path.is_file():
                self.assertNotIn(str(self.work), path.read_text())

    def test_missing_input_and_parse_loss(self):
        self.prepare_batch()
        paths = self.work / "list"
        paths.write_text("/gone.metallib\n/A/default.metallib\n/bad.metallib\n")
        (self.root / "bad.metallib").write_bytes(self.a.read_bytes()[:-1])
        self.batch("incomplete", "--libraries", paths, status=1)
        summary = json.loads((self.work / "incomplete/summary.json").read_text())
        self.assertEqual(summary["states"], {"missing": 1, "ok": 1, "parse-loss": 1})
        self.assertEqual(summary["declared_entries"], 8)
        self.assertEqual(summary["unresolved_entries"], 4)
        run = json.loads((self.work / "incomplete/run.json").read_text())
        self.assertEqual(run["tables"]["bad"]["expected"], 4)
        self.assertEqual(run["tables"]["bad"]["observed"], 0)
        self.assertEqual(run["tables"]["bad"]["first_failure"]["reason"], "unreadable")
        self.assertEqual(summary["default"]["passed"], 3)
        self.assertFalse(summary["complete"])
        self.assertTrue((self.work / "incomplete/default.tsv").is_file())

    def compare(self, *names, status=0):
        return self.invoke(TOOLS / "compare-corpus.py", *(self.work / name for name in names), status=status)

    def test_comparison(self):
        self.prepare_batch()
        self.batch("before", "--manifest", self.fixed)
        self.driver.write_text(self.driver.read_text().replace(
            '"repair\\tkernel\\tFAIL\\tAIR->SPIR-V\\ttranslation\\t"', 'make("repair","kernel")'))
        self.batch("after", "--manifest", self.fixed)
        text = self.compare("before", "after")
        self.assertIn("NEWLY COMPILING default repair kernel ordinal=3", text)
        self.assertIn("default raw=7 eligible=5 passed=4 non-RT=3/4", text)
        self.assertIn("default raw=7 eligible=5 passed=5 non-RT=4/4", text)
        self.assertIn("alternate raw=1 eligible=1 passed=1", text)
        self.assertIn("newly compiling 1", text)
        self.assertIn("NEWLY FAILING default repair kernel ordinal=3", self.compare("after", "before", status=1))
        path = self.work / "after/default.tsv"
        lines = path.read_text().splitlines()
        # Regress the first of two identical names and stages. A dict keyed
        # by name and stage silently retains only the second (still OK).
        lines[2] = "shared\tfragment\tFAIL\tir3\tregisters\t"
        path.write_text("\n".join(lines) + "\n")
        text = self.compare("before", "after", status=1)
        self.assertIn("NEWLY FAILING default shared fragment ordinal=1", text)
        self.assertIn("registers", text)

    def test_changed_set(self):
        self.prepare_batch()
        self.batch("before")
        self.sets.write_text("repair\tone\t125:33:00000000\n")
        text = self.batch("different", "--manifest", self.fixed, status=1)
        self.assertIn("options[0]", text)
        self.batch("different")
        text = self.compare("before", "different", status=1)
        self.assertIn("not the same corpus", text)
        self.assertIn("options[0]", text)
        self.assertNotIn("%", text)
        self.assertNotIn("newly compiling", text)
        self.a.write_bytes(container(("other", 1)))
        self.batch("changed", status=1)
        text = self.compare("before", "changed", status=1)
        self.assertIn("entries[0]", text)
        self.assertNotIn("%", text)

    def test_both_tables_short_or_corrupt(self):
        self.prepare_batch()
        self.batch("before")
        path = self.work / "before/default.tsv"
        lines = path.read_text().splitlines()
        for change in (lines[:-1], lines[:1] + ["garbage"] + lines[2:],
                       lines[:1] + [lines[1].replace("instrs=2", "instrs=oops")] + lines[2:],
                       lines[:1] + [lines[1].replace("vertex", "kernel")] + lines[2:]):
            path.write_text("\n".join(change) + "\n")
            text = self.compare("before", "before", status=1)
            self.assertNotIn("%", text)
            self.assertNotIn("Traceback", text)
        path.write_text("\n".join(lines) + "\n")
        (self.work / "before/default+options.tsv").unlink()
        self.assertIn("default+options", self.compare("before", "before", status=1))

    def test_reused_output(self):
        self.prepare_batch()
        self.batch("same")
        self.sets.unlink()
        self.batch("same", "--manifest", self.fixed, status=1)
        self.compare("same", status=1)
        self.batch("same")
        self.compare("same")
        self.assertFalse((self.work / "same/default+options.tsv").exists())

    def test_sharded_options(self):
        self.prepare_batch()
        # Same label for different sets. Each shard's nth output is not
        # the nth input, and a label alone cannot identify an option.
        self.sets.write_text("".join(f"repair\tset\t125:33:{i:02x}000000\n" for i in range(17)))
        self.driver.write_text(self.driver.read_text().replace('for line in Path(',
            '.replace("hash=ab", "hash=" + line.split(":")[-1]) for line in Path('))
        self.batch("shards")
        path = self.work / "shards"
        records = [json.loads(line) for line in (path / "results.jsonl").read_text().splitlines()]
        options = [r for r in records if r["specialization"] == "alternate"]
        self.assertEqual([r["option"] for r in options], list(range(17)))
        for r in options:
            self.assertEqual(r["variants"]["cs"]["hash"], r["constants"].split(":")[-1])
        tables = json.loads((path / "run.json").read_text())["tables"]
        self.assertGreater(len(tables["default+options"]["shards"]), 1)
        self.assertEqual(tables["default"]["first_failure"]["reason"], "translation")
        self.assertEqual(tables["default"]["first_failure"]["ordinal"], 3)
        self.assertIn("alternate raw=17 eligible=17 passed=17", self.compare("shards"))

    def test_malformed_options(self):
        self.prepare_batch()
        self.sets.write_text("repair\tmissing-column\n")
        self.assertIn("option", self.batch("invalid", status=1))
        self.compare("invalid", status=1)

    def test_batch_option_refusal(self):
        from score import reconcile
        lib = self.scan()["libraries"][0]
        lib["options"] = [["absent", "set", ""]]
        # direct-batch-compile emits the bare name for a missing function.
        records, faults = reconcile(lib, True, ["absent\t-\tFAIL\tAIR-list\tunknown function\t"])
        self.assertTrue(faults)
        self.assertEqual((records[0]["category"], records[0]["reason"]), ("parse-loss", "unknown function"))

    def test_ambiguous_option_owner(self):
        self.prepare_batch()
        (self.root / "B").mkdir()
        (self.root / "B/default.metallib").write_bytes(self.a.read_bytes())
        # No option owner can be inferred from this basename. Dropping
        # the sets silently would shrink the denominator.
        path = self.work / "multi.json"
        text = self.invoke(DISCOVER, "--root", self.root, "--out", path, "--options", self.options, status=1)
        self.assertIn("ambiguous", text)
        owner = json.loads(path.read_text())["libraries"][0]["table"]
        self.sets.rename(self.options / (owner + ".options.tsv"))
        self.invoke(DISCOVER, "--root", self.root, "--out", path, "--options", self.options)
        self.assertEqual([len(l["options"]) for l in json.loads(path.read_text())["libraries"]], [1, 0, 0, 0])

    def test_truncated_cache_and_version(self):
        import plistlib
        version = self.root / "System/Library/CoreServices/SystemVersion.plist"
        version.parent.mkdir(parents=True)
        version.write_bytes(plistlib.dumps({"ProductVersion": "28.0", "FutureField": True}))
        cache = self.root / "dyld_shared_cache_arm64e.01"
        cache.write_bytes(b"MTLB" + b"unrelated" + container(("broken", 1))[:-1])
        manifest = self.scan(1)
        self.assertEqual(manifest["system"], {"ProductVersion": "28.0"})
        self.assertEqual(len(manifest["libraries"]), 2)
        bad = manifest["libraries"][-1]
        self.assertEqual((bad["state"], bad["offset"], bad["count"]), ("parse-loss", 13, 1))
        self.assertEqual(bad["declared_size"], bad["size"] + 1)


def ok(name, stage, code="ab"):
    tag = {"vertex": "vs", "fragment": "fs", "kernel": "cs"}[stage]
    return (f"{name}\t{stage}\tOK\t\t\t{tag}:hash={code},instrs=2,waves=4,full=3,half=0,"
            "cat6=1,stp=0,ldp=0")


BATCH = r'''
import os, sys
from pathlib import Path
lib, output = map(Path, sys.argv[1:])
assert lib.read_bytes().startswith(b"MTLB")
assert "PIANO_BATCH_ONLY" not in os.environ
i, n = map(int, os.environ["SHARD"].split("/"))
def make(name, stage):
    tag = {"vertex":"vs","fragment":"fs","kernel":"cs"}[stage]
    return f"{name}\t{stage}\tOK\t\t\t{tag}:hash=ab,instrs=2,waves=4,full=3,half=0,cat6=1,stp=0,ldp=0"
if "PIANO_BATCH_CONSTANTS" in os.environ:
    rows = [make("#".join(line.split("\t")[:2]), "kernel")
            for line in Path(os.environ["PIANO_BATCH_CONSTANTS"]).read_text().splitlines()]
elif lib.name == "default.metallib":
    rows = [make("shared","vertex"),make("shared","fragment"),make("shared","fragment"),
            "repair\tkernel\tFAIL\tAIR->SPIR-V\ttranslation\t"]
elif lib.name == "rays.metallib":
    rows = [make("ray_query","kernel"),"mesh\tmesh\tSKIP\tstage\tmesh\t"]
elif lib.name == "bad.metallib":
    rows = ["(file)\t-\tFAIL\tAIR-load\tunreadable\t"]
else:
    rows = ["external\textern\tSKIP\tstage\textern\t"]
with output.open("w") as out:
    print("metallib\tfunction\tstage\tresult\tlayer\terror\tmetrics",file=out)
    for row in rows[i::n]:
        print(str(lib)+"\t"+row, file=out, flush=True)
'''
