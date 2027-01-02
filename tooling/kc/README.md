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

## EndpointSecurity

`com.apple.iokit.EndpointSecurity` is kept for `xprotectd`, macOS's watch for malware, and for security programs of other makers.
It brings no library of its own (AMFI and quarantine are kept anyway) and takes 0x368 bytes of `__DATA`. All 536 kernel symbols it
reaches are in our kernel (26C5035r and 26C91). It needs k27 0248.

Three of its 93 hooks (slots 47 to 49 of `mac_policy_ops`: a thread's state is set, an exception is delivered, a signal handler is
installed) are newer than our kernel's sources, which never call them. A security program gets no events of these three kinds.

`python3 tooling/kc/check-mac-hooks.py KC` compares the type of every hook of every extension with our kernel's header. Release builds
run it on the collection they link; run it on Apple's collection of a new macOS version first.
