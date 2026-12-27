# Frame and job costs on shared marks

What a scene shows per second and what each shown picture costs, and what a program waits for the GPU. Every number is tied to the same seconds and the same latches, or it is a bound or a reason why there is none. Nothing here reaches a device: `perf` and `collect.zsh` run on the machine they measure, `perf.py` reads the files.

| File | Runs | Gives |
|---|---|---|
| `perf` (`make OUT=DIR`) | on the measured machine | first GPU use, pipelines, recording, submit and wait, short jobs beside long compute |
| `page/scenes.html` | in its browser | the scenes idle, scroll, content, drag and video, one JSON file each |
| `collect.zsh` | there, during a scene | the kernel's exports and `ps`, one text file |
| `perf.py` | anywhere, Python 3.9 | `row`, `check`, `pair`, `replay` |

Set `MACOSX_DEPLOYMENT_TARGET` to the macOS of the measured machine when it is older than the build machine. `OUT`, captures and results stay outside version control: a capture holds a process list.

## Host

```sh
make OUT="$WORK/perf"
for t in test-*.py; do python3 -B "$t"; done
python3 -B perf.py replay --controls "$RUNS" --pans "$PANS"
```

`replay` recomputes 225 published numbers from their saved runs with the old formulas and says for each run what they missed. `test-workload.py` needs a Mac with a GPU and skips otherwise. It also builds five programs with a wrong shader; each must end with status 3 and no file.

## A measurement, int only

One run is one start of the tablet's scenes with one Direct and kernel pair. Alternate the pairs, three runs a side or more. Keep panel rate, geometry, brightness and charger as they are for all of them.

1. Jobs: `perf --out w.json --run B1`. The defaults have the reference's shapes. Add `--clients 2` for a second long client; compare it only with runs that also had two. `--rounds`, `--long-ms` and `--short-us` change the work, and `pair` refuses to mix them.
2. Scenes: start `collect.zsh B1-scroll.txt scroll 35`, then open `scenes.html?scene=scroll&seconds=25&run=B1-scroll` as a local file in Safari, full screen. The page warms up for two seconds, measures and saves `page-B1-scroll.json`. Do the same with `content`, `drag` and `idle`. Run the collector as root to separate pointer-only updates.
3. Video: put a 1920x1080 clip of 60 frames/s and at least 30 s beside the page and add `&video=clip.mp4`. For example `ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 40 -pix_fmt yuv420p clip.mp4`.
4. Desktop: `collect.zsh B1-desktop.txt desktop 25` while a Finder window is dragged by hand or by int's own input tool. It has no page file, so the whole capture is the motion.
5. [MotionMark 1.3.1](https://browserbench.org/MotionMark1.3.1/): after the run, in Safari's console,

   ```js
   copy(JSON.stringify((({version, options, score, scoreLowerBound, scoreUpperBound, results}) => ({version, options, score, scoreLowerBound, scoreUpperBound, results}))(benchmarkRunnerClient.results)))
   ```

   and save the clipboard. The page's own JSON has no score and is refused.
6. Tokens: `ml` names an output folder of [the ML runner](../direct-ml/README.md). Its timer and its verdict are used as they are.
7. Driver counters: `driver` names a saved dump of `direct_stats`. Its stages are elapsed time that overlaps other work. They are shown and never added.

Write one `run.json` beside the files (`schema/run.schema.json`; `tablet` is a name of your own, never a serial number):

```json
{"format": "direct-perf-run-1", "id": "B1", "side": "baseline", "started": 1798000000,
 "revision": {"direct": "0123456789ab", "kernel": "0123456789ab"},
 "machine": {"tablet": "a", "os_build": "26B131", "panel_hz": 120, "pixels": [3200, 2136], "brightness": 0.5, "power": "charger", "low_power": false},
 "parts": {"captures": [{"file": "B1-scroll.txt", "page": "page-B1-scroll.json"}, {"file": "B1-desktop.txt"}], "workload": "w.json", "motionmark": "mm.json"}}
```

`perf.py check run.json` tests it. `perf.py pair */run.json` prints the table: every run's median, the median of those, p95 and worst over all samples, and the local targets of `targets.json`. The scenes and boundaries behind the published numbers are not stated, so a met target is not a comparison with them.

## Reading a number

* A **latch** is a new surface on the panel. Pointer-only updates are not latches. A repeated refresh is one without a latch, counted from time; the frame counter is off by one in up to an eighth of the intervals of a saved Maps run.
* `value` has a range from the uncertainty of the clocks and reads. `at_most` and `at_least` are bounds: the reads cover more, or less, than the latches. `withheld` says why there is no number. Nothing unknown is 0.
* GPU time is given to processes only when 99 % of the jobs are timed and the processes add up to the busy counter within 0.30 ms or 5 % per latch. Otherwise the residual is shown and every process has only its lower bound.
* **First use** has two boundaries, from the start of the process and from `main`. The published 20 ms does not say which.
* `short job beside` counts only jobs that were committed while a long one was in flight. Jobs without a GPU time are left out and counted; above 1 % there is no number.
* The clock check runs before and after each section. When it moves by more than 3 %, GPU times of that section get no difference.
