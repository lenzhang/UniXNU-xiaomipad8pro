# The kernel's short paths, against Surface-X2-Hackintosh

What [teyuu5757/Surface-X2-Hackintosh](https://github.com/teyuu5757/Surface-X2-Hackintosh) (`069e8fd`, 2027-01-01, a Surface with twelve Oryon
cores, XNU at EL2) changes in the same kernel source, and where this port stands. Read from both patch queues (W-552). "Same" means the same
effect, not the same text.

| Theirs | What | Here |
| --- | --- | --- |
| desktop 0001 | `getpagesize()` inside WebKit's sandbox | **missing**, not a speed matter; candidate |
| 0002 | launchd's end at power-off is no panic | **missing**; not seen here |
| 0003 | the number of core groups without SME (BNNS, `mediaanalysisd`) | **missing**: `bsdthread_ctl` still answers ENOTSUP; candidate, small |
| 0004 | preferred cores | same: 0100, 0101, 0147, 0151, 0180, 0181 |
| 0005 | type of one EndpointSecurity hook | **missing**; matters only when that extension is loaded |
| 0006, 0007, 0008 | swap on Data, a Mac's VM options, compressor room | same: 0146, 0155, 0197 to 0200 |
| 0009, 0028 | text console | does not apply: another console (0055, 0175) |
| 0010 | all cores check a signed file | same: 0223 |
| 0011 | range TLBI | same: 0160 |
| 0012 | an idle CPU keeps its caches | **0231** |
| 0013 | WFI instead of the firmware's wait | same: 0196, 0214. Gunyah still traps the WFI, which no kernel at EL1 can change |
| 0014 | persona of an audit token | same: 0202 |
| 0015 | deeper rest after a long wait | more here: 0061, 0162, 0182, 0183, 0209, 0228 |
| 0016 | self-synchronising clock read | does not apply: `CNTVCTSS_EL0` traps under Gunyah (0160, 0172) |
| 0017 | `hw.memsize` rounded to what is installed | **missing** on purpose: `hw.memsize` is what the unit has for macOS ([extra-ram.md](extra-ram.md)) |
| 0018 | SSBS in the kernel | programs 0164; in the kernel tried and not taken, see below |
| 0019, 0020 | sleep, quiet interrupt lines | same: 0062, 0205 to 0209, 0228 |
| 0021 | `powerChangeDone` override | same: 0211 |
| 0022 | a workloop's holder is named | same: 0156 |
| 0023 | counter of refused calls | does not apply: a diagnostic |
| 0024 | TLB broadcasts only where needed | **0235**, stricter in one case |
| 0025 | one fault prepares 16 KB | **0236**, for sequential writes only |
| 0026 | no developer counters | same but for three small ones: 0161, 0167 |
| 0027 | time accounts without atomics | **0234**; no account at a system call here since 0167 |
| 0029, 0030 | a compressed file is checked when used, a signed block read whole | **missing**: large and in code signing; a job of its own (start of the system and of programs) |
| 0031 | the clock goes up after 3 ms of work | does not apply: our governor is woken by quantum expiry and samples every 5 ms while a core works ([thermal.md](drivers/thermal.md)) |
| 0032 | 64 KB pages for pictures | 0158 has the means, off |
| 0033 | a short wait is no sleep | **0232** |
| 0034 | fork without sleeps | **0233** |
| 0035 | the shared region table by table | **0237** |
| 0036 | memory beside the window | same: 0130 to 0139 |
| build script | the linker merges the kernel's files (LTO) | `tooling/kernel/native-make.sh` |
| smp 0001, 0002; drivers | CPU start, interrupt controller | same: ArmCpu, 0054, 0227 |
| apfs, observe | bring-up of their volume | does not apply |
| el2 0001 to 0008 | the kernel at EL2 | out of scope |
| xnu-x1e 0024 to 0043 | earlier common work | same: 0062, 0085, 0091, 0104, 0125, 0126, 0130 to 0135, 0161, 0164, 0165, 0216. Missing from 0025: an idle CPU skips setting a timer that is set already, some tens of ns |

Rows, a stress test and the commands for the tablet: [tooling/benchmarks/smallwork](../tooling/benchmarks/smallwork/README.md).

## What a tablet run should show

Their numbers are from their machine with their kernel at EL2. Before and after include their other changes, so they are an upper bound here.

| Change | Their measurement | Here |
| --- | --- | --- |
| LTO | with 0024 to 0026: syscall -13 %, mach call -15 %, open -12 %, wake -20 %, program start -13 %, new memory -30 % | inferred: the largest step here too |
| 0231 | no measurable change alone | inferred: some hundred ns less per idle |
| 0232 | a wait of 1 us took 30 to 50 us | inferred: disk and bus drivers, and 0233 depends on it |
| 0233 | more than half of a fork's 1.9 ms | inferred: `fork`, and programs that fork |
| 0234 | 7 ns of a syscall | inferred: nothing at a syscall, a few ns at each thread switch |
| 0235 | with 0025, 0026: new memory a fifth faster, one broadcast 0.5 us | inferred: `fault`, `fill`, `fork`, `exec` |
| SSBS in the kernel (their 0018) | kernel work -6 to -28 % | measured on tablet 1, 2027-01-02, the same build but for this change, in processor cycles: `getppid` 616 to 670, `stat` 22,000 to 26,200: slower, so it is not here |
| 0236 (their 0025) | new memory, with 0024 and 0026: a fifth faster | inferred: one fault instead of four for each 16 KiB written in a run. Its first form filled nothing (tablet 1, 2027-01-02) |
| 0237 (their 0035) | fork 1.87 to 0.38 ms with 0034 | measured on tablet 1, 2027-01-02: `fork` 869 to 755 us, `exec` 2151 to 2029 us |
