# Adaptive Direct Metal commands

This builds a c179 frontend variant. The base checkout keeps its Metal queue
in `tooling/metal/c179/direct/DirectCommands.inc`. Run `prepare.sh` to copy
the frontend and apply the queue and test patches under a fresh output
directory. Use **that copy** of the relinker and test harness. The stock
c179 build stays unchanged. The compiler, native engine and kernel are
consumed as supplied.

## Queue policy

The serial device worker only sees buffers already committed in queue
order. It never sleeps to collect more. It submits a large leader before
checking for followers. A large follower gets its own submission after the
pending prefix. A separate submission can still share an in-order fence
wait with another submission. The depth default remains two.

| Environment variable | Default | Meaning |
| --- | --- | --- |
| `PIANO_DIRECT_COALESCE_COMMANDS` | `0` | `auto` enables joins within the two workload limits. `1` ignores the two workload limits. Unknown values disable joins. |
| `PIANO_DIRECT_COALESCE_MAX_THREADS` | 65536 | Issue a command at or above this many logical threads separately. Issue a group as soon as its sum reaches or crosses this number. |
| `PIANO_DIRECT_COALESCE_MAX_DISPATCHES` | 8 | A single command with at least this many compute dispatches gets a separate IB. |
| `PIANO_DIRECT_MAX_DISPATCHES` | 16 | Ordinary cap for mixed passes and joined commands. An explicit limit also controls single encoders unless overridden. |
| `PIANO_DIRECT_MAX_ENCODER_DISPATCHES` | 320 if neither limit is set | One compute encoder without blits, pass merging enabled and joins off. Accepts 1 through 320. |
| `PIANO_DIRECT_SPLIT_WINDOW` | off | Set to `1` to let an unobserved pure split compute leader share its last fence wait with adjacent single-IB followers even when joins are off. Requires merging and depth above one. |
| `PIANO_DIRECT_COMPUTE_DEPTH` | 2 | Issue window from one to six. Depths five and six reserve extra engine slots. |

Use a fresh process for each configuration. The workload overrides accept
positive decimal uint64 values and fall back to their defaults on bad input.
The thread limit is a tuning hypothesis at the upper end of a 32–64K
occupancy estimate. Register use, memory access and shader duration vary.
A partial grid counts the requested threads. A group grid also multiplies
by its local size. Arithmetic saturates. An indirect grid counts as unknown
and saturates without a host read.

Joining needs pass merging, depth above one and adjacent pure single-IB
compute commands. Queue holes, render, blits, events, presentation, explicit
residency and scene work keep their ordering. Polls, waits and handlers
suppress a join while the decision is still open in either join mode.
A later observation can rely on the worker already making progress.
Every join retains a full dependency at each command boundary.

## Build and exercise

Start with the pinned c179 prepared tree and the two Direct builds from
the [c179 recipe](../../tooling/metal/c179/README.md). Use the native
engine's `build.sh --test` and `--render-test` for both architectures to
generate the host fixtures. The following commands run at the repository
root. Set `prepared` to the prepared c179 directory with its `work/` tree.

```bash
set -e
src=userspace/direct-metal
variant="$PWD/out/adaptive"
"$src/prepare.sh" "$variant"
c179="$variant/tooling/metal/c179"
stage="$PWD/out/direct-a830/stage-arm64e"
for arch in arm64 arm64e; do
    mkdir "$variant/$arch"
    ln -s "$(cd "$prepared/work" && pwd)" "$variant/$arch/work"
    lib="$stage/libpiano_a830_direct.dylib"
    if [ "$arch" = arm64 ]; then lib="$stage/arm64/libpiano_a830_direct.dylib"; fi
    PIANO_BUNDLE_ARCH=$arch bash "$c179/relink-plugin.sh" --no-vulkan-icd "$variant/$arch" "$lib"
done
"$src/package-universal.sh" "$variant/arm64" "$variant/arm64e" "$variant/universal"
for arch in arm64 arm64e; do
    PIANO_BUNDLE_ARCH=$arch bash "$c179/direct/test-bundle-host.sh" \
        "$variant/universal/NativeAdrenoMetal6.bundle" "out/direct-a830/$arch" "$variant/test-$arch"
    python3 "$src/test-metrics.py" "$variant/test-$arch"
done
PIANO_BUNDLE_ARCH=arm64e bash "$c179/direct/test-bundle-host.sh" \
    "$variant/universal/NativeAdrenoMetal6.bundle" out/direct-a830/arm64e "$variant/test-split" \
    adaptive-split-off adaptive-split-window
python3 "$src/test-policy.py"
python3 "$src/test-bundle-mutations.py" "$prepared" "$stage/libpiano_a830_direct.dylib" out/direct-a830/arm64e
```

The universal Pure bundle loads `libPianoDirectMetal.dylib` beside
`libpiano_a830_direct.dylib`. Keep the matching Resources directory for
scanout and BVH kernels. The conventional Pure and Hybrid bundles link
the frontend object directly. For Hybrid use the installed lineage's
prepared Hybrid directory, bridge archive and ICD with the copied
relinker. Replacing the engine dylib alone leaves an existing plugin's
queue policy unchanged.

## Packet accounting

With `PIANO_DIRECT_TRACE_COMPUTE=1`, capture stderr from one process
and run `python3 userspace/direct-metal/command-metrics.py < trace.log`.
The CSV reports logical dispatches, saturated threads and primary compute
IB dwords per command. PM4 sizes become available during engine submission
after region expansion, variant selection and barrier placement. The
reducer folds a `continuation=1` grid slab into the preceding logical
region, assigns the engine's emitted dwords in region order, adds inline
blit framing and sums split batches under the same command ID. It excludes
nested blit bodies and retention IBs. Use complete successful traces.
Failed preparation can emit incomplete packet records before retry.
The size is diagnostic and does not gate admission or delay submission.
