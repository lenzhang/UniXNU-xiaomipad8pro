#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host red-then-green check for source/bridge-inputs/patches/shader-cache-sweep-deferred-installed.patch.
#
# usage: test-cache-sweep-host.sh [LINEAGE_TREE [WORK_DIR]]
# Defaults: TREE or the build host's documented installed-lineage copy, and a temporary work directory.
#
# Applies the installed-lineage translator patch series up to $table_vector to a copy of LINEAGE_TREE
# (read-only; never written) inside WORK_DIR, runs the deferred-sweep / build-count / daily-stamp
# guard tests BEFORE the new patch (expects FAIL-BEFORE), then applies
# shader-cache-sweep-deferred-installed.patch at -F 0 and runs the full runtime shader_cache test
# suite (expects PASS-AFTER).
set -euo pipefail

scope=$(cd "$(dirname "$0")/../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
tree_input=${1:-${TREE:-}}
if [ -z "$tree_input" ]; then
    for candidate in "$user_home/scratch/gm-lane/final8d-src/artifacts/translator" \
                     /private/tmp/shadercache-final8d-artifacts/translator; do
        if [ -f "$candidate/crates/metal2vulkan-runtime/src/shader_cache/store.rs" ]; then
            tree_input=$candidate
            break
        fi
    done
fi
if [ -z "$tree_input" ]; then
    echo 'SKIP: installed-lineage translator tree not found (pass LINEAGE_TREE or set TREE)'
    exit 0
fi

if ! tree=$(cd "$tree_input" 2>/dev/null && pwd) || \
        [ ! -f "$tree/crates/metal2vulkan-runtime/src/shader_cache/store.rs" ]; then
    echo "FAIL: not an installed-lineage translator tree: $tree_input" >&2
    exit 2
fi
if [ -n "${2:-}" ]; then
    mkdir -p "$2"
    work=$(cd "$2" && pwd)
else
    work=$(mktemp -d "${TMPDIR:-/tmp}/nam-cache-sweep.XXXXXX")
    trap 'rm -rf "$work"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
fi

patches_dir=$scope/source/bridge-inputs/patches
base_patches=(
    "$patches_dir/render-icb-a830-bound-replay-installed.patch"
    "$patches_dir/kept-token-mutex-drop-installed.patch"
    "$patches_dir/reflection-rate-map-tests-installed.patch"
    "$patches_dir/reflection-rate-map-installed.patch"
    "$patches_dir/reflection-sizeless-rate-map-installed.patch"
    "$patches_dir/gl-frontend-abi-module-installed.patch"
    "$patches_dir/gl-frontend-abi-flat-installed.patch"
    "$patches_dir/gl-frontend-abi-tests-installed.patch"
    "$patches_dir/gl-frontend-abi-module-merged-lists-installed.patch"
    "$patches_dir/stitching-link-installed.patch"
    "$patches_dir/stitching-link-tests-installed.patch"
    "$patches_dir/stitching-link-diagnostics-installed.patch"
    "$patches_dir/stitching-signature-relax-installed.patch"
    "$patches_dir/stitching-signature-relax-tests-installed.patch"
    "$patches_dir/stitching-signature-relax-realpair-tests-installed.patch"
    "$patches_dir/air-generic-private-pointers-installed.patch"
    "$patches_dir/air-mps-linked-pipeline-installed.patch"
    "$patches_dir/piano-reclaim-keep-room-installed.patch"
    "$patches_dir/piano-native-bo-purgeability-installed.patch"
    "$patches_dir/air-buffer-table-vector-offsets-installed.patch"
)
sweep_patch=$patches_dir/shader-cache-sweep-deferred-installed.patch
[ -f "$sweep_patch" ] || { echo "FAIL: missing patch $sweep_patch" >&2; exit 2; }

export PATH="$user_home/.cargo/bin:${HOME:-$user_home}/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo}
export RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export LLVM_AS=${LLVM_AS:-/opt/homebrew/opt/llvm/bin/llvm-as}
export CARGO_NET_OFFLINE=true
export CARGO_INCREMENTAL=0
target_dir=${CARGO_TARGET_DIR:-$work/target}

apply_patch() {
    local dir=$1 patch=$2
    local targets=()
    while IFS= read -r target; do targets+=("$target"); done < <(sed -n 's|^--- a/||p' "$patch")
    [ "${#targets[@]}" -gt 0 ] || { echo "$patch: no source targets" >&2; exit 2; }
    local i target stale
    for i in "${!targets[@]}"; do
        target=${targets[$i]}
        stale=$work/stale-orig-$i
        [ -f "$dir/$target" ] || { echo "$patch: no $target in copy" >&2; exit 2; }
        rm -f "$stale"
        [ -f "$dir/$target.orig" ] && mv "$dir/$target.orig" "$stale"
    done
    LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$dir" < "$patch"
    for i in "${!targets[@]}"; do
        target=${targets[$i]}
        stale=$work/stale-orig-$i
        if [ -f "$stale" ]; then mv -f "$stale" "$dir/$target.orig"; else rm -f "$dir/$target.orig"; fi
    done
}

rm -rf "$work/translator"
cp -Rc "$tree" "$work/translator"
for patch in "${base_patches[@]}"; do
    apply_patch "$work/translator" "$patch"
done

# Append behavioral guard tests that compile against the unpatched shader_cache APIs so the
# BEFORE phase verifies all three regressions fail red without the new patch.
test_file=$work/translator/crates/metal2vulkan-runtime/src/tests/shader_cache.rs
cp "$test_file" "$work/shader_cache.rs.before-guard"
cat >> "$test_file" <<'EOF'

mod host_cache_sweep_guard {
    use super::*;
    use crate::shader_cache::worker::{run, Asked};
    use std::sync::Arc;

    #[test]
    fn guard_a_no_sweep_without_submission() {
        let scratch = Scratch::new();
        let old = SystemTime::now() - Duration::from_secs(35 * 24 * 60 * 60);
        let other = store(scratch.path(), [91u8; 32], 1 << 20);
        let wanted = name(&[91u8; 32], 1);
        put(&other, &wanted, 1, b"old-build");
        let entry = other.directory().entry_path(&wanted);
        let group = entry.parent().unwrap();
        let build_dir = group.parent().unwrap().to_path_buf();
        set_times(&entry, old);
        set_dir_times(group, old);
        set_dir_times(&build_dir, old);

        let asked = Arc::new(Asked::new());
        let own = store_with_queue(scratch.path(), BUILD, 1 << 20, Arc::clone(&asked));
        asked.stopping();
        run(&asked, &own);
        assert!(
            build_dir.is_dir(),
            "cache worker swept without any command-buffer submission"
        );
    }

    #[test]
    fn guard_b_prune_six_recent_other_builds_to_two() {
        let scratch = Scratch::new();
        let now = SystemTime::now();
        let mut dirs = Vec::new();
        for i in 0..6u8 {
            let when = now - Duration::from_secs(60 * u64::from(60 - 10 * i));
            let build = [70 + i; 32];
            let s = store(scratch.path(), build, 1 << 20);
            let wanted = name(&build, u32::from(i) + 1);
            put(&s, &wanted, u32::from(i) + 1, b"recent-build");
            let entry = s.directory().entry_path(&wanted);
            let group = entry.parent().unwrap();
            let build_dir = group.parent().unwrap().to_path_buf();
            set_times(&entry, when);
            set_dir_times(group, when);
            set_dir_times(&build_dir, when);
            dirs.push(build_dir);
        }
        let own = store(scratch.path(), BUILD, 1 << 20);
        own.sweep(&AtomicBool::new(false));
        let kept = dirs.iter().filter(|dir| dir.is_dir()).count();
        assert_eq!(
            kept, 2,
            "expected sweep to keep 2 newest other builds by count, kept {kept}"
        );
    }

    #[test]
    fn guard_c_daily_sweep_stamp_gates_second_sweep() {
        let scratch = Scratch::new();
        let own = store(scratch.path(), BUILD, 1 << 20);
        put(&own, &name(&BUILD, 1), 1, b"own");
        own.sweep(&AtomicBool::new(false));
        let stamp = scratch.path().join(LAYOUT).join(".sweep-stamp");
        assert!(stamp.is_file(), "sweep did not create <root>/v1/.sweep-stamp");

        let old = SystemTime::now() - Duration::from_secs(35 * 24 * 60 * 60);
        let mut extras = Vec::new();
        for i in 0..3u8 {
            let build = [80 + i; 32];
            let s = store(scratch.path(), build, 1 << 20);
            let wanted = name(&build, u32::from(i) + 1);
            put(&s, &wanted, u32::from(i) + 1, b"extra");
            let entry = s.directory().entry_path(&wanted);
            let group = entry.parent().unwrap();
            let build_dir = group.parent().unwrap().to_path_buf();
            set_times(&entry, old);
            set_dir_times(group, old);
            set_dir_times(&build_dir, old);
            extras.push(build_dir);
        }
        let second = store(scratch.path(), BUILD, 1 << 20);
        second.sweep(&AtomicBool::new(false));
        assert!(
            extras.iter().all(|dir| dir.is_dir()),
            "fresh .sweep-stamp did not block a second sweep"
        );
    }
}
EOF

before_log=$work/before.log
set +e
(cd "$work/translator" && CARGO_TARGET_DIR="$target_dir" \
    cargo test --offline -p metal2vulkan-runtime --lib tests::shader_cache::host_cache_sweep_guard) \
    > "$before_log" 2>&1
before_rc=$?
set -e
if [ "$before_rc" -eq 0 ]; then
    echo "FAIL: before-patch guard unexpectedly passed" >&2
    cat "$before_log" >&2
    exit 1
fi
for guard in guard_a_no_sweep_without_submission \
             guard_b_prune_six_recent_other_builds_to_two \
             guard_c_daily_sweep_stamp_gates_second_sweep; do
    if ! grep -q "test tests::shader_cache::host_cache_sweep_guard::$guard \.\.\. FAILED" "$before_log"; then
        echo "FAIL: expected $guard to fail before patch; see $before_log" >&2
        tail -40 "$before_log" >&2
        exit 1
    fi
done
before_summary=$(grep -E '^test result: FAILED\.' "$before_log" | tail -1)
echo "FAIL-BEFORE: $before_summary (all 3 guard tests failed without shader-cache-sweep-deferred-installed.patch)"

# Restore clean tests/shader_cache.rs, apply the new patch at -F 0, and run the full shader_cache suite.
mv -f "$work/shader_cache.rs.before-guard" "$test_file"
apply_patch "$work/translator" "$sweep_patch"

after_log=$work/after.log
if ! (cd "$work/translator" && CARGO_TARGET_DIR="$target_dir" \
    cargo test --offline -p metal2vulkan-runtime --lib shader_cache) > "$after_log" 2>&1; then
    echo "FAIL: shader_cache suite failed after applying $sweep_patch; see $after_log" >&2
    tail -50 "$after_log" >&2
    exit 1
fi
for unit in creation_lookups_and_writes_do_no_read_dir_and_first_submission_sweeps_once \
            sweep_keeps_own_two_newest_builds_content_dir_and_sibling_ir3 \
            sweep_stamp_gates_daily_scans_preserves_cap_eviction_and_handles_skew \
            unwritable_cache_directory_never_scans_or_removes_builds; do
    if ! grep -q "test tests::shader_cache::$unit \.\.\. ok" "$after_log"; then
        echo "FAIL: expected unit test $unit to pass; see $after_log" >&2
        exit 1
    fi
done
after_summary=$(grep -E '^test result: ok\.' "$after_log" | tail -1)
echo "PASS-AFTER: $after_summary (shader-cache-sweep-deferred-installed.patch applied at -F 0)"
echo "RESULT PASS"
