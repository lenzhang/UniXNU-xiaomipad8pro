# SPDX-License-Identifier: GPL-2.0-or-later
# The bridge builds a locked dependency graph. A first build needs Cargo's registry.
export PATH="${CARGO_HOME:-$HOME/.cargo}/bin:${LLVM_BIN:-$(brew --prefix llvm)/bin}:$PATH"
export LLVM_AS=${LLVM_AS:-$(command -v llvm-as)} CARGO_INCREMENTAL=0
export DEVELOPER_DIR=${DEVELOPER_DIR:-$(xcode-select -p)}
