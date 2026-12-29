<!-- SPDX-License-Identifier: MIT -->
# WebGPU copies, compute and render bundles

One deterministic workload for Safari, Chrome and Dawn, its expected bytes, the Dawn cases behind the same problems, and a
host test of the Metal blits the browsers encode for them.

| file | what it does |
|---|---|
| `page/index.html`, `page/workload.js` | 77 cases on the public browser API; every one reads its result back. Runs from `file://`, needs no server and no network |
| `reference.py` | the expected bytes, computed on the CPU from the WebGPU specification |
| `compare.py` | judges saved results. A wrong byte, an all-zero readback, a swapped stride, a stale part of a repeated bundle, a missing interface and an error each fail, by that name |
| `dawn/record.mjs`, `dawn/replay.mm`, `dawn/build.sh` | the same `workload.js` on Dawn's Metal backend: record its calls, replay them, judge the same bytes |
| `dawn/cases.json`, `dawn/cases.py` | the Dawn end2end cases of these problems, run alone and after others, joined by parameter and gtest index |
| `host/transfers.mm`, `host/test-transfers.sh` | the blits of both browsers through the Direct bundle over the mock kernel, and on the Mac's own Metal as the check of the expectations; with `metal-device.mm`, Dawn itself encodes the 31 copy cases for the bundle |
| `test_workload.py`, `dawn/test_cases.py` | tests of the tools; no GPU and no browser |

## On the host

```
python3 -m unittest test_workload && python3 dawn/test_cases.py
dawn/build.sh "$CONFORMANCE_WORK/src/dawn" "$CONFORMANCE_WORK/build/dawn-release" OUT/replay
host/test-transfers.sh BUNDLE HOST-MOCK-KIT OUT OUT/replay
node dawn/record.mjs trace OUT/trace.json 2 && OUT/replay OUT/trace.json OUT/answers.json &&
  node dawn/record.mjs result OUT/trace.json OUT/answers.json OUT/dawn.json && python3 compare.py OUT/dawn.json
```

## On a tablet

Use a pair of installs that differ only in the change under test, and the same browser build, workload, rounds and orders on
both. Name each result after its revision, tablet and browser.

1. Copy `page/` to the tablet and open `index.html?client=safari&rounds=20` in Safari and the same with `client=chrome` in
   Chrome, in front and with the display on. Repeat with `&order=reverse` and `&order=1227`. Save each result.
2. Replay the host's `trace.json` with `replay` on the tablet: this is Dawn without the browser.
3. `python3 compare.py old-pad1-safari=FILE new-pad1-safari=FILE ...` The denominator is 77 cases per round and client; Dawn
   leaves out `canvas.presented`. The first line of each result gives counts and the median, p95 and maximum case time.
4. Repeat step 1 in Safari with WebKit's CPU drain between bundles removed. `bundle.*` and `canvas.presented` decide.
5. `cases.py write SAVED-RUN DIR` prints the Dawn runs, alone and after others. Join them with
   `cases.py join --oracle MAC-RUN REVISION=RUN ...`. A case that only ran alone is not closed.

Report failures by case and round, skips with their feature, both revisions, the environment and each tablet on its own.
Stop at a lost device, a hang, a reset or a GPU fault, and keep that result. Stop comparing if the Mac's own Safari or Chrome
does not pass: then the workload or the client is wrong, not the driver.

A case that fails in Safari and Chrome but passes in `replay` lies in the browser or in presentation. One that fails in all
three goes to the first failing layer: `host/transfers.mm` for a copy, a reduced shader for compute and drawing.

The optional host mock kit must supply `DirectBundleHost.hpp`, `mock.dylib` and `metal-service.dylib` matching the bundle. These test fixtures are separate from the DirectMetal release pack.
