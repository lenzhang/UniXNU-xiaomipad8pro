# The k27 boot arguments and their readers

The arguments every native image carries (`K27_ARGS` in `tooling/bootimg/build-ram-images.py`; the installed 27.3 ESP's set is
built by `tooling/k273/build-k273-esp.py`, while `tooling/persist/build-esp.py` belongs to the retired daily line), checked
2026-11-11. They came with the VM-era macOS 27.0.1 install; the tablet now runs macOS 27.3, and only the ones something native
reads were kept.

## Legacy names

Four arguments keep the `droidvm-` prefix of that earlier VM-based port. The names are what the k27 kernel and the OS image read;
renaming one means changing the kernel (`patches/k27` or the baseline series) and the OS image together.

| Argument | Read by | Why natively |
|---|---|---|
| `droidvm-utc`, `droidvm-tz` | the OS image's boot job (`org.droidvm.run.0`, which runs `settime.sh`) | the clock and time zone when the PMIC RTC gives no date: with k27 0060 and `piano-rtc=1` the kernel sets the calendar first and `settime.sh` leaves it (it only acts near 1970), so `droidvm-utc` (the image's build time) stays as the fallback ([drivers/rtc.md](drivers/rtc.md)) |
| `droidvm-timebase-hz=24000000` | the k27 kernel (pexpert, baseline patch 0042) | preserves [CoreAudio and Swift deadlines](#mach-time-on-piano) over SM8750's 19.2 MHz counter |
| `droidvm-disable-jobs` | nothing natively ([boot-time.md](boot-time.md) §4) | its reader was another kernel line's launch policy; the k27 kernel and the KC have none, and the jobs it lists run. Kept until the boot-time test; `PIANO_FAST_BOOT` drops it. Natively a daemon is kept from running by `k27-deny-exec=` (baseline 0035; `PIANO_DENY_EXEC` / `build-esp.py --deny-exec PATH` add paths to it with the default kept, 2026-11-12) or the seed's `disabled.plist` (`tooling/k27/stage-boot-run.py --disable-job LABEL` for a test seed; `launchctl disable system/LABEL` on the installed system): [power.md](power.md) §1.2 |

## Mach time on piano

Keep `droidvm-timebase-hz=24000000` with stock 27.3 userland. On the piano ADT, omitting it or setting it to zero
keeps the architected 19.2 MHz frequency. That changes the Mach nanoseconds-per-tick ratio from 125/3 to 625/12.
CoreAudio and Swift in both decoded arm64e caches assume the former ratio even when the kernel reports the latter.

* CoreAudio's `AudioGetCurrentHostTime` calls `mach_absolute_time`. `AudioGetHostClockFrequency` loads a constant
  24,000,000 double. `AudioConvertHostTimeToNanos` multiplies by 125 and divides by 3, and the inverse routine uses
  3/125. A 64 ms period becomes 1,536,000 ticks, which lasts 80 ms at the native rate. PianoAudio already converts
  frame deadlines with `nanoseconds_to_absolutetime`. Changing only its timestamps would leave the two clocks inconsistent.
* In libswift_Concurrency, `swift_dispatchEnqueueWithDeadline` converts an ordinary positive non-wall deadline in
  nanoseconds to ticks with 3/125. At 100 s uptime a target of 101 s lands at 126.25 s on a native counter.
  The error grows with uptime even for short sleeps.

The 27.3 beta cache also uses 24 MHz directly in AudioToolboxCore's eventlink wait.
Libdispatch checks the ratio at initialization and installs alternate conversions when it differs from 125/3.
QuartzCore derives its media time scale from Mach timebase information. These conversions cannot repair deadlines
already encoded by another caller.

Baseline 0042 scales counter reads by 5/4 and rounds positive decrementer intervals back up in hardware ticks.
[0154](../patches/k27/0154-k27-piano-timebase-conversions.patch) uses a shifted add at this ratio and keeps
microseconds normalized at fractional MHz. The commpage advertises `USER_TIMEBASE_NONE` while scaled. The stock fast path can add a base offset and retry
on change, but cannot apply a rate correction. Advertising it with scaled kernel time would mix units across
the user/kernel boundary. Raw counter access remains useful for local measurements with its own frequency.
Keep Mach timestamps and deadlines in their original domain across sleep and use timebase-aware conversions.

For a controlled RAM experiment with [0161](../patches/k27/0161-k27-piano-hotpath-strip-and-native-el0-timebase.patch),
append `piano-native-timebase=1` to the ADT arguments. Leave the loader's 24 MHz target in place.
If the ADT and CNTFRQ_EL0 both report 19,200,000 Hz, this selects unscaled Mach ticks (625/12 ns).
The commpage selects CNTVCTSS_EL0 on ECV CPUs, ISB plus CNTVCT_EL0 without ECV, or the syscall
if virtual counter access fails readback. Both user paths add the kernel's sleep-adjusted base.
The fixed-rate client problems above still apply. Keep this experiment out of daily profiles.
Omitting the override or setting it to zero restores the loader's policy on the next boot.

## The k27 kernel's arguments

The USB shell, USB network address, rotation and brightness helpers on k27 0076 can use `kern.piano_bootargs` for the whole merged
line. The C helpers use `package/include/PianoBootArgs.h` and fall back to `kern.bootargs` on `ENOENT`. The argument placement table
covers these helpers, the remaining legacy readers and the builder budgets. [Boot argument length](boot-args-length.md)

`offline-apfs-load`, `owner-staged-apps`, `union-hide-lower`, `malloc-ranges-off`, `mac-amfi-launch-permissive`, `rootauth=0`,
`exec-env`, `kt_fixed_zones`, `tlto_us`, `-no_slto_panic`, `vm_compression_limit`, `arm64_maxoffset`: read by the k27 kernel
(the baseline series). They make the macOS 27.3 userland run on a machine that is not a Mac; their names and origin are from the
retired 27.0.1 VM-era line. `-apfs_shared_datavolume` is
Apple's APFS's (not verified), kept until shown unused. The piano arguments (`native-ufs-*`, `data-persist`, `pstore-console*`,
`piano-*`) are this repository's: [bringup-debugging.md](bringup-debugging.md), [data-store.md](data-store.md) and the driver pages.

## Removed

Nothing in the native collection reads them: `offline-hid-input`, `offline-hid-home`, `offline-key-events`, `sheng-aks`,
`sheng-aks-sls` (only a key-store kext the native set does not link), `ml-timeout-lock-scale`, `ml-timeout-lock-panic-scale`,
`ca-triple-buffer`, `ca-free-wakeup` (the VM-era Metal plugin's; since 2026-12-14 the installed NativeAdrenoMetal turns both on in
WindowServer without an argument, installed-lineage plugin 0018). The VM's device arguments were never in a native image.
