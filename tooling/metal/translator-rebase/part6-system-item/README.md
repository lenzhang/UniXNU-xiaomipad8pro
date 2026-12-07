# NAM2 R4a Part 6 · pad1 system Metal

**PACKAGE-ONLY on the recorded w49-r5u9k boot.** The ESP's 40 loaded modules contain the predecessor's three CDHashes. They lack Part 6's NAM, Turnip and GL compiler CDHashes. A passing isolated probe or injected GravityMark run qualifies those clients. WindowServer and hardened Metal clients use the system plug-in and require its platform trust.

The live-first single-item wrappers journal Data files. Their installed-trust receipt attests that the payload already matches code in the boot cache. They have no NAM profile or runtime trust loader. The general userland stage can report missing hashes and generate a boot cache. Runtime trust uses the Apple Image4 and entitled loader path described in `docs/userland.md` §7.1. There is no supported runtime trust unload in this workflow. Use the w49 package and reboot sequence below for this build.

## Package inputs

- `manifest.json` pins the release tar, the predecessor ESP and Data identities, and the five Part 6 files with their modes. The three Mach-Os have per-slice CDHashes and Mach-O UUIDs. The four changed destinations are the three Mach-Os plus the full bundle's `Contents/_CodeSignature/CodeResources`. Both copies of `Info.plist` have the original bytes.
- `root/` and `deployment.tsv` are the full w49 userland deployment input including those four changes. `target-installed-manifest.tsv` and `target-installed-SHA256SUMS` are the expected corresponding stage metadata. Keep the existing add-on link records. The linked NAM and Turnip are served by the read-only App Cryptex bindfs view of the writable Data backing bundle. The add-on's separate discovery plist and its symlinks retain their recorded bytes.
- `kernel.macho.trustcache` is the candidate boot payload. It retains all old hashes, adds the three new ones in the w49 release module and retains all 39 vendor modules byte for byte. The original 40-module bundle uses a historical UUID for its first module. The generic `stage.add_trust` rejects it when comparing the reconstructed module. Preparation uses the sealed w49 record to identify that module and the pinned 39-module vendor payload, then builds and checks the replacement with the existing C179 builder.
- `rollback-userland.json` supplies the w49 release-record entry for removal of the new CodeResources row during rollback to the predecessor. The predecessor's deployment supplies the three original Mach-Os and the existing stage/links. The w49 installer can leave the empty `_CodeSignature` directory when retiring its file.
- `SHA256SUMS` covers the item files and package metadata. The full deployment table pins the rest of its userland files. The preparation log records the host-side file replay.

## Prepare again on the host

From the translator worktree, supply the archived `w49-r5u9k` build, the signed Part 6 tar from the Part 6 report and a new output directory with an existing parent.

```sh
python3 -B tooling/metal/translator-rebase/part6-system-item/prepare.py \
  "$R5U9K" "$PART6_TAR" "$ITEM"
(cd "$ITEM" && /usr/bin/shasum -a 256 -c SHA256SUMS)
```

The prepare command runs w49's manifest and trust gate against both caches and replays the installed GPU rows with the archived release installer in a disposable host directory. It checks file bytes, modes, link targets, rollback receipt behavior and the Part 6 signature seal. The fakeroot uses the invoking user's uid and gid and represents bindfs by its recorded layout. The package declares root:wheel for installation. Live GUI and kernel mount behavior are checked on pad1 after packaging.

## Lead procedure after the isolated Part 6 probes and GravityMark pass

1. Record A on the r5u9k boot. Open a regular system Metal client such as Maps and render a scene. Record panel/desktop health, boot UUID, the boot ESP identity and the process mapping evidence below. Use the installed Metal selection with injector and driver override variables absent.
2. Compose a successor ESP using the r5u9k seed, KC, ADT and boot arguments with this item's candidate `kernel.macho.trustcache`. In the release bindings' `userland-records.json`, register the sealed candidate ESP SHA-256 with the path and SHA-256 of this item's `deployment.tsv`, the predecessor's typed launch rows, and this item's `rollback-userland.json` map as `rollback_userland`. Use the original top-level `links` map. Pin the expected stage from the item. Keep the sealed r5u9k predecessor and its published deployment receipt available to the selected w49 installer. Qualify the composed ESP and stage with the w49 preflight and host replay before selecting the pad. The item contains ESP inputs and a host GPU file replay. It still needs this successor ESP and its normal release checks.
3. Apply with the release-bound w49 installer in one invocation, passing the candidate ESP directory, this item's deployment directory, and the verified predecessor record. Use the release's normal login options if needed. Save the emitted run folder for revert.

   ```sh
   "$W49_INSTALL" --pad pad1 --esp "$CANDIDATE_ESP" --userland "$ITEM" \
     --expect-record "$R5U9K_ESP/esp.json" --rollback-on-fail
   ```

   The supported w49 sequence boots with candidate trust before deployment, then reboots after deploying a changed userland. Its bindfs snapshot can flag that the views need a refresh following atomic file replacement. A fresh WindowServer must load the new NAM and Turnip, and every existing Metal client must exit and relaunch to replace its mappings, including Safari/Chrome GPU helpers if in use. The GL compiler is launched by a fresh request. The package boot sequence accomplishes the process and view turnover. An app restart alone leaves WindowServer's old mapping.
4. Verify B with the new boot and new WindowServer. Relaunch the same system Metal client and render the same scene before the read-back. Run native Metal GravityMark in its normal system-driver configuration and check panel progress, Metal/dyld errors and WindowServer crashes. Require the w49 GUI/userland gates and the evidence below.
5. Revert through the same release-bound installer and its original apply run folder. Then repeat A using the restored boot, new WindowServer and a fresh instance of the same client.

   ```sh
   "$W49_INSTALL" --pad pad1 --rollback "$APPLY_RUN"
   ```

   Verify the predecessor ESP/trust identity, three original Mach-Os, removal of CodeResources, restored stage metadata and the A UUIDs. Keep the installer logs and process evidence alongside the B results.

## Loaded-image read-back on pad1

From an authorized root shell with this item's `manifest.json` and `verify-mapped.py` in the same directory, run this in each arm. Supply the actual PID of the rendering client or its GPU helper, and a fresh private evidence path. Use `before` both for A and the restored A and `after` for B.

```sh
python3 -B ./verify-mapped.py before "$CLIENT_PID" "$A_EVIDENCE"
python3 -B ./verify-mapped.py after  "$CLIENT_PID" "$B_EVIDENCE"
python3 -B ./verify-mapped.py before "$CLIENT_PID" "$RESTORED_A_EVIDENCE"
```

The verifier hashes the Data and App Cryptex paths, captures WindowServer and client process identities, and matches each process's `sample` Binary Images entries for NAM and Turnip to their Mach-O UUIDs and system bundle paths. Compare the saved boot UUIDs and process start identities across the three arms. A matching pathname or SHA-256 of disk bytes establishes disk state. If profiling is unavailable or denied, or either live image identity cannot be obtained under the existing policy, record the arm as unverified. The GL compiler retains the same Mach-O UUID after signing, so its identity is pinned by SHA-256 and CDHash. Use a GL compilation workload through the system plug-in to verify execution of the installed helper. The isolated kit's GL/XPC row exercises its staged copy.
