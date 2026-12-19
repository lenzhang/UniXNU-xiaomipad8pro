# Loader kit: the loader boot_a and the Apple boot logo on the package path

Host-only tools (no device, no pad lock). The order a package step N uses them in, after its own register script
(`register-loader-step.py` needs N to be a registered `--step`):

1. `apply-to-release-tree.sh N [RELEASE_TREE]` : the four loader commits of this branch cherry-picked onto the release tree and then
   `register-loader-step.py N --repo RELEASE_TREE --apply` (`BOOT_LOGO_STEP = N`, the three release tests run, one commit);
   in one sitting, the tree is put back where it was if any part fails. (Tried on a clone of the 4a6b7c1c0 tree: clean, 13 s.)
2. `build-loader-boot-a.sh --pad PAD ...` : a unit's signed loader. Since 2026-12-19 the FD carries the track fix (BootPicturePaint leaves the meter to XNU):
   pad1 e3739c0f and pad2 0961a17e (FD f2816c00, built from claude/opus-loader-1219; pad1 RAM-proven 12-19 r2). The older
   pad1 image 1eb17bb3 (FD 7c344f5c) shows the doubled track (38 -> 70 -> 38 brightness steps at XNU start and WindowServer).
3. `boot-logo.py fetch --ssh "ssh UNIT" --out FILE` : the logo, rendered on the tablet (the tablet agent runs this).
4. `patch-run-compose.py KIT/logs/run-compose.sh --loader PAD=IMG --selector-key PAD=PUB --boot-logo PAD=FILE --firmware-volume FD_DIR`
   after the make script's own `--selector-v2` rewrite; then compose, derive, seal as the package step does.
5. `verify-loader-kit.py KIT --avbtool AVBTOOL --key PAD=PUB` : the offline gate (13 checks per unit).

`rehearse-unit.sh` runs 1, 4 and 5 on a temporary copy of the release tree (PAD=pad1|pad2; UNIT=<the unit's ledger folder> required); `test-loader-kit.py`
holds the unit tests. The plan and the RAM-proof checklist are in the lead's display host-check area (LOADER-LOGO-PLAN.md).
