# Step 3.6.25 standalone kernels

Build both arm64e `DEVELOPMENT_ARM64_BCM2837` lanes from
`7d0448346a21b89c8e33c6cee207a42174acff12`. Use the matching mac17j
payload and `K273_PINS` from `tooling/repro` for each lane.

| Lane | Build | Pins | Final kernel SHA-256 |
|---|---|---|---|
| beta1 | 26C5035r | `pins.json` | `eec76d562043443ce6ed294eae13d6d31b1ab649400498210deef576b9072a17` |
| 26c60 | 26C60 | `pins-26c60.json` | `4658f393e6d0a6031a888077dbb25fd412787aa30d6d6b253c5925092b99ab41` |

Use a separate empty `K27_BUILD_ROOT` per lane. With the pinned inputs
and the Step 3.6.24 warning flags in `K27_BUILD_WARNING_FLAGS`, run

```sh
K27_TREE_TOP=66 PIANO_K27_GPU_TIER_WC=1 PIANO_K27_ARMDT_OPTIONS=1 \
  K27_BUILD_WERROR=1 python3 tooling/kernel/build-kernel.py --line k273
```

The ordered plan has 49 baseline patches and 100 repository patches
(3 k27-baseline, 83 k27, 4 k273, 9 ArmCpu and 1 ArmDTPlatform).
The driver applies 0073 for context and reverts it last, leaving 99
active repository patches. The patched XNU tree is
`9f4d48ffe4f8d946192020c36c9e42b026061bc9`. Both builds compiled and
force-loaded a fresh `libArmCpu.a` through 0009 with SHA-256
`d8cbb436ced4c94b27bf37a8e3ea1d12d9b69051616ae4763e091e89dacb44a6`.

Each final `mach.development.bcm2837` is 20,812,184 bytes. Verify it
with `shasum -a 256 -c SHA256SUMS` in the staging directory. The original
`kernel.build-record.json` records the digest of the larger
`mach.development.bcm2837.unstripped.noctf` intermediate in `kernel.sha256`.

## Host collections

Build the native drivers from the same revision in isolated output trees
with each lane's recipes and final executable. Use
`tooling/k27/build-native-image.sh` with `PIANO_KC_ONLY=1`, `KC_LINE=k273`,
`KC_COMPACT_LINKEDIT=1` and the full `usbhost-a2` profile. Supply the
private microphone calibration and Endfire module through
`PIANO_AUDIO_MIC_NS` and `PIANO_AUDIO_FLUENCE`. The 26C60 lane uses
`PIANO_XHCI_ABI` derived from its pinned payload with `xhci-abi.py derive`.
Both ABI checks covered 427 slots.

| Lane | Unsigned host BootKernelCollection SHA-256 | Feature checks |
|---|---|---|
| beta1 | `fcab3c66fa2a5095bfaccc5c068f14809649aadc66ccba768b05907c720316e0` | 16/16 |
| 26c60 | `3affe624eb06e4c883d5d45b0a7b3995efb29340dc2502199f305bedfd4bc1fb` | 16/16 |

Each collection linked 31 native kexts and one codeless bundle with zero
link warnings or unresolved symbols. A replay resolved 44,104 lookups
across 1,589 distinct names per lane and reproduced both the collection
and its native symbol map byte for byte. The checks include PianoVideo,
PianoAudio, PianoPower, PianoSensors and PianoThermal. Only the private
pins are linked into PianoAudio. No device or application dispatch tests
were performed.

## Linked evidence

The `-force_load` entries in both `.linkarchives` files name the
corresponding lane's platform archives. The standalone executables have
zero undefined symbols. Removing just 0152 from either patched XNU index
recovers the Step 3.6.24 tree `eceae78a0469589127b58d9b40a9226cb6200f7f`.
The ArmCpu series applies separately to the platform source.

* **0150** — The 652 bytes of `_piano_cpuidle_enter` match Step 3.6.24
  (SHA-256 `f6c1b25b6c545135059b31c0994f28dbd65d90ea87e6d798289af11d3ce19da6`).
  The wake check reads `ISR_EL1` after the idle choice and before the
  decrementer cap and idle call.
* **0151** — The four-byte `piano-oryon-prime-pull` tunable defaults to
  zero. The calls from `_thread_dispatch`, `_thread_select` and
  `_sched_amp_choose_processor` reach `_piano_oryon_on_core`,
  `_piano_oryon_became_idle` and `_piano_oryon_choose_idle`, respectively.
* **0152** — Both flat `hw.optional` nodes have kind `0x81e00002`
  (read-only integer). Each `oid_arg1` shares storage with the corresponding
  `arm.` and legacy NEON selectors. The table shows the linked addresses.
