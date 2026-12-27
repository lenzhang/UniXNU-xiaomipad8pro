#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of cases.py with made-up runs. DIRECT_WEBGPU_DAWN_RUNS names a folder of saved dawn-end2end runs to check
the manifest against the real listing as well."""
import contextlib
import io
import json
import os
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import cases  # noqa: E402


def names():
    """One listed name, as the test program prints it on a tablet, for every pattern and sequence end of the manifest."""
    book, listed = cases.manifest(), []
    ends = [end for sequence in book["sequences"].values() for end in (sequence["from"], sequence["to"])]
    for problem in book["problems"].values():
        for pattern in problem["cases"]:
            head = pattern.partition("/")[0].replace("*", "X")
            suite, _, test = head.partition(".")
            tail = pattern.partition("/")[2].replace("*", "")
            listed.append(f"{suite}.{test or 'Y'}/Metal_Piano_GPU{tail}Z")
    return listed, ends


class Join(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        # The listing the manifest needs: each sequence end at its own gtest index.
        listed, ends = names()
        rows = {}
        for end in ends:
            head, _, rest = end.partition("/")
            param, _, index = rest.rpartition("#")
            rows.setdefault(head, {})[int(index)] = param.replace("Metal_GPU", "Metal_Piano_GPU")
        self.listing = [line for line in listed if line.partition("/")[0] not in rows]
        order = list(dict.fromkeys(end.partition("/")[0] for end in ends))
        for head in order:
            self.listing += [f"{head}/{rows[head].get(i, f'Metal_Piano_GPU_other{i}')}" for i in range(max(rows[head]) + 1)]

    def run_of(self, name, shards, target="pad1", triage=()):
        run = pathlib.Path(self.folder.name, name)
        (run / "list").mkdir(parents=True)
        (run / "list/list.out").write_text(' - "Piano GPU" - \n')
        (run / "list-actual.txt").write_text("\n".join(self.listing) + "\n")
        (run / "run.json").write_text(json.dumps({"target": target}))
        record = lambda actual, status, shard: json.dumps({"actual": actual, "case": actual, "status": status, "shard": shard, "mode": "solo"})
        (run / "results.jsonl").write_text("".join(
            record(actual, status, f"s{i}") + "\n" for i, shard in enumerate(shards) for actual, status in shard))
        (run / "triage.jsonl").write_text("".join(record(actual, status, "t") + "\n" for actual, status in triage))
        return str(run)

    def table(self, *runs, **more):
        return cases.join(list(runs), **more)[0]

    def test_alone_and_after_others_by_index(self):
        # Two parameters of one test that differ only in their index and in what is cut off.
        same = [line for line in self.listing if line.startswith("MultisampledRenderingTest")]
        first, second, third = self.listing[0], same[0], same[4]
        whole = self.run_of("whole", [[(first, "pass"), (second, "fail"), (third, "fail")]])
        alone = self.run_of("alone", [[(second, "pass")], [(third, "fail")]])
        table = self.table(("a", whole), ("a", alone))["a", "pad1"]
        normal = cases.listing(whole)
        self.assertEqual(table[normal[self.listing.index(first)]][0], "not-run-alone")
        self.assertEqual(table[normal[self.listing.index(second)]][0], "after-others")
        self.assertEqual(table[normal[self.listing.index(third)]][0], "always")

    def test_revisions_and_targets_stay_apart(self):
        case = self.listing[0]
        other = self.listing[1]
        old = self.run_of("old", [[(case, "fail"), (other, "pass")]])
        new = self.run_of("new", [[(case, "pass")]])
        second = self.run_of("second", [[(case, "pass"), (other, "pass")]], "pad2")
        table = self.table(("old", old), ("new", new), ("new", second))
        normal = cases.listing(old)[0]
        self.assertEqual({key: value[normal][0] for key, value in table.items()},
                         {("old", "pad1"): "fails-after-others-only-run", ("new", "pad1"): "not-run-after-others", ("new", "pad2"): "not-run-alone"})

    def test_triage_counts_as_alone(self):
        case, other = self.listing[:2]
        run = self.run_of("run", [[(case, "fail"), (other, "pass")]], triage=[(case, "pass"), (case, "fail")])
        self.assertEqual(self.table(("a", run))["a", "pad1"][cases.listing(run)[0]][0], "unstable")

    def test_every_outcome(self):
        for alone, after, word in ((["pass"], ["pass", "pass"], "pass"), (["pass"], ["crash"], "after-others"), (["timeout"], ["pass"], "alone"),
                                   (["fail"], ["crash"], "always"), (["pass", "fail"], [], "unstable"), (["pass"], [], "not-run-after-others"),
                                   ([], ["pass"], "not-run-alone"), ([], ["fail"], "fails-after-others-only-run"),
                                   (["fail"], [], "fails-alone-only-run"), ([], ["skip"], "skip"), ([], [], "not-run")):
            self.assertEqual(cases.outcome(alone, after), word)

    def test_oracle_leaves_out_its_own_failures(self):
        case, other = self.listing[:2]
        oracle = self.run_of("oracle", [[(case, "pass"), (other, "fail")]])
        table, left_out = cases.join([("a", self.run_of("run", [[(case, "pass"), (other, "fail")]]))], oracle)
        self.assertEqual(len(table["a", "pad1"]), 1)
        self.assertIn(cases.listing(oracle)[1], left_out)

    def test_a_name_that_finds_nothing_is_an_error(self):
        with self.assertRaisesRegex(SystemExit, "no case matches"):
            cases.select(["Other.Test/Metal_GPU#0"])

    def test_files_keep_order_and_sequence_ends(self):
        run = self.run_of("run", [[(self.listing[0], "pass")]])
        folder = pathlib.Path(self.folder.name, "files")
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            cases.write(run, folder)
        self.assertIn("--cases timestamps.cases --shard-size 1 ", printed.getvalue())
        for name, sequence in cases.manifest()["sequences"].items():
            lines = (folder / f"{name}.cases").read_text().split("\n")[:-1]
            self.assertEqual((lines[0], lines[-1]), (sequence["from"], sequence["to"]))

    @unittest.skipUnless(os.environ.get("DIRECT_WEBGPU_DAWN_RUNS"), "no saved runs given")
    def test_saved_runs(self):
        runs = pathlib.Path(os.environ["DIRECT_WEBGPU_DAWN_RUNS"])
        found = sorted(run for run in runs.glob("dawn-end2end-*") if (run / "results.jsonl").exists())
        self.assertTrue(found)
        for run in found:
            problems, sequences = cases.select(cases.listing(run))
            self.assertTrue(all(problems.values()) and all(len(s) > 1 for s in sequences.values()))


if __name__ == "__main__":
    unittest.main()
