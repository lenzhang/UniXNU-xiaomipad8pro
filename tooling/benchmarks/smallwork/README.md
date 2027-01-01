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
