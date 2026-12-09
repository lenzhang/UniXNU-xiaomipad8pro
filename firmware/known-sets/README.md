# Piano firmware known sets

One JSON per stock firmware build this port accepts: every firmware file a driver or build gate pins, as
`{pin, name, path (partition:stock path), bytes, sha256}` plus the set's charger (MCA) property-id table. No
firmware blob is ever committed here (or anywhere in this repository).

- `os3.0.303.json` — stock HyperOS **OS3.0.303.0.WPYCNXM** (pad1). Values are the repository's own OS3 pins,
  unchanged; this set is the default (`piano-fwset` unset means os3).
- `os4.0.5.json` — stock HyperOS **OS4.0.5.0.XPYCNXM** (pad2), collected 2026-11-30 from that unit's
  full partition backup: modem_a/bluetooth_a FAT via mtools, super.img's odm_a/vendor_a via
  `tooling/firmware/lpunpack-min.py` + `fsck.erofs --extract` (both EROFS), hashed in a temp copy that was
  deleted afterwards. Partition-level hashes are quoted from the backup's own `SHA256SUMS.txt`.

## What differs OS3 → OS4.0.5 (2026-11-30 extraction)

| File | OS4 verdict |
|---|---|
| `fs19xx.fsm`, `novatek_*_fw_{boe,csot}.bin`, `MCU_Upgrade.bin`, `gen80000_gmu.bin` | **byte-identical to OS3** — audio, touch, keyboard and the GMU pin carry over |
| `gen80000_sqe.fw` / `gen80000_aqe.fw` | **changed**: OS4 ships the larger 13T-sized images (111892 / 25340 B) the driver's `NativeAdrenoFirmware.cpp` already pins |
| `gen80000_zap.mbn` | changed, unit-signed (pad2's own digest recorded; TZ PAS authenticates) |
| `vpu35_4v.mbn` | **changed** (2413256 B vs OS3's 2409160): the video pin refuses; an unsigned sibling appears |
| `amss20.bin` | changed (6930496 B, = the OS4.0.6 OTA's `amss.bin`); first 512 KiB changed; the name-based Wi-Fi selection (`bd_p81.elf`, `regdb_xiaomi.bin`, …) survives |
| Bluetooth | the `gngbt*` files are **gone**: OS4 ships `brhbtfw10.tlv` (ROM 0x10) and `brhbtfw20.mbn` (ROM 0x20) — the kext's `gngbtfw20.mbn` name gate no longer matches |
| ADSP `image/adsp.*` | rebuilt (37 of 56 segments differ) but the MCA property registry is identical — see `mca` in the JSONs |

## MCA property ids (the silent-failure pin)

`package/PianoPower/PianoMca.h` expected HyperOS 4 to insert a property at 0x2100b and shift the later ones by
one. pad2's OS4.0.5.0 charger firmware proves the opposite: the property registry records in the ADSP
(`adsp.b10`, 64-byte descriptors with the id at +0x10 and the class mask 0x21000 at +0x14) match record-for-record
with identical ids after the segments' +8 byte layout shift, and no PD-class id appears or disappears anywhere in
the 56 segments. The OS4 set therefore carries the **same** ids as OS3 (with the evidence in its `mca` block), and
MiPPS stays allowed. A set whose ids are not derivable sets `mca.mipps = "refuse"` and the driver falls back to
plain PD.

## Selection

Boot arg `piano-fwset=os3|os4` (default os3). Drivers consult the active set when their build-time pin misses and
refuse/degrade loudly (one console line naming the file and the set) on a hash that is in no set. Build gates take
the same selection from `PIANO_FWSET`. Regenerate the C tables the kexts embed with:

```sh
python3 tooling/firmware/make-fwset-header.py --out-dir OUTDIR
```

**A kext embeds the real sets only.** Each kext build generates its tables from this directory alone (no `--sets`) into
its own gen dir (`out/native-kexts/<Kext>/gen`): PianoPower, PianoAudio, PianoVideo, PianoA830 and PianoWifi. Host tests may
add fixture sets with `--sets <fixtures dir>`, but only into their own build directories. A fixture selected by name on a real
unit is a hazard: `piano-fwset=shift` would send the Power suite's shifted MCA property ids to the charger firmware, writes
included. `tooling/firmware/check-kext-fwsets.py GEN_DIR` fails unless a directory holds exactly what this directory generates
(a fixture set, a fixture standing in for a real set's name, a missing real set, a stale or an edited table);
`tooling/k27/build-native-kext.py` runs it on every `PianoFwSets.c` it compiles, and each wrapper runs it right after
generating the kext's tables.

To re-collect OS4 values from a backup (no blob enters the repo):

```sh
B=.../backup-20261130-OS4.0.5.0
mcopy -i "$B/modem_a.img" -s ::image "$T/modem-image"        # amss20.bin, adsp.*
mcopy -i "$B/bluetooth_a.img" -s ::image "$T/bt-image"       # brhbt* / gngbt*
python3 tooling/firmware/lpunpack-min.py --partition odm_a --partition vendor_a "$B/super.img" "$T/super"
fsck.erofs --extract="$T/odm" "$T/super/odm_a.img"           # fs19xx.fsm, vpu35_4v.mbn, novatek, MCU, gen80000_zap
fsck.erofs --extract="$T/vendor" "$T/super/vendor_a.img"     # gen80000_{sqe,aqe,gmu}
# hash, transcribe into the JSON, delete $T
```