* **ArmCpu 0009** — At offset `+0x280` in `ArmCpu::start`, the call
  converts 1,000,000,000 ns to Mach ticks. The next three instructions
  load the result and store it in `gTimerStatsHz`. The entire 1,896-byte
  function has zero `mrs CNTFRQ_EL0` instructions.

| Site → target | beta1 | 26c60 |
|---|---|---|
| AdvSIMD → gARM_AdvSIMD | `ffffffe001e49c00 → ffffffe001e49170` | `ffffffe001e4dc00 → ffffffe001e4d170` |
| AdvSIMD_HPFPCvt → gARM_AdvSIMD_HPFPCvt | `ffffffe001e49c50 → ffffffe001e491c8` | `ffffffe001e4dc50 → ffffffe001e4d1c8` |
| BL → nanoseconds_to_absolutetime | `ffffffe0062090e8 → ffffffe005b93588` | `ffffffe0062150e8 → ffffffe005b9f588` |

## Recheck a lane

Set `kernel` to the final standalone executable and `kc` to the corresponding
unsigned test collection. Run from the repository root. The JSON checks
section ownership, symbols, branch destinations and instruction sequences.
Its two byte patterns cover the idle guard and the timer conversion. The
timer pattern is scoped to `ArmCpu::start` and skips the `bl` with `??`, so
it holds for every collection. The second check follows pointers and scopes
the call and register scan to `ArmCpu::start` in both files.

```sh
python3 tooling/kc/check-fileset-features.py "$kc" \
  tooling/kc/step36p25-fileset-features.json --out "$kc.features.json"

python3 - "$kernel" "$kc" <<'PY'
import importlib, json, struct, sys
from pathlib import Path
sys.path.insert(0, 'tooling/kc')
from fileset_kc import Kernelcache, load_commands
from kc_layout import kernel_segments, use_kernel_base
link = importlib.import_module('kc-build')
checks = json.loads(Path('tooling/kc/step36p25-fileset-features.json').read_text())
# the link-invariant words before the call (the needle skips the bl with ??)
pattern = bytes.fromhex(checks['ArmCpu start converts one second to Mach ticks']['hex'][0].split('?')[0])

for path in sys.argv[1:]:
    data = Path(path).read_bytes()
    if struct.unpack_from('<I', data, 12)[0] == 12:
        kc = Kernelcache(data)
        table = kc.macho('com.apple.kernel')['symtab']
        pointers = {p: t for p, _, t, *_ in kc.chained_sites()}
        image, base = data, kc.base
    else:
        table = next(struct.unpack_from('<4I', data, p + 8)
                     for cmd, p, _ in load_commands(data) if cmd == 2)
        seg = kernel_segments(data)
        base = use_kernel_base(seg)
        image = bytearray()
        for s in sorted(seg.values(), key=lambda s: s['va']):
            if not s['filesize'] or s['name'] == '__LINKEDIT':
                continue
            pos = s['fileoff']
            image.extend(bytes(s['va'] - base - len(image)))
            image.extend(data[pos:pos + s['filesize']])
        pointers = {p: t for p, t, *_ in link.threaded_rebases(image, data, seg['__TEXT'])}
    symbols = link.symtab_lookup(data, table)
    def va(name):
        value, = symbols[name]
        return value
    for name, neon in [('AdvSIMD', 'neon'), ('AdvSIMD_HPFPCvt', 'neon_hpfp')]:
        oid = va('_sysctl__hw_optional_' + name)
        assert pointers[va('___startup_SYSCTL_entry_sysctl__hw_optional__' + name) + 16] == oid
        assert pointers[oid] == va('_sysctl__hw_optional_children')
        kind, = struct.unpack_from('<I', image, oid - base + 20)
        assert kind & 0xc000000f == 0x80000002
        assert image.startswith(name.encode() + b'\0', pointers[oid + 40] - base)
        for key in (name, 'arm_' + name, neon):
            assert pointers[va('_sysctl__hw_optional_' + key) + 24] == va('_gARM_' + name)
    start = va('__ZN6ArmCpu5startEP9IOService')
    end = min(a for group in symbols.values() for a in group if a > start)
    code = image[start - base:end - base]
    assert not any(w & ~31 == 0xd53be000 for w, in struct.iter_unpack('<I', code))
    call = code.index(pattern) + 16
    word, = struct.unpack_from('<I', code, call)
    assert link.branch_destination(word, start + call) == va('_nanoseconds_to_absolutetime')
    adrp, store = struct.unpack_from('<II', code, call + 8)
    pages = link.signed(((adrp >> 5 & 0x7ffff) << 2) | (adrp >> 29 & 3), 21)
    page = ((start + call + 8) & ~4095) + pages * 4096
    assert page + ((store >> 10) & 4095) * 8 == va('__ZL13gTimerStatsHz')
    print(path, 'aliases and ArmCpu call verified', hex(start + call))
PY
```
