# From a branch to a tablet

One trunk, four commands in `tooling/pipeline/`. Each prints one result line and exits 0 only when it did what it says.

| Command | What it does | What it refuses |
| --- | --- | --- |
| `land BRANCH...` | Rebases each branch onto the trunk's tip (linear, its commits kept), runs the host checks its files touch, fast-forwards the trunk. `--queue DIR` does so for each `DIR/*.done` (first line = the branch, else the file's name) as it appears and moves the marker to `landed/` or `red/`. | A rebase conflict; a red licence check, privacy scan or self-test of a touched folder; for a driver or kernel path also a red driver build or `check-native-kexts`. A red branch is left as it is, the next one is tried. |
| `build [REV]` | Makes `out/ready/<commit>/`: kernel, collection, GPU userland, the install kit of each tablet, `manifest.json`. `--watch` builds whenever the trunk moves, one at a time, the newest tip next. | A collection that fails its checks, or whose GPU ABI is not the userland's; a tablet whose installed kit is not known. A folder without `manifest.json` is not ready; `FAILED` says why. |
| `install padN [SHA]` | Takes the tablet's lock, installs directly through the kit's rehearsed installer, then runs the installed gate once. No routine RAM smoke: `--ram-trial-90s` first boots the new kernel from RAM for 90 s (desktop and 8 CPUs only), only when asked (a first cross-compiler toolchain output or early root/Data mount changes). When ssh is unreachable and ABL `fastboot` reports the target unit's serial, it skips the pre-park ssh check and reboot and runs the kit's `maint-session.py` directly from `fastboot`; `boot_a` and the ESP are written only by `maint-session.py`, read back after each write. `--dry-run` stops before the first tablet command and prints them. | Any file that is not the manifest's; a kernel that fails its optional RAM trial; a tablet that does not run what the kit was made over; a `fastboot` serial that is not the target's (or several without it). |
| `release` | Tags the trunk `vYY.MM.DD[.n]` with a `CHANGELOG.md` line per landed branch. | A trunk on which nothing landed. It never pushes. |

**Caches.** The kernel is kept under a hash of its patches, configuration and recipe; each driver under a hash of its sources, the
files they include and its builder's settings; the GPU userland under its sources. So a driver change never builds the kernel.

**After an install that went wrong.** Nothing is rolled back: the way on is a fix and the next install. `REFUSED` means that
nothing was changed and the lock is given back. Any other failure says what failed, whether the EFI volume was written and where the
evidence is; the tablet is left as it is and its lock stays held until somebody has looked at it (`STAYS HELD`, then remove the lock
by hand). A red gate on a usable tablet stays installed and is reported. A tablet left sitting in ABL `fastboot` (matching its
serial) is installed directly from there on the next run.

**Take a landed change back.** `land` prints `landed BRANCH OLD..NEW`. On a new branch from the trunk:
`git revert --no-edit OLD..NEW`, then `land` that branch, `build`, `install`.

**Site file.** `private/pipeline/site.toml` of the main checkout (or `PIANO_PIPELINE_CONFIG`) holds what the repository must not:

- top: `repo`, `trunk` (default `main`), `work`, `ready`, `cache`, `ledgers`, `env_file`, `jobs`, `keep_ready`;
- `[env]`, `[kernel_env]`, `[collection_env]`, `[bundle_env]`: the builders' settings; `[inputs]`: files put in `out/inputs/`;
- `[kit]` and `[pads.padN]`: the release tools' private inputs, and `kit`, the kit the tablet runs before its first `install`;
- `[tablet]`: the harness (`pssh`, `fastboot`, `console`, `hidlogin`, `upgate`, `secret`, `rows`, `row_base`, `smoke_image`,
  `attach`), `locks`, `lock_wait`, `evidence`.

`{repo}`, `{work}`, `{home}`, `{src}` and `{pad}` are filled in. Logs are in `<work>/logs`, results in `<work>/land.log` and
`install.log`. A ready build holds its own checkout, because a kit runs its installer from there: never move it.

Tests: `test-pipeline.py` (scratch repository), `test-pad.py` (simulated tablet, including direct install from `fastboot`).
