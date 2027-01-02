# piano-photos-drag: how evenly Photos scrolls

The tablet row of W-547, with made-up pictures only. Use a tablet whose Photos library is empty, or make a new library first (hold Option
while Photos opens). The pictures stay in that library until somebody deletes them.

```sh
swift make-pictures.swift /tmp/made-up 500          # on the Mac: 500 pictures of 12 megapixels, about 1.8 GB; copy the folder to the tablet
bash photos-drag.sh /private/var/tmp/photos-new     # on the tablet, as root; 120 Hz, unlocked, no finger on the glass
python3 judge.py photos-new                         # on the Mac, with the folder copied back
```

Before the run: in Photos, File > Import the folder, wait until the import is over, and open Library > All Photos at a medium grid size.
Run it once with the old driver and once with the new one, same place in the library, same window size.

`stops that end in a copy` and `refused for a writer` must be 0 with the new driver (27 and 27 in the user's minute, v1.3.7).
When they are 0 with the old driver too, Photos sent no undeclared job in this run and the row proves nothing: see `unlisted=` of Photos in
`machdep.piano_gpu_frames` (`before.txt`, `after.txt`), which has to rise. `pictures a second` and `gpu ms a picture` say what is left.

## Where the GPU time goes

```sh
bash photos-passes.sh /private/var/tmp/photos-passes     # on the tablet, as root, photos-drag.sh beside it; same conditions, about 40 s
python3 passes.py photos-passes                          # on the Mac, with the folder copied back
```

The same scroll, 10 s as it is and 20 s while the Metal driver writes down every render pass of WindowServer and Photos. It needs a driver
whose capture knows `set=cost`: DirectMetal `w636-pass-times`, which is v1.3.8 with the meter; no release has it. An older one says "ignored
token", and so does the script. Nothing runs in the driver while the switch, a file of root's in the temporary directory of the process, is
not there.

`passes.py` prints the kinds of passes by their time a picture, then what may be the cause:

| Line | What it decides |
| --- | --- |
| the kernel's count, without and with the capture | What the capture itself costs. Passes are bracketed by waits, so take shares from the table and totals from "without". |
| in draws / loads, stores and tiles | Whether shading or moving the picture in and out of tile memory takes the time. |
| reads its own target in direct mode, and the flushes with a wait | Core Animation's blends that read what is below them. On the host every one in a composite takes a flush. |
| direct mode with a target that is thrown away | Core Animation's composites with a backdrop: the driver never considers tile mode for them, whatever they cover. |
| tile mode, shades less than half / less than 1.2 times | Passes that would be cheaper in direct mode; `shades 2 times and more` is the reverse. |
| large target / reads a large picture without UBWC | Pictures that cost full bandwidth. MB read and written are in the table. |
| a blur by its name, large target | Blur at full resolution. On the host all of them run on scaled-down pictures. |
| a fragment shader that keeps values in memory | Spilled registers. None in the blurs of the host's scene. |
| depth without LRZ | No early rejection of what is covered. |
| gaps below 0.3 ms, changes of hands, submit-to-start | Work of the two processes waiting for each other on the one ring. |

`photos-passes.sh OUT cp` (or `sp`, `ras`, `work`) takes another set of counters; DirectMetal's `tools/analyze-gpu-profile.py` reads those.

## Any scene: GPU time and CPU time of a picture

For what is on the screen already and goes on by itself: a film in a window, a quiet desktop with one small moving window, Photos.

```sh
bash passes-any.sh /private/var/tmp/film 48              # on the tablet, as root; 66 s. A program's name as third word adds that program
python3 passes.py film                                   # on the Mac, with the folder copied back
```

It touches neither the screen nor an app. 10 s go by untimed, then four equal stretches: as it is, with the driver's CPU meter, as it is
again, with its GPU meter. A new folder for each run. At the end, and after Ctrl-C, its switches and captures in the temporary directories are
gone and nothing else was changed. For Photos start the scroll in another shell first, `bash photos-drag.sh /private/var/tmp/scroll 7`, and give
`Photos` as the third word.

It needs a driver that knows `set=cpu` (DirectMetal `w547-pass-times-dm135-0102`, v1.3.5 plus the meters). Install it with a kit: each Mach-O of
the bundle must be in the trust cache of the boot, so a bundle copied onto a tablet by itself leaves WindowServer without its driver. Build
the kit with the `OUTDIR` of DirectMetal's `tooling/pipeline/bundle.sh` as its `bundle`.

`passes.py` prints, in this order:

| Part | How to read it |
| --- | --- |
| the four stretches | The kernel's own counts, so they hold for any driver: pictures a second, CPU and GPU ms a picture, the voted GPU clock and the DDR vote. Take totals from "as it is". |
| cost of measuring | The CPU meter's should be below 5 % (+2.9 and +4.0 % of the instructions in the host's two scenes). When the scene alone moved by more than that between its two stretches, the number says nothing: run again. |
| WindowServer, CPU | The driver's kinds of work, on the caller's threads and on the driver's queues. Each time is exclusive, and where a thread can sleep only its CPU time counts. |
| outside of it | Process minus driver: Core Animation and SkyLight, and what the driver does without a meter: objects retained and freed, the calls of compute and copy encoders. |
| the GPU ran at ... MHz | Cycles counted inside the passes. Compare two runs by the time at 1100 MHz: the same work takes twice as long at half the clock. |
| by kind | Every pass once, so the lines add up. |
| likely causes | A pass can be in several, as above. |
| largest | The three largest of each side: where to look first. |

`tests/test_passes_any.py` runs the script with stand-ins for the tablet's commands and for the driver.
