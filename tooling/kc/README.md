# Kernel collection feature sets

The `*-fileset-features.json` files pin strings, hex byte sequences, symbols, branches and vtable slots that a built
kernel collection must contain; `check-fileset-features.py` checks them against a collection and its link map
(`tooling/pipeline/build` runs every set on the collection it links).

Rule: a branch that changes a pinned symbol or instruction sequence updates the pin in the SAME commit; pins are
never corrected on trunk from another branch's collection.
