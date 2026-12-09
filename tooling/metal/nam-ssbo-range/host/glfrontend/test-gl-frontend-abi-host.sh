#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host guard of the four gl-frontend-abi-*-installed.patch files over the installed translator lineage.
#
#   test-gl-frontend-abi-host.sh [LINEAGE_TREE]
#
# Apple's OpenGL front end (macOS 27.3) writes AIR the lineage's ABI decoder refused, so every WebRender program of
# Firefox and every CGL client's linked program fell back to the CVM software path: a linked program's
# `air.language_version` "OpenGL Program", merged module version/language lists, a merged `air.compile_options` list
# that repeats options and states fast math disabled then enabled, and `air.flat` followed by a sampling key on a
# fragment input. Known-positive: the tests patch alone (old decoder) FAILS its new checks; with the three code
# patches the abi suite PASSES. Captures stay outside the repo and are read only when present.
set -euo pipefail
scope=$(cd "$(dirname "$0")/../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
tree_input=${1:-${TREE:-}}
if [ -z "$tree_input" ]; then
    for candidate in "$user_home/scratch/gm-lane/final8d-src/artifacts/translator" \
                     /private/tmp/shadercache-final8d-artifacts/translator; do
        [ -f "$candidate/crates/metal2vulkan-air/src/abi/mod.rs" ] && { tree_input=$candidate; break; }
    done
fi
[ -n "$tree_input" ] || { echo 'SKIP: installed-lineage translator tree not found (pass LINEAGE_TREE or set TREE)'; exit 0; }
tree=$(cd "$tree_input" && pwd)
P=$scope/source/bridge-inputs/patches
work=$(mktemp -d /tmp/gl-frontend-abi.XXXXXX); trap 'rm -rf "$work"' EXIT
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo} RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export PATH="$user_home/.cargo/bin:$PATH" CARGO_NET_OFFLINE=true
apply() { LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$1" < "$2"; }
run() {
    (cd "$1" && CARGO_TARGET_DIR="$2" cargo test --offline -q -p metal2vulkan-air --lib abi::tests 2>&1) \
        | grep -E '^test result|FAILED|panicked' || true
}
cp -Rc "$tree" "$work/before"
for p in module flat tests module-merged-lists; do apply "$work/before" "$P/gl-frontend-abi-$p-installed.patch"; done
# Keep the new tests but restore both old decoders.
for file in module.rs args.rs; do
    cp "$tree/crates/metal2vulkan-air/src/abi/$file" "$work/before/crates/metal2vulkan-air/src/abi/$file"
done
before=$(run "$work/before" "$work/target-before")
grep -q 'test result: FAILED' <<<"$before" \
    || { echo "FAIL: the tests patches alone did not fail on the old decoder"; echo "$before"; exit 1; }
echo "KNOWN-POSITIVE old decoder + new tests: $(grep 'test result' <<<"$before")"
rm -rf "$work/before"
cp -Rc "$tree" "$work/after"
for p in module flat tests module-merged-lists; do apply "$work/after" "$P/gl-frontend-abi-$p-installed.patch"; done
after=$(run "$work/after" "$work/target-after")
grep -q 'test result: ok' <<<"$after" || { echo "FAIL: abi suite with the patches"; echo "$after"; exit 1; }
echo "PASS abi suite with the gl-frontend patches: $(grep 'test result' <<<"$after")"

pad1=$user_home/scratch/sol-runs/work/w49-r5u9z-se/run/pad1/home/runs/glc-pad1-1209-2025/glc/glcap
pad2=$user_home/scratch/ff-r5u9x/glcap-run/run-pad2-1611
fixture_req=$pad1/10780.req
fixture_rep=$pad1/10780.rep
if [ ! -d "$pad1" ] && [ ! -d "$pad2" ]; then
    echo "SKIP capture fixture and replays: capture directories not present"
    echo "RESULT PASS"
    exit 0
fi

# A scratch airchk-style driver uses the patched crate's public test API. .rep carries u32 airSize/infoSize followed
# by AIR at 0x08; .air is already the bitcode. No capture is copied into the repository.
mkdir -p "$work/airchk/src"
cat > "$work/airchk/Cargo.toml" <<EOF
[package]
name = "airchk"
version = "0.1.0"
edition = "2021"
[dependencies]
metal2vulkan-air = { path = "$work/after/crates/metal2vulkan-air" }
[workspace]
EOF
cat > "$work/airchk/src/main.rs" <<'RS'
use metal2vulkan_air::abi::{AirAbi, Version};
use metal2vulkan_air::budget::{Budget, Meter};
use std::path::{Path, PathBuf};

fn read_air(path: &Path) -> Result<Vec<u8>, String> {
    let bytes = std::fs::read(path).map_err(|e| format!("{path:?}: {e}"))?;
    if path.extension().and_then(|s| s.to_str()) != Some("rep") {
        return Ok(bytes);
    }
    if bytes.len() < 8 {
        return Err(format!("{path:?}: short NBGLReply header"));
    }
    let size = u32::from_le_bytes(bytes[0..4].try_into().map_err(|_| "short size")?) as usize;
    let end = 8usize.checked_add(size).ok_or("AIR size overflow")?;
    if end > bytes.len() {
        return Err(format!("{path:?}: truncated AIR"));
    }
    Ok(bytes[8..end].to_vec())
}

fn check_fixture(abi: &AirAbi) -> Result<(), String> {
    let want = Some(Version { major: 2, minor: 3, patch: 0 });
    if abi.air_version != want || abi.language.is_some()
        || abi.compile.fast_math != Some(false)
        || abi.compile.framebuffer_fetch != Some(false)
    {
        return Err(format!("wrong 10780 ABI: {abi:?}"));
    }
    Ok(())
}

fn decode(path: &Path, fixture: bool) -> Result<(), String> {
    let bytes = read_air(path)?;
    let mut meter = Meter::new(&Budget::default());
    let decoded = metal2vulkan_air::decode(&bytes, &mut meter).map_err(|e| format!("{e:?}"))?;
    if fixture {
        check_fixture(&decoded.abi)?;
        println!("{}: decode OK; air_version=2.3.0; language=None; fast_math=Some(false); framebuffer_fetch=Some(false)", path.display());
    } else {
        println!("{}: decode OK", path.display());
    }
    Ok(())
}

fn main() {
    let fixture = std::env::args().nth(1).as_deref() == Some("--fixture");
    let skip = if fixture { 2 } else { 1 };
    let paths: Vec<PathBuf> = std::env::args_os().skip(skip).map(PathBuf::from).collect();
    let mut failed = 0;
    for path in paths {
        if let Err(e) = decode(&path, fixture) {
            eprintln!("{}: {e}", path.display());
            failed += 1;
        }
    }
    if failed != 0 {
        std::process::exit(1);
    }
}
RS
CARGO_TARGET_DIR=$work/target-fixture cargo build --offline -q --manifest-path "$work/airchk/Cargo.toml"
checker=$work/target-fixture/debug/airchk
if [ -f "$fixture_req" ] && [ -f "$fixture_rep" ]; then
    "$checker" --fixture "$fixture_rep"
else
    echo "SKIP 10780 fixture: $fixture_req or $fixture_rep not present"
fi

replay() {
    label=$1
    want=$2
    shift 2
    files=("$@")
    [ "${#files[@]}" -eq "$want" ] || { echo "FAIL $label: ${#files[@]} files, want $want"; exit 1; }
    if ! output=$("$checker" "${files[@]}" 2>&1); then
        echo "$output"
        echo "FAIL $label replay"
        exit 1
    fi
    ok=$(grep -c ': decode OK' <<<"$output")
    [ "$ok" -eq "$want" ] || { echo "$output"; echo "FAIL $label: $ok/$want decoded"; exit 1; }
    echo "PASS $label replay: $ok/$want decode OK"
}
if [ -d "$pad1" ]; then
    replay pad1 32 "$pad1"/*.rep
else
    echo "SKIP pad1 replay: $pad1 not present"
fi
if [ -d "$pad2" ]; then
    replay pad2 89 "$pad2"/cap-ff-an/*.pad.air "$pad2"/cap-probe-an/*.pad.air
else
    echo "SKIP pad2 replay: $pad2 not present"
fi
echo "RESULT PASS"
