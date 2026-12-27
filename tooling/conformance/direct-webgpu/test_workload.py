#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the workload's own tools: every defect the workload is for must fail the comparator, each by its name.
Run with python3 -m unittest; no GPU and no browser is used. Set DIRECT_WEBGPU_RESULT to judge a saved result as well."""
import copy
import itertools
import json
import os
import pathlib
import subprocess
import tempfile
import unittest

import compare
import reference

HERE = pathlib.Path(__file__).resolve().parent


def result(**more):
    """What a browser without a defect saves."""
    cases = {}
    for case, outputs in reference.expected().items():
        outputs = copy.deepcopy(outputs)
        if case == "canvas.textured":
            del outputs["rgba8unorm"]
        cases[case] = {"status": "ran", "variants": [{"rounds": [0], "outputs": outputs}], "ms": [1.0]}
    return {"workload": 1, "client": "browser", "order": "listed", "rounds": 1, "missing": [], "cases": cases, **more}


class Comparator(unittest.TestCase):
    def outputs(self, saved, case):
        return saved["cases"][case]["variants"][0]["outputs"]

    def change(self, saved, case, name, edit):
        outputs = self.outputs(saved, case)
        data = bytearray(reference.dense(outputs[name]))
        edit(data)
        outputs[name] = reference.sparse(data)

    def fails(self, saved, case, kind):
        verdicts = compare.judge(saved)
        self.assertEqual(verdicts[case][0], kind, verdicts[case])
        self.assertEqual({c for c, v in verdicts.items() if v[0] != "pass"}, {case})

    def test_correct_result_passes(self):
        self.assertEqual({v[0] for v in compare.judge(result()).values()}, {"pass"})

    def test_wrong_pixel(self):
        saved = result()
        self.change(saved, "canvas.presented", "presented2", lambda data: data.__setitem__(4 * (5 * 16 + 9), 1))
        self.fails(saved, "canvas.presented", "wrong-bytes")

    def test_byte_beside_the_copy(self):
        saved = result()
        self.change(saved, "texture.padded.rgba8unorm", "back", lambda data: data.__setitem__(0, 0))
        self.fails(saved, "texture.padded.rgba8unorm", "wrong-bytes")

    def test_every_all_zero_readback(self):
        for case in reference.expected():
            saved = result()
            name = next(iter(self.outputs(saved, case)))
            self.change(saved, case, name, lambda data: data.__setitem__(slice(None), bytes(len(data))))
            self.fails(saved, case, "all-zero")

    def test_every_swapped_stride(self):
        for case, variants in reference.wrong().items():
            for outputs in variants:
                saved = result()
                self.outputs(saved, case).update(copy.deepcopy(outputs))
                self.fails(saved, case, "swapped-stride")

    def test_every_stale_part(self):
        for case, parts in reference.PARTS.items():
            for part, other in itertools.permutations(range(parts), 2):
                def repeat(data):
                    size = len(data) // parts
                    data[part * size:(part + 1) * size] = data[other * size:(other + 1) * size]
                saved = result()
                self.change(saved, case, next(iter(self.outputs(saved, case))), repeat)
                self.fails(saved, case, "stale")

    def test_missing_interface(self):
        self.fails(result(missing=["GPURenderPassEncoder.executeBundles"]), "interfaces", "missing-api")

    def test_no_webgpu_at_all(self):
        verdicts = compare.judge(result(missing=["navigator.gpu"], cases={}))
        self.assertEqual({v[0] for v in verdicts.values()}, {"missing-api", "missing-case"})

    def test_missing_feature_is_no_silent_skip(self):
        saved = result()
        saved["cases"]["compute.layout.storage.mat4x2h"] = {"status": "unsupported", "needs": ["shader-f16"]}
        self.fails(saved, "compute.layout.storage.mat4x2h", "missing-api")
        self.assertEqual(compare.judge(saved, ["shader-f16"])["compute.layout.storage.mat4x2h"][0], "skip")

    def test_missing_presentation(self):
        saved = result()
        saved["cases"]["canvas.presented"] = {"status": "unsupported", "needs": ["presentation"]}
        self.fails(saved, "canvas.presented", "missing-api")
        self.assertEqual(compare.judge({**saved, "client": "dawn"})["canvas.presented"][0], "skip")

    def test_missing_case_round_and_output(self):
        saved = result()
        del saved["cases"]["bundle.indirect"]
        self.fails(saved, "bundle.indirect", "missing-case")
        saved = result()
        del self.outputs(saved, "canvas.presented")["presented3"]
        self.fails(saved, "canvas.presented", "missing-case")
        self.assertEqual({v[0] for v in compare.judge(result(rounds=2)).values()}, {"missing-case"})

    def test_selected_cases_only(self):
        saved = result(only=["buffer.rewrite", "canvas.presented"])
        saved["cases"] = {case: saved["cases"][case] for case in saved["only"]}
        self.assertEqual({c: v[0] for c, v in compare.judge(saved).items()}, dict.fromkeys(saved["only"], "pass"))
        del saved["cases"]["buffer.rewrite"]
        self.fails(saved, "buffer.rewrite", "missing-case")
        self.assertEqual(compare.judge(result(only=["no.such"]))["no.such"][0], "missing-case")

    def test_error_and_lost_device(self):
        saved = result()
        saved["cases"]["aspect.depth16unorm.depth-only.buffer"]["variants"][0]["error"] = "the command buffer failed"
        self.fails(saved, "aspect.depth16unorm.depth-only.buffer", "error")
        self.fails(result(lost="gone"), "device", "error")

    def test_one_bad_round_of_many(self):
        saved = result(rounds=3)
        for entry in saved["cases"].values():
            entry["variants"][0]["rounds"] = [0, 1, 2]
        entry = saved["cases"]["bundle.repeated"]
        bad = copy.deepcopy(entry["variants"][0])
        entry["variants"][0]["rounds"], bad["rounds"] = [0, 2], [1]
        entry["variants"].append(bad)
        frames = bytearray(reference.dense(bad["outputs"]["frames"]))
        frames[2048:4096] = frames[:2048]
        bad["outputs"]["frames"] = reference.sparse(frames)
        self.fails(saved, "bundle.repeated", "stale")
        self.assertIn("rounds [1]", compare.judge(saved)["bundle.repeated"][1])


class Workload(unittest.TestCase):
    def run_node(self, *arguments):
        return subprocess.run(["node", str(HERE / "dawn/record.mjs"), *map(str, arguments)], capture_output=True, text=True)

    def test_every_case_through_the_recorder(self):
        """The real page script, with zeros for every readback: each case must run, be known to the reference and fail."""
        with tempfile.TemporaryDirectory() as folder:
            trace, answers, out = (pathlib.Path(folder) / name for name in ("trace", "answers", "result"))
            for order in ("listed", "reverse", "1227"):
                self.assertEqual(self.run_node("trace", trace, 2, order).returncode, 0)
                answers.write_text(json.dumps({"of": {}, "scopes": []}))
                done = self.run_node("result", trace, answers, out)
                self.assertEqual(done.returncode, 0, done.stderr)
                saved = json.loads(out.read_text())
                self.assertEqual(len(set(saved["sequence"])), len(reference.expected()))
                verdicts = compare.judge(saved)
                self.assertEqual(verdicts.pop("canvas.presented")[0], "skip")
                self.assertEqual({v[0] for v in verdicts.values()}, {"all-zero"})
            # Another trace than the one replayed is refused.
            self.assertEqual(self.run_node("trace", trace, 1).returncode, 0)
            recorded = json.loads(trace.read_text())
            recorded["calls"][3]["m"] = "destroy"
            trace.write_text(json.dumps(recorded))
            self.assertIn("differs from the trace", self.run_node("result", trace, answers, out).stderr)

    @unittest.skipUnless(os.environ.get("DIRECT_WEBGPU_RESULT"), "no saved result given")
    def test_saved_result(self):
        with open(os.environ["DIRECT_WEBGPU_RESULT"]) as file:
            verdicts = compare.judge(json.load(file))
        self.assertEqual({c: v for c, v in verdicts.items() if v[0] not in ("pass", "skip")}, {})


if __name__ == "__main__":
    unittest.main()
