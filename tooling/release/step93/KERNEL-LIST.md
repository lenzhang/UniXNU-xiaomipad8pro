# Step 93 kernel list (final 2026-12-24 05:17)

Branch `int/s36p93`. Base: `claude/fix-v6-kernel-ool-submit-1224` at 803814a02, the final v6 line:
- submit ABI 6, with out-of-line Submit records accepted by the kernel entry;
- review done and its one P1 fixed; transient-charge rule proved;
- contains `claude/submit-v6-1223` b124a024f (the submit_retry / submit_spans / submit_entry counters).

## Merged in this order, one at a time, with the build check after each
1. `sol/sol-perf-gpu-kernel-map-locks-1223` d64c3149d: W-025, fence watchdog and map locks.
2. `claude/gpu-idle-ifpc-hwcg-1223` 42047ce6c: W-065, IFPC and clock gating. It sits on 04df3b32c, an ancestor of the base.
3. W-081 from `claude/land-npu-dsp-1223` d552755c6, PATH-RESTRICTED (not a merge; the media line dd8cb1fe7 is not included): package/PianoFastrpc (tree 30f2576e569d) and tooling/native/fastrpc (tree d2483d1c78d0) taken whole, plus W-081's tooling/k27/build-native-piano-fastrpc.sh (our PianoSensors include path kept). Commit ec421291c. W-128: the abi-match pattern gains PianoFastrpcUser.h and cdsprpc_darwin.h (expected headers 9).
4. `claude/w165-waits-console-1223` 80fbc3890: patch 0177 and the PianoDwc3 waits. This changes the KERNEL: a new kernel build replaces K-s92, so Step 93 is a never-booted kernel plus a never-booted collection.
5. LEFT OUT: the native touch change `claude/fix-touch-native-all-fingers-1224` 7fd1d8b99. The final touch proof on pad2 ended rc=1: every gesture row delivered, but touch-dark, touch-dark-after and touch-sleep each left an open contact (contact balance failed).

## Not in Step 93
- W-155 and W-160 (trigger: v6 proven on a tablet).
- The charge pump.
- The PianoInput key interrupt.
- Touch re-doze.
- The W-068 sleep change.

## Userland (ABI 6)
- Not part of this branch.
- The install userland will be the ABI-5 92 userland line (92f + 92g + 92h) merged onto the v6 userland (`claude/u93v6-1223` re-based on 803814a02).
- Until that exists, the only ABI-6 set is the v6 job's staged `direct-metal-s36p93v6e-3f881d452`. It is for the collection's RAM proof smoke only, never an install candidate.

## Required before any Step 93 install
- Persistent, kernel-keyed pending-pair boot guard (installer review finding F1, "stage-first is not crash-safe"):
  - The installer writes a pending marker naming the requested new kernel before it pushes the new userland.
  - On every boot, before WindowServer: a pending marker plus a kernel other than the requested one runs the verified rollback of the userland and proves the files equal the rollback stage.
  - Only a successful boot on the requested kernel clears the marker.
  - Pre-ESP command failures also revert while ssh is up.
- Host tests, plus an installer rehearsal that cuts the sequence at each point: after the push, before the ESP write, and power loss.

## Gates
- Per-kext import check lines against the NEW kernel.
- check-native-kexts.
- abi-match: the kernel header (6) against the userland set.
- Installer rehearsal, including the first boot of the new kernel with the OLD (ABI 5) userland. That combination must refuse the mismatch before flashing.
- RAM proof smoke on the collection, with the v6e set:
  - 8 CPUs;
  - first swap;
  - holds failed 0;
  - swaps dropped 0;
  - command_buffers_failed 0;
  - machdep.piano_adreno_submit_entry refusal counters 0;
  - the IFPC boot line;
  - W-081 smoke on pad2.
