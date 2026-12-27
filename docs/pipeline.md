# From a branch to a tablet

One trunk, four commands in `tooling/pipeline/`. Each prints one result line and exits 0 only when it did what it says.

| Command | What it does | What it refuses |
| --- | --- | --- |
| `land BRANCH...` | Rebases each branch onto the trunk's tip (linear, its commits kept), runs the host checks its files touch, fast-forwards the trunk. `--queue DIR` does so for each `DIR/*.done` (first line = the branch, else the file's name) as it appears and moves the marker to `landed/` or `red/`. | A rebase conflict; a red licence check, privacy scan or self-test of a touched folder; for a driver or kernel path also a red driver build or `check-native-kexts`. A red branch is left as it is, the next one is tried. |
| `build [REV]` | Makes `out/ready/<commit>/`: kernel, collection, GPU userland, the install kit of each tablet, `manifest.json`. `--watch` builds whenever the trunk moves, one at a time, the newest tip next. | A collection that fails its checks, or whose GPU ABI is not the userland's; a tablet whose installed kit is not known. A folder without `manifest.json` is not ready; `FAILED` says why. |
| `install padN [SHA]` | Takes the tablet's lock, proves a new kernel from RAM once (boot, 8 CPUs, sound, Wi-Fi, display, sleep and wake), runs the kit's rehearsed installer, then the installed gate once. `--dry-run` stops before the first tablet command and prints them. | Any file that is not the manifest's; a kernel that fails its smoke; a tablet that does not run what the kit was made over. |
| `release` | Tags the trunk `vYY.MM.DD[.n]` with a `CHANGELOG.md` line per landed branch. | A trunk on which nothing landed. It never pushes. |

**Caches.** The kernel is kept under a hash of its patches, configuration and recipe; each driver under a hash of its sources, the
files they include and its builder's settings; the GPU userland under its sources. So a driver change never builds the kernel.

**After an install that went wrong.** Before the EFI volume is written, the tablet is proven on its old system and the lock is given
back (`REFUSED`). After that, a tablet that has no ssh, fewer than 8 CPUs, no desktop or a panic report is rolled back by the kit's
own set; a red gate on a usable tablet stays installed and is reported. When the tablet is proven on neither system the line ends
with `STAYS HELD`: look at the tablet, then remove the lock by hand.

**Take a landed change back.** `land` prints `landed BRANCH OLD..NEW`. On a new branch from the trunk:
`git revert --no-edit OLD..NEW`, then `land` that branch, `build`, `install`. To put only a tablet back on its last system, install
the ready build it ran before (`install padN SHA`; the two newest and those the tablets run or return to are kept).

**Site file.** `private/pipeline/site.toml` of the main checkout (or `PIANO_PIPELINE_CONFIG`) holds what the repository must not:

- top: `repo`, `trunk` (default `main`), `work`, `ready`, `cache`, `ledgers`, `env_file`, `jobs`, `keep_ready`;
- `[env]`, `[kernel_env]`, `[collection_env]`, `[bundle_env]`: the builders' settings; `[inputs]`: files put in `out/inputs/`;
- `[kit]` and `[pads.padN]`: the release tools' private inputs, and `kit`, the kit the tablet runs before its first `install`;
- `[tablet]`: the harness (`pssh`, `fastboot`, `console`, `hidlogin`, `upgate`, `secret`, `rows`, `row_base`, `smoke_image`,
  `attach`), `locks`, `lock_wait`, `evidence`.

`{repo}`, `{work}`, `{home}`, `{src}` and `{pad}` are filled in. Logs are in `<work>/logs`, results in `<work>/land.log` and
`install.log`. A ready build holds its own checkout, because a kit runs its installer from there: never move it.

Tests: `test-pipeline.py` (scratch repository), `test-pad.py` (simulated tablet).
