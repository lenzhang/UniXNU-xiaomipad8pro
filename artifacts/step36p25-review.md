# Step 3.6.25 host audit

Reviewed release commit `1b7e2a25cfd99a0fc541a55880ab7993c99c8f89` against installed baseline `102390ba13749021a1805113b60145d411568e89`. This receipt omits unit identifiers and private host paths.

## Seal integrity

The release SHA256SUMS digest was `4b65ee810e0cfe622523d641351a8bab76e88b3e1350155addcb0fb2b0199a3e`. All 277 release entries and all 29 Merge #168 producer entries passed independent SHA-256 checks. Both forward and both rollback ESP images passed `fsck_msdos -n`.
