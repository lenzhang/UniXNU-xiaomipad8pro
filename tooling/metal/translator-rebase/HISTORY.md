# Retired translator patch snapshots

Three patch sets left this directory on 2026-12-27. No live recipe read them. Git keeps them in commit
`b7e8c39eed093c0d46b08da24d73f7c10f182210` (desk3).

| Path under `tooling/metal/translator-rebase/` | Files | Lines | Bytes | Git tree in that commit |
|---|---:|---:|---:|---|
| `nam2-r1/` | 24 | 20,197 | 2,802,150 | `ef6bd573014e0669bf9d7ba815800a5fd5e75bdd` |
| `nam2-r4a/` | 90 | 21,902 | 1,380,806 | `41e37a9c6a775261b6d77141842a352f6fdc89d7` |
| `fork/` 0001 to 0009 | 9 | 8,650 | 2,169,347 | `4524da96cd558402534bf764e09c12b96fbd4316`, with 0010 and 0011 |

`fork/0010` and `fork/0011` stay: `direct-a830/build-air.sh` applies both, and `build-metal-bridge.py` applies 0010.

## Get the old harness back

Run this at the top of any clone with full history. `OLD` is an empty directory. The files get their original relative places,
together with everything in this repository that the `p8-*` and `part6-system-item` scripts call.

```sh
git archive b7e8c39eed093c0d46b08da24d73f7c10f182210 \
  tooling/metal/translator-rebase \
  tooling/metal/check-bundle-paths.py \
  tooling/metal/nam-ssbo-range/host/glcoreir \
  tooling/metal/nam-ssbo-range/source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend \
  tooling/w49-ultimate-installer \
  tooling/persist/c179 \
  tooling/k27/stage-soft-metal.py \
  tooling/bootimg/darwinboot | tar -x -C "$OLD"
mkdir -p "$OLD/build/translator-rebase/logs"
cp "$OLD"/tooling/metal/translator-rebase/p8-*/*.{sh,py} "$OLD/build/translator-rebase/"
```

The p8 scripts run from `$OLD/build/translator-rebase/`. The README in the archive has the order in which the patches apply.

## What the archive does not hold

The patches are complete, their base commits are not in this repository. A rebuild also needs a metal2vulkan checkout with
`e9d9337a18e15d795098956750f0f5313d945d08`, and the NAM2 checkout with `b77ab31d7`, `b905b1b82` and `4f7d10dbf5`.
The p8 scripts further need that checkout's `build/` directory (bundles, probes, host shim, lavapipe) and the captures
beside it. Part 6 needs its release tar and the `w49-r5u9k` build.
