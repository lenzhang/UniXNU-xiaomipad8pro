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
| ADSP `image/adsp.*` | rebuilt (37 of 56 segments differ) and whether the MCA ids moved by one is open — see `mca` in the JSONs |

## MCA property ids (the silent-failure pin)

The charger firmware of HyperOS OS4.0.6.0 has one more USB-C property, at 0x2100b, and every id from there on is one higher
than in OS3.0.303: PD state 0x2100d → 0x2100e, pd_verified 0x21010 → 0x21011, the source's list 0x21011 → 0x21012, the PPS request
0x21017 → 0x21018, the fixed one 0x21018 → 0x21019, and so on to 0x21027 → 0x21028. 0x21001–0x2100a and the charger, pump
and gauge classes are unchanged. This is read in the getter and setter tables of the two `adsp.b19` (W-525);
Project-SunUEFI's Linux driver carries the same table for OS4.0.6.0. A wrong id is not refused: the firmware
answers with the neighbour's value, or takes the write and does nothing.

An earlier version of this section said the opposite, from four records in `adsp.b10` that are the same in both systems.
OS4.0.6.0 has those records too, with the moved table: they are not the ids.

The tablet's charger firmware (the `modem` partition) and the files a set is chosen by need not be of one version, so the
set does not decide this. Both sets carry the OS3 ids, and the codec asks the firmware at every link-up, before anything else,
and moves them when it has the other table (`PianoMca.c`, `judge`; `docs/drivers/charging-buck-session.md`). OS4.0.5.0 is
open: its `adsp.b19` has the size of OS4.0.6.0's, but pad2 had the OS3 ids on 2026-12-06 (a drive) and 2026-12-16/17 (a charger),
and which firmware it ran then is not recorded. `sysctl -n machdep.piano_power_charge | grep usb-c-ids` on that tablet answers it.

A set whose ids are not derivable sets `mca.mipps = "refuse"` and the driver falls back to plain PD.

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
