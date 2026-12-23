#!/bin/bash
# Host tests of the neural-engine helper (ASan + UBSan builds, synthetic graphs): the C graph executor and the request
# handling behind a fake transport; with ANEGGML_LLAMA_DIR also the translation into the graph library.
set -euo pipefail
cd "$(dirname "$0")"
python3 test_anegraph_c.py "$@"
python3 test_anecore.py "$@"
# The translation into the graph library: runs when ANEGGML_LLAMA_DIR names a built llama.cpp tree, else skipped.
python3 test_aneggml.py "$@"
