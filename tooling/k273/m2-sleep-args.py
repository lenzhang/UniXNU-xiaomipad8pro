#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The M2 deep-sleep daily ESP boot-args profile (goal M2, REA
docs/drivers/sleep-wake-audit.md "ONE change"): the installed c17
daily line plus the stage-2 deep-sleep set, the cool-skin CPU overrides and the NPU daily set (D1
2026-12-16: piano-cdsp=1 piano-fastrpc=1 piano-fastrpc-libdir=/private/var/piano/npu-dsp
no per-invoke trace), fitted under the merged boot-args budget by pruning the governed defaults.

  m2-sleep-args.py [--out DIR]     print the profile and its checks (with --out: also write files)

The installed base is the c17 daily ESP record's line and its k27 0066 ADT tail
(20261201-combined17/c17/base/esp-k273-v131y12y-v10-final-poolonly.json, byte-identical c16->c17 per
INSTALL17.md), pinned below as BASE_LINE / BASE_TAIL with the ledger-19 clock fix applied: the frozen
piano-rtc-offset=1794397906 (the counter's 2026-11-11 zero point, stale after the 2026-11-23 full-drain
re-zero) is dropped and piano-rtc=1 kept, so k27 0060 dates the boot from the PMIC's SDAM offset cell
(3757 B and 180 tokens: the c17 line, the renamed ArmCpu selector and the three VT encoder switches piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1). The stage-2 set adds external supply wake to the REA tokens
(piano-sleep-state=3 piano-sleep-wake=23 piano-llcc-island-live=1 piano-gpu-suspend=1
piano-wcn-sleep-release=1 piano-dark-idle=15 piano-sleep-sched=1). The CPU overrides select the 105 C junction trip, enable WALT and arm per-core clock measurement.
The prune fits the profile below its 3900 B target and the kernel's 4095 B limit (PIANO_BOOT_ARGS_SIZE - 1).

