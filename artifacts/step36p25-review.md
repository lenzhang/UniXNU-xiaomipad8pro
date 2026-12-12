# Step 3.6.25 host audit

Reviewed release commit `1b7e2a25cfd99a0fc541a55880ab7993c99c8f89` against installed baseline `102390ba13749021a1805113b60145d411568e89`. This receipt omits unit identifiers and private host paths.

## Seal integrity

The release SHA256SUMS digest was `4b65ee810e0cfe622523d641351a8bab76e88b3e1350155addcb0fb2b0199a3e`. All 277 release entries and all 29 Merge #168 producer entries passed independent SHA-256 checks. Both forward and both rollback ESP images passed `fsck_msdos -n`.

## Direct Metal regression

I compiled the chunk retirement and rejected submission cases from the freeze with the render mock. The signed Merge #158 library failed the first case on the unsent second chunk. The Merge #168 producer and both sealed bundle libraries each passed all five cases. The loader trace identified the library used on every run. Both sealed bundles matched the staged trees and passed strict recursive signature verification.

## Packaging

Each lane reproduced the 82 prior and 16 current checks, with five overlapping names. Each link log had 15 clean vtable checks and zero unresolved symbols. All five firmware pins matched both forward ESPs. The 19,023 unique trusted hashes include the entire installed predecessor set and all 57 overlay CDHashes. Both recovery archives covered all 51 hashes. Four signed selectors passed RSA4096 verification. Both wrappers passed host-only rehearsal using a local output directory. All 51 release tooling tests passed.

## Host decision

GO for the reviewed upgrade from Step 3.6.23 with Step 3.6.15 recovery. No open P0, P1 or P2 findings. Both libraries passed 15 render scenarios and the linkage check. The loop and shuffle fixtures, video, audio, microphone, power, sensors and thermal host tests passed. Hardware acceptance remains open for boot, graphics, encoding, audio and power behavior. The full per-unit report stays in the private host checks directory.
