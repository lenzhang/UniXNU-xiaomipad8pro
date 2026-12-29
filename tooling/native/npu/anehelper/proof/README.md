# The proof line

The first helper that answered neural-engine requests: a synchronous process that reads the compiler's `net.plist` and
computes it with Accelerate (or, with a llama.cpp tree, through ggml). A developer starts it by hand on a tablet with
`piano-aned-helper-proof`; it is never staged. `build-proof.sh` builds it, `tests/run-anehelper-host.sh` tests it.

The installed helper (`..`) does not share its graph reader. The two disagree about `Step` of a convolution: the
installed one reads `[width, height]`, which is what the 330-network sweep against the system's own CPU runtime
measured (branch `claude/npu-helper-installed-1225`, commit `e28d711b9`); this one reads `[height, width]`, which only
its own fixtures use. They agree wherever both strides are equal.
