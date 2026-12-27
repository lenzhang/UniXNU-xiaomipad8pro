# The update package

What `publish` writes, `serve` hands out and the tablet's updater (`tooling/update/updater.py`) reads. The code of record is
`tooling/update/package.py` (`check`). `publish` without arguments looks for the finished builds of the build pipeline in
`out/ready/<sha9>/manifest.json`; that pipeline and its `docs/pipeline.md` are not in this branch, so only `--kit KIT --pad PAD` has
been run.

## Layout

```
<store>/token                       the random first part of every path
<store>/update-key.pub              the public key, for macOS's one-time setup
<store>/<unit>/package.json         one tablet's newest package
<store>/blobs/<sha256>              every piece, named by its content, shared by all versions and tablets
```

A package file for a USB stick (`publish --tar piano-update-<anything>.tar`) is a tar of `package.json`, then its `blobs/<sha256>`.

`package.json` is `{"manifest": TEXT, "signature": BASE64}`. TEXT is the manifest's JSON exactly as it was signed; the signature is
ECDSA P-256 over SHA-256 (`openssl dgst -sha256 -sign`). Both are in one file, so a reader never pairs a new manifest with an old
signature. Nothing of TEXT is looked at before the signature holds.

## Manifest, schema 1

A piece is `{"sha256": 64 hex digits, "bytes": N}`.

| Field | Meaning |
| --- | --- |
| `schema` | 1 |
| `unit` | the tablet it is for (`pad1`); another tablet refuses it, because boot_a and the device tree are per unit |
| `version` | `<commit, 9 digits>-<6 digits of the content's hash>`; also `piano-version=` in the boot line |
| `commit`, `subject`, `built` | for people |
| `esp` | `first_lba`, `blocks` (4096 bytes) of the EFI volume the kit was made for; compared with the tablet's own table |
| `system` | file name -> piece: the kernel, its `.adt` and `.trustcache`, the seed; go into `Payloads/v-<version>/` |
| `menu` | the macOS entries of `unixnu.toml`; `path` and `initrd` are names in `system` |
| `default` | the entry that starts |
| `files` | path -> piece: the other files below `EFI/UniXNU`; never `unixnu.toml`, never `Payloads/` |
| `boot_a` | piece: the signed image, written only when the tablet's differs |
| `userland` | `archive`, `apply` (pieces: `userland-update.tar`, `apply-update.sh`), `stage` (hash of the stage's `SHA256SUMS`) |
| `maint` | optional: `args` and `files` (`Image`, `initrd.gz`, `piano.dtb`) of a new maintenance system |

Unknown fields are ignored. The updater refuses a manifest whose menu names a kernel without its `.adt` or `.trustcache`: the
firmware reads both from beside the kernel.
