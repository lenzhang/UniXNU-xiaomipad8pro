# Kernel collection feature sets

The `*-fileset-features.json` files pin strings, hex byte sequences, symbols, branches and vtable slots that a built
kernel collection must contain; `check-fileset-features.py` checks them against a collection and its link map
(`tooling/pipeline/build` runs every set on the collection it links).

Rule: a branch that changes a pinned symbol or instruction sequence updates the pin in the SAME commit; pins are
never corrected on trunk from another branch's collection.

## File systems

Apple's mac17j collection (27.3.1, 26C91) has 13 file system extensions. `kc-keep.txt` keeps 11 of them:

| Extension | What it is for |
| --- | --- |
| `apfs`, `hfs` | Mac disks |
| `lifs` | everything FSKit mounts: exFAT and MS-DOS (FAT12, FAT16, FAT32), FTP, file systems from the App Store. Apple has no kernel extension for exFAT or FAT any more: `fskitd` runs the file system as an app extension, and `lifs` shows it to the kernel |
| `cd9660`, `udf`, `cddafs` | data discs and audio CDs |
| `smbfs`, `nfs`, `webdav`, `autofs` | network volumes |
| `tmpfs` | `mount_tmpfs` |

`acfs` and `acfsctl` (Xsan, storage networks of several Macs) stay out. They do not link: `acfs` imports `_FREE` and `_MALLOC`,
which the kernel we build does not export. `acfs` would also take 168 KB of `__DATA`, and about 150 KB are left, the largest piece
25 KB.

NTFS is in neither collection. macOS 27 still has `ntfs.util`, but no extension and no FSKit module behind it: a Mac does not mount
NTFS either.

`filesystems-fileset-features.json` and `netfs-fileset-features.json` check a linked collection for them.