The prune: every token on the base line that tooling/k27/args-governed-defaults.txt governs (its
compiled default equals the installed value, needle-proven by tooling/k27/check-args-defaults.py)
leaves the line - EXCEPT the KEEP pins below (the daily gate's required values, the USB debug access,
the sleep/lid safety pins, the store binding and the clock floor, the Showcase scanout). A pruned
token's runtime value is unchanged: the kext's compiled default (or the boot-time derivation the V
rows pin) provides exactly the value the line carried. The audit behind the KEEP pins (every pruned
candidate checked against ALL its readers in package/*, not just the governed row): the preset-coupled
GPU tokens STAY, because the retained piano-gpu-fullopp=1 and piano-gpu-hfi=0 switch the whole
Android-curve preset off (ONE given preset argument does that, PianoGpuAndroidPreset.h presetActive) -
a pruned preset token would then fall back to its off-curve field default (r3b to 0, which makes
NativeGopDisplay's qualification read and PianoA830's fullopp guard refuse the configuration; dcvs-max
without its given flag; governor/daily/maxlevel off the Android curve). The multi-reader tokens STAY
too. The profile pins piano-dpu-flip=4 for normal serving.
The piano-backlight-android PianoSensors reader defaults to 0 (PianoBacklight reads 1;
0 breaks the curve/revision sync), piano-power-policy's PianoUsbHost readers default it to 0
(PianoPower reads 1; 0 unhooks the UCSI port manager). The builder recipe in the generated record
passes the stage-2 tokens, both CPU overrides and the four NPU arguments as explicit --arg edits.

Retired (IMPL-WP8, the on-demand memory line): vm_compression_limit, the compressor pool's 6 GiB pin, leaves the profile by
name, not by the prune. It is a change of value: k27 0137 sizes the pool from the memory the kernel manages when the argument
is absent (6144/13308 of it, at least 2 GiB: the same 6 GiB on the 16 GB unit's 13308 MiB window), and the unified line
manages more. build-k273-esp.py drops the token from every entry the same way; an explicit --arg pins it again.

KEEP (runtime pins that stay on the line):
  piano-gpu-fullopp=1, piano-cpufreq-fullopp=1                 the daily gate's fullopp (DEFAULTS-0545)
  piano-gpu-skin-table=1, piano-power-hv=1, pdo-mca/hv-order/
  hv-caps/qc/fv-hot=1                                          the daily gate's profile_required / profile_min
  piano-gpu-r3b/daily/governor/profile/speedbin/dcvs/maxlevel/
  dcvs-max/dcvs-min/acd/rails/ddr/ddr-floor                    the Android-curve preset tokens (fullopp=1
                                                               and hfi=0 on the line switch the preset off:
                                                               a pruned one falls back off-curve, and r3b=0
                                                               makes the qualification refuse the fullopp line)
  piano-dpu-flip=4                                            the serving profile used by the panel and DP
  piano-backlight-android=1,
  piano-power-policy=1                                         the audited second-reader tokens (another reader's
                                                               default differs: PianoSensors' android 0,
                                                               PianoUsbHost's policy 0)
  pstore-console, pstore-console-size                          the console mirror (USB debug access)
  piano-usb-hid=1, piano-usb-net-txflow=1                      the USB gadget debug access (with piano-usb-net/-shell)
  piano-sleep-state (->3 by the stage-2 edit), piano-sleep-max  the sleep depth and the timer pin (0082's net)
  piano-policy-lid=1, piano-policy-lid-arm=1,
  piano-keyboard-hall-active-low=1,
  piano-llcc-island=4                                          the lid/clamshell + LLCC island path pins (K12 C1)
  droidvm-utc, droidvm-tz                                      the clock floor / timezone on the line
  data-store-concurrent=2                                      the daily store mode
  native-gop-display-shot=1                                    the root-only scanout (Showcase)
  native-ufs-shared-part, data-store-part, data-store-lba      the store binding (governance step 2 may
                                                               move these off the line later; not here)
"""
import argparse
import importlib.util
import json
import sys
from pathlib import Path

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(D / 'tooling/adt'))
spec = importlib.util.spec_from_file_location('boot_args', D / 'tooling/adt/boot_args.py')
boot_args = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot_args)

GOVERNED = D / 'tooling/k27/args-governed-defaults.txt'
CHECKER = D / 'tooling/k27/check-args-defaults.py'

# The installed c17 daily entry: DarwinBoot's line (with the k27 0066 selector) and the ADT tail it
# appends, pinned before profile overrides, with obsolete video diagnostics omitted.
BASE_LINE = (
    'debug=0x14e kt_fixed_zones=120 -no_slto_panic tlto_us=0 -apfs_shared_datavolume offline-apfs-load=1 '
    'owner-staged-apps=1 mac-amfi-launch-permissive=1 union-hide-lower=1 malloc-ranges-off=1 '
    'droidvm-timebase-hz=24000000 exec-env=com.apple.WebKit.WebContent:GIGACAGE_ENABLED=no rootauth=0 '
    'vm_compression_limit=1572864 droidvm-tz=Asia/Singapore pstore-console=0x9cb00000 '
    'pstore-console-size=0x700000 native-ufs-root=1 panic_on_crash_disabled=1 piano-boot-guard=180 '
    'data-persist=2 droidvm-utc=1794497308 cs-native4k-skip=1 native-ufs-fast=1 '
    'native-gop-display-flip-lossless=1 native-gop-display-builtin=1 sheng-gpu-addon=1 '
    'arm64_maxoffset=0x7FFFFE000000 native-gop-display-shot=1 data-store-concurrent=2 '
    'native-ufs-pool-only=1 native-ufs-shared-part=shared_data data-store-part=macos_data '
    'data-store-lba=90734586 piano-boot-args=macos piano-reset-after=240 piano-reset-to=bootloader '
    'sheng-smp=1 smp=1')
BASE_TAIL = (
    'piano-gpu=2 piano-usb=2 piano-gpu-hang-ms=10000 piano-keyboard=2 piano-keyboard-gestures=1 '
    'piano-backlight=2 piano-touch=2 piano-usb-net=1 piano-usb-shell=1 piano-wifi-iova=1 '
    'piano-power-delay=0 piano-rtc=1 piano-wifi-l8=55 piano-wifi-defer=3 '
    'piano-wifi-l8status=60000 piano-gpu-delay=0 piano-cpufreq=3 piano-wifi-phy=2 piano-gpu-user-vm=1 '
    'piano-dpu=2 piano-dpu-flip=4 piano-wifi=8 piano-wifi-apple80211=1 piano-wifi-en0=1 piano-wifi-sheng=0 '
    'piano-wifi-apple80211-gaps=3 piano-audio=10 piano-audio-ceiling=1 piano-audio-idle=15000 '
    'piano-audio-sleep=1 piano-sleep=1 piano-sleep-state=1 piano-sleep-poll=100 piano-sleep-wake=19 '
    'piano-sleep-max=0 piano-sleep-cancel=1 piano-policy=2 piano-policy-lid=1 piano-keyboard-lid=0 '
    'piano-keyboard-blank=1 piano-keyboard-hall-active-low=1 piano-wifi-sleepoff=2 piano-video=6 '
    'piano-video-vt=1 piano-power=2 piano-power-policy=1 '
    'piano-power-ucsi=1 piano-power-rp=1 piano-power-ramp=1 piano-power-rp-max=3000 piano-power-ps=1 '
    'piano-power-ps-inject=0 piano-power-write=1 piano-power-board=1 piano-power-period=30 '
    'piano-power-b4pd=0 piano-llcc-island=4 piano-sensors=4 piano-sensors-rotate=2 piano-backlight-auto=1 '
    'piano-sensors-accel-cover=1 piano-bt=5 piano-bt-spmi=1 piano-bt-delay=60 piano-camera=5 '
    'piano-thermal-adc=1 piano-usb-hid=1 piano-touch-pinch=1 piano-backlight-native=1 piano-input=2 '
    'piano-backlight-keys=0 piano-backlight-android=1 piano-audio-mic-route=4 piano-wifi-native-boot=1 '
    'piano-audio-spk=3 piano-audio-gain=243 piano-audio-miplay=1 piano-camera-pattern=0 '
    'piano-dpu-clean-threads=4 piano-gpu-boost=1 piano-policy-profile=2 piano-cpufreq-perf=1 '
    'piano-cpufreq-cap0=3532 piano-cpufreq-cap1=4320 piano-cpufreq-ac1=4320 piano-cpufreq-boosts=1 '
    'piano-cpufreq-hot=95 piano-smc=1 piano-gpu-r3b=1 piano-gpu-daily=1 piano-gpu-fullopp=1 '
    'piano-gpu-governor=2 piano-gpu-profile=1 piano-gpu-speedbin=1 piano-gpu-dcvs=1 piano-gpu-maxlevel=14 '
    'piano-gpu-dcvs-max=1100 piano-gpu-dcvs-min=222 piano-gpu-acd=1 piano-gpu-hfi=0 piano-gpu-rails=1 '
    'piano-gpu-ddr=11 piano-gpu-ddr-floor=11 piano-gpu-idle=1 piano-cpufreq-gpu-launch-cap-mhz=967 '
    'piano-thermal=2 piano-thermal-shutdown=1 piano-thermal-adc-s=5 piano-cpufreq-fullopp=1 '
    # Prime hispeed comes from PianoThermal's compiled default and uses the busiest core's busy ratio.
    'piano-cpufreq-walt=0 piano-cpufreq-burst-ms=400 piano-thermal-fast-ms=5 piano-touch-native=1 '
    'piano-gpu-mem=paged piano-gpu-wire-workers=3 piano-power-hv=1 piano-power-pdo-mca=1 '
    'piano-power-hv-order=1 piano-power-hv-caps=1 piano-power-qc=1 piano-power-fv-hot=1 '
    'piano-gpu-skin-table=1 piano-policy-lid-arm=1 piano-policy-lid-sleep-ac=0 piano-usb-net-txflow=1 '
    'native-gop-display-night-shift=1 piano-dpu-clean-skip=1 piano-dpu-modes=120 data-store-write-back=1 '
    'piano-power-ps-fields=1 piano-power-ps-health=1 piano-ir=2 piano-power-cp=1 piano-power-mipps=1 '
    'piano-power-cp-mca=1 piano-power-cp-auto=1 piano-power-cp-full=1 piano-bootguard-clear=1 '
    'piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1')

# The REA's ONE change: the stage-2 + sched deep-sleep set on the daily line (each replaces its name's
# token when the base carries it: piano-sleep-state 1 -> 3).
# Keep the installed base snapshot intact. Apply bit 4 to both the builder and the merged line.
STAGE2 = ('piano-sleep-state=3', 'piano-sleep-wake=23', 'piano-llcc-island-live=1', 'piano-gpu-suspend=1',
          'piano-wcn-sleep-release=1', 'piano-dark-idle=15', 'piano-sleep-sched=1')

CPU_OVERRIDES = ('piano-cpufreq-walt=1', 'piano-cpufreq-sweep=1')
GPU_OVERRIDES = ('piano-gpu-dcvs-min=342',)

# The NPU daily set (D1 2026-12-16, docs/drivers/cdsp.md): the CDSP + FastRPC kexts now default on (S47+), and
# the line carries D1's arguments explicitly - the two enable knobs and the staged libdir
# (tooling/userland/stage.py's NPU_ROOT); NOT the per-invoke trace knob (a console line per invoke costs NPU throughput).
NPU_ARGS = ('piano-cdsp=1', 'piano-fastrpc=1', 'piano-fastrpc-libdir=/private/var/piano/npu-dsp')

# Base tokens this profile leaves out on purpose although the leaving changes a value (so neither the value-neutral prune
# nor RETIRED's row-less rule covers them); the builder gets them as --drop-arg. piano-cpufreq-hot: the pinned c17 value 95
# (and the 12-11 override 105) filled PianoThermal's whole per-power-state hot row; without it CpuKnobs.h's row decides
# (105 C on AC and battery High Power, 95 C in battery-auto / low-power / battery-low). check-args-defaults.py refuses a
# row-filling argument on a line that does not mark it intended.
CPU_DROPS = ('piano-cpufreq-hot',)
# Names whose reader a driver change removed: the choice of the flip's clean policy (W-008: one policy, on the flip's thread);
# PianoTouch's pointer gestures and native switch (W-174: the native touch screen takes every finger, 2026-12-24); the Ethernet
# TX reservation (W-019), the choice of en0 (Wi-Fi is it from the boot on, 2026-12-27) and the single audio idle period (W-029).
DRIVER_DROPS = ('piano-dpu-clean-skip', 'piano-dpu-clean-threads', 'piano-touch-native', 'piano-touch-pinch',
                'piano-wifi-tx-reserve', 'piano-wifi-en0', 'piano-audio-idle',
                # a hang is found as in the donor (onepluspad-2pro-macos A830Recovery), on every line alike
                'piano-gpu-hang-ms',
                # A cover closed on the charger is macOS's own rule, with or without an external display (2026-12-27).
                'piano-policy-lid-sleep-ac',
                # W-031: let the rotation agent and SSC defaults drive daily sampling. Leave bench requests to explicit edits.
                'piano-sensors-rotate', 'piano-sensors-accel-cover', 'piano-sensors-extra', 'piano-sensors-accel-batch',
                # k27 0205-0207: the kernel owns the APPS sleep and wake sets, a driver's cancel is always honoured, and the USB
                # controller is always off in a system sleep.
                'piano-sleep-cancel', 'piano-sleep-rpmh', 'piano-gpu-sleep-ddr', 'piano-sleep-usb', 'piano-rsc-irq',
                # UFS always takes part in a system sleep, and it and the GPU cancel one they cannot join
                'native-ufs-suspend', 'native-ufs-suspend-cancel', 'piano-gpu-suspend-cancel')

# Row-filling knob arguments this profile carries on purpose ({name: '# intended' comment naming the power states it
# changes}); check-args-defaults.py reads it. None today.
INTENDED_KNOB_ARGS = {}

# Tokens that leave the profile because their reader's default is now the design's choice. Unlike the prune this is a
# change of value, not a value-neutral drop (IMPL-WP8): the record names them under 'retired'.
RETIRED = {
    # The compressor pool's 6 GiB pin: k27 0137 sizes the pool from the memory the kernel manages when no such argument is
    # present (6144/13308 of it, at least 2 GiB), so one line serves every capacity. The governed file has no row for it.
    'vm_compression_limit',
    # PianoWifiMediaDefaultV1 + PianoAwdl: without piano-wifi-sheng=0, PianoWifi80211 and PianoWifiEthernet select the 802.11
    # medium (kShengBootDefault = 1) so wifip2pd adopts en0, acknowledges system sleep, and creates awdl0 for AirDrop.
    'piano-wifi-sheng',
}

# The runtime pins the prune never drops (see the module docstring); piano-sleep-state is here so the
# governed-defaults file (whose row still pins the old installed value 1) never eats the stage-2 edit.
KEEP = {
    # DEFAULTS-0545 (daily-gate defaults.json profile_required / profile_min)
    'piano-gpu-fullopp', 'piano-cpufreq-fullopp', 'piano-gpu-skin-table', 'piano-power-hv',
    'piano-power-pdo-mca', 'piano-power-hv-order', 'piano-power-hv-caps', 'piano-power-qc',
    'piano-power-fv-hot',
    # the GPU Android-curve preset tokens: the line keeps piano-gpu-fullopp=1 and piano-gpu-hfi=0, and
    # ONE given preset argument switches the whole preset off (PianoGpuAndroidPreset.h presetActive).
    # A pruned preset token would fall back to its bare field default - r3b to 0 (NativeGopDisplay's
    # qualification read then refuses the fullopp line, and PianoA830's guard loses its R3b line),
    # dcvs-max without the given flag Adreno830Start's qualification needs, governor/daily/maxlevel/
    # speedbin/acd off the Android curve - so every preset token the base carries stays, at its
    # installed value (the audit checked each of their package/* readers too: PianoPolicy's dcvs-max/
    # maxlevel presetArg fallbacks 342/0 are preset-gated the same way).
    'piano-gpu-r3b', 'piano-gpu-daily', 'piano-gpu-governor', 'piano-gpu-profile',
    'piano-gpu-speedbin', 'piano-gpu-dcvs', 'piano-gpu-maxlevel', 'piano-gpu-dcvs-max',
    'piano-gpu-dcvs-min', 'piano-gpu-acd', 'piano-gpu-rails', 'piano-gpu-ddr', 'piano-gpu-ddr-floor',
    # the audited multi-reader tokens: a second reader's default differs from the installed value, so
    # pruning would change that reader's runtime (all other drop candidates' readers were audited and
    # their absent fallbacks equal the installed value - night-shift 1/1, dpu-modes 120/120,
    # power-delay 0/0, wifi-apple80211 on/on, gpu-boost 1 (the rest of the
    # hits are the platform-function name, not boot-arg reads)).
    'piano-dpu-flip',           # The installed profile pins panel and DP serving.
    'piano-backlight-android',  # PianoSensors.cpp reads it defaulting 0 (PianoBacklight.cpp reads 1):
                                # 0 desyncs the curve/revision (Backlight rejects the ambient snapshots)
    'piano-power-policy',       # PianoUsbHost.cpp's port manager reads it defaulting 0 (PianoPower.cpp
                                # reads 1): 0 unhooks the UCSI client from PianoPower's USB-C relay
    # USB debug access (console mirror + gadget net/hid/shell)
    'pstore-console', 'pstore-console-size', 'piano-usb-hid', 'piano-usb-net-txflow',
    # sleep / lid safety pins
    'piano-sleep-state', 'piano-sleep-max', 'piano-policy-lid', 'piano-policy-lid-arm',
    'piano-keyboard-hall-active-low',
    'piano-llcc-island',         # the island depth 4 (the L2 sleep REA's llcc pin; the daily line keeps
                                 # it explicit - governed A|4 but a runtime pin, pruned would read the
                                 # compiled 4 and lose the audit's explicit pin)
    # clock / timezone, store mode, store binding, the Showcase scanout
    'droidvm-utc', 'droidvm-tz', 'data-store-concurrent', 'native-gop-display-shot',
    'native-ufs-shared-part', 'data-store-part', 'data-store-lba',
}


def name_of(arg):
    return arg.split('=', 1)[0]


def governed_names():
    """Every governed token name (the drop file's first column, what --drop-args-file consumes)."""
    names = set()
    for raw in GOVERNED.read_text().splitlines():
        name = raw.split('#', 1)[0].split('|')[0].strip()
        if name:
            names.add(name)
    return names


def droppable_names():
    """Names the governed-defaults file can actually remove: a class A/E/P/V row with no B/C/D/X
    retention row for the same token - the file's own precedence ("A retention row takes precedence
    if the same token also has rows pinning compiled defaults"), the same rule build-k273-esp.py
    --drop-args-file applies through prove-args-defaults.py allowed_to_drop."""
    droppable, retained = set(), set()
    for raw in GOVERNED.read_text().splitlines():
        body = raw.split('#', 1)[0]
        fields = [f.strip() for f in body.split('|')]
        if len(fields) < 2 or not fields[0]:
            continue
        (retained if fields[1] in 'BCDX' else droppable).add(fields[0])
    return droppable - retained


def base_tokens():
    """The installed base as one merged token list (the loader line's words + the ADT tail's words)."""
    return BASE_LINE.split() + BASE_TAIL.split()


def pruned_names():
    """The names this profile drops: droppable (no retention row) on the base line, minus the KEEP pins -
    the file's own precedence: a B/C/D/X retention row beats a compiled-default row, so --drop-args-file
    (prove-args-defaults.py allowed_to_drop) would never remove a retained token and the prune must not
    claim it either."""
    on_line = {name_of(x) for x in base_tokens()}
    return sorted(droppable_names() & on_line - KEEP - set((*CPU_DROPS, *DRIVER_DROPS)))


def build():
    """(merged line, split result, record) for the M2 profile, or SystemExit when a budget refuses."""
    base = base_tokens()
    names = [name_of(x) for x in base]
    if len(set(names)) != len(names):
        raise SystemExit(f'the pinned base line carries a duplicate name: {sorted(n for n in names if names.count(n) > 1)}')
    base_merged = ' '.join(base)
    drop = pruned_names()
    edits = [*STAGE2, *CPU_OVERRIDES, *GPU_OVERRIDES, *NPU_ARGS]
    edit_names = {name_of(x) for x in edits}
    if len(edit_names) != len(edits):
        raise SystemExit('the M2 profile edits carry a duplicate name')
    # Governance retention rows and KEEP pins protect explicit edits from the prune.
    conflicts = droppable_names() & edit_names - KEEP
    if conflicts:
        raise SystemExit(f'the governed prune conflicts with M2 profile edits: {sorted(conflicts)}')

    explicit_drops = [*CPU_DROPS, *DRIVER_DROPS]
    excluded = edit_names | set(drop) | RETIRED | set(explicit_drops) | {boot_args.PROP}
    kept = [x for x in base if name_of(x) not in excluded]
    retired = sorted(RETIRED & set(names))
    cpu_drops = sorted(set(CPU_DROPS) & set(names))
    line = ' '.join(kept + edits)
    words = line.split()
    names = [name_of(x) for x in words]
    if len(set(names)) != len(names):
        raise SystemExit(f'the M2 line carries a duplicate name: {sorted(n for n in names if names.count(n) > 1)}')

    # the k27 0066 split the builder performs (force: the piano-* arguments live in the ADT tail)
    kept_loader, tail = boot_args.fit(words, 'macos', force=True)
    loader = ' '.join(kept_loader)
    tail_text = ' '.join(tail)
    merged_bytes = len(loader.encode()) + 1 + len(tail_text.encode())
    if merged_bytes >= boot_args.MERGED_MAX:
        raise SystemExit(f'the M2 merged args are {merged_bytes} bytes; the kernel takes fewer than {boot_args.MERGED_MAX}')
    if merged_bytes >= 3900:
        raise SystemExit(f'the M2 merged args are {merged_bytes} bytes; this profile targets fewer than 3900')

    record = {
        'status': 'HOST_PROFILE_NOT_DEVICE_TESTED', 'kind': 'm2-sleep-args',
        'about': 'the installed c17 daily line with stage-2 deep-sleep, cool-skin CPU overrides and the NPU daily set, '
                 'fitted under the merged budget by the governed-defaults prune',
        'base': {'from': '20261201-combined17/c17/base/esp-k273-v131y12y-v10-final-poolonly.json',
                 'line_bytes': len(BASE_LINE.encode()), 'tail_bytes': len(BASE_TAIL.encode()),
                 'merged_bytes': len(base_merged.encode()), 'tokens': len(base)},
        'stage2': list(STAGE2), 'npu': list(NPU_ARGS),
        'drop': drop, 'retired': retired, 'cpu_drops': cpu_drops, 'keep_pins': sorted(KEEP),
        'line_bytes': len(loader.encode()), 'tail_bytes': len(tail_text.encode()), 'merged_bytes': merged_bytes,
        'tokens': len(words),
        'budgets': {'merged_max': boot_args.MERGED_MAX, 'target': 3900,
                    'line_max': boot_args.line_max(kept_loader)},
        'builder': {'--drop-args-file': 'tooling/k273/m2-sleep-drop.txt', '--drop-arg': explicit_drops, '--arg': edits,
                    '--split': True},
    }
    return line, loader, tail_text, record


def drop_file_text():
    """The --drop-args-file payload: one governed name per line, the KEEP pins named as kept."""
    rows = []
    for name in pruned_names():
        rows.append(name)
    header = (
        "# m2-sleep-drop.txt - the M2 deep-sleep profile prune (tooling/k273/m2-sleep-args.py, generated\n"
        "# from tooling/k27/args-governed-defaults.txt minus the KEEP pins and minus every name with a\n"
        "# B/C/D/X retention row (the file's precedence: a retention row takes precedence over the\n"
        "# compiled-default rows); the unit test tooling/k273/test-m2-sleep-args.py asserts this file\n"
        "# matches). build-k273-esp.py consumes it as --drop-args-file; every name's compiled default\n"
        "# equals the installed line value (the governance checker proves it), so the runtime is\n"
        "# unchanged. Kept governed pins (NOT here): "
        + ' '.join(sorted(KEEP & governed_names())) + '\n')
    return header + '\n'.join(rows) + '\n'


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', type=Path, metavar='DIR', help='write m2-sleep.line, m2-sleep.tail and m2-sleep.json there')
    a = p.parse_args()
    line, loader, tail_text, record = build()
    print(f'line  ({len(loader.encode()):4d} B): {loader}')
    print(f'tail  ({len(tail_text.encode()):4d} B): {tail_text}')
    print(f'merged: {record["merged_bytes"]} B of {record["budgets"]["merged_max"]} (target < '
          f'{record["budgets"]["target"]}), {record["tokens"]} tokens, {len(record["drop"])} governed tokens pruned')
    if a.out:
        a.out.mkdir(parents=True, exist_ok=True)
        (a.out / 'm2-sleep.line').write_text(loader + '\n')
        (a.out / 'm2-sleep.tail').write_text(tail_text + '\n')
        (a.out / 'm2-sleep.json').write_text(json.dumps(record, indent=1) + '\n')
        (a.out / 'm2-sleep-drop.txt').write_text(drop_file_text())
        print(f'written: {a.out}/m2-sleep.line, m2-sleep.tail, m2-sleep.json, m2-sleep-drop.txt')


if __name__ == '__main__':
    main()
