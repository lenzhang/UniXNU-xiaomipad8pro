# smallwork: what the kernel's small work costs

From Surface-X2-Hackintosh ([UPSTREAM](UPSTREAM)), so that the rows compare with that project's. The comparison of the two kernels is in
[docs/kernel-paths.md](../../../docs/kernel-paths.md).

```sh
bash build.sh OUTDIR          # on the Mac: thin arm64, signed ad hoc
```

Copy the folder to the tablet. Nothing needs root, and nothing is changed.

```sh
bash run.sh | tee smallwork-before.txt      # every row, about a minute: median, lowest, highest of 7 rounds
bash run.sh | tee smallwork-after.txt       # the same on the kernel under test, same charger, same programs open
./pages 20 8                                # stress of page tables and rights, 20 s, one thread for each CPU
```

`pages` must print `PASS` and end with 0. Run it on every kernel with k27 0235: threads take, write, copy, protect and give back memory on all
CPUs, and a page that was made read-only must take no more writes from any of them.

- `smallwork KIND SECONDS` is the average of a steady load: `syscall stat open fault fill thread pipe fork exec`. `fault` touches one byte in
  each 16 KB of new memory, `fill` writes all of it. `pipe` is between two processes.
- `smallwork_best` prints the best of nine rounds for ten rows. `run.sh` runs it seven times and takes the median of those.
- The load at the start is printed. Compare only runs with a similar one, and let the tablet rest for a few minutes after a boot.

## New memory, fork and program start in cycles (k27 0236, 0237)

```sh
bash newmem.sh | tee newmem-before.txt      # about a minute, no root; the last line: PASS, FAIL or NOT COMPLETE
```

- First the rows, in cycles of the CPU: the clock moves between 2.4 and 4.1 GHz, so each sample is taken between two looks at it. The last
  row counts the faults for 16 KiB written in a run: 4 before 0236, 1 with it and on a Mac. It does not depend on the clock.
- Then the check: one process for each CPU writes pieces of new memory, forks, writes again on both sides and compares every word, also in
  pages it never wrote, which must be zeros. Another process takes memory until macOS calls it short (at most three quarters of it, and it
  takes no more at the first warning), so close what must not be disturbed. A third argument is a lower limit in MiB, for a try on a Mac
  that has other work. All of it is given back at the end.
- `NOT COMPLETE` (exit 3) means that nothing was wrong but memory never got short: run it again with more seconds, `bash newmem.sh 60 90`.
