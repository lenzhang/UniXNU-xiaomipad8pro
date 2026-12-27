#!/bin/bash
# Build the sweep worker against a specific translator checkout.
set -euo pipefail
tree=$(cd "${1:?translator directory}" && pwd -P)
build=${2:?worker build directory}
scripts=$(cd "$(dirname "$0")" && pwd -P)
mkdir -p "$build/src"
build=$(cd "$build" && pwd -P)
export PATH="${CARGO_HOME:-$HOME/.cargo}/bin:$PATH"
cp "$scripts/worker.rs" "$build/src/main.rs"
cp "$tree/Cargo.lock" "$tree/rust-toolchain.toml" "$build/"
python3 - "$build/Cargo.toml" "$tree" <<'PY'
import json
import sys
from pathlib import Path

manifest, tree = map(Path, sys.argv[1:])
crates = tree / "crates"
translator = json.dumps(str(crates / "metal2vulkan"))
runtime = json.dumps(str(crates / "metal2vulkan-runtime"))
manifest.write_text(f'''[package]
name = "nam-metallib-sweep"
version = "0.1.0"
edition = "2024"

[dependencies]
metal2vulkan = {{ path = {translator}, features = ["cli", "ash"] }}
metal2vulkan-runtime = {{ path = {runtime} }}
serde_json = "1"
''')
PY
cd "$build"
CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-"$build/target"} cargo build --release
