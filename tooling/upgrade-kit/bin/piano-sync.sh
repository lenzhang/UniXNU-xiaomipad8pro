#!/usr/bin/env bash
# Reusable single-repo upgrade & patch-stack helper for UniXNU-piano.
# Compatible with macOS default Bash 3.2+ and Linux Bash.
set -euo pipefail

usage() {
  cat <<'EOF' >&2
Usage:
  piano-sync.sh init <repo_dir> <upstream_url_or_path>
  piano-sync.sh triage <repo_dir> <old_ref> <new_ref> [branch ...]
  piano-sync.sh rebase <repo_dir> <new_ref> <branch>
  piano-sync.sh export-patches <repo_dir> <base_ref> <branch> <out_dir>

Commands:
  init            Clone (or wire up) a long-lived repo with upstream remote and git rerere.
  triage          Read-only diff report: upstream commits, hot subsystems, git cherry, file overlaps.
  rebase          Create archive backup branch and run git rebase --empty=drop onto <new_ref>.
  export-patches  Export git format-patch series and MANIFEST.txt to <out_dir>.
EOF
  exit 2
}

die() {
  printf 'ERROR: %s\n' "$*" >&2
  exit 1
}

require_repo() {
  local repo="$1"
  [ -d "$repo" ] || die "Repository directory does not exist: $repo"
  git -C "$repo" rev-parse --git-dir >/dev/null 2>&1 || die "Not a git repository: $repo"
}

require_ref() {
  local repo="$1"
  local ref="$2"
  git -C "$repo" rev-parse --verify --quiet "${ref}^{commit}" >/dev/null || die "Unknown commit/ref: $ref"
}

configure_git_defaults() {
  local repo="$1"
  git -C "$repo" config rerere.enabled true
  git -C "$repo" config rerere.autoupdate true
  git -C "$repo" config merge.conflictStyle zdiff3
  git -C "$repo" config rebase.autoStash false
}

cmd_init() {
  [ "$#" -eq 2 ] || usage
  local repo="$1"
  local upstream="$2"

  if [ -d "$repo/.git" ]; then
    if git -C "$repo" remote get-url upstream >/dev/null 2>&1; then
      git -C "$repo" remote set-url upstream "$upstream"
    else
      git -C "$repo" remote add upstream "$upstream"
    fi
  elif [ -e "$repo" ] && [ -n "$(ls -A "$repo" 2>/dev/null || true)" ]; then
    die "Target directory exists and is not empty: $repo"
  else
    git clone --origin upstream "$upstream" "$repo"
  fi

  configure_git_defaults "$repo"
  printf 'Initialized long-lived repo at: %s\n' "$repo"
  printf '  upstream = %s\n' "$upstream"
  printf '  rerere.enabled=true, rerere.autoupdate=true, merge.conflictStyle=zdiff3, rebase.autoStash=false\n'
  cat <<EOF

Next steps:
  1. Fetch tags:       git -C "$repo" fetch upstream --tags
  2. Daily stack:      git -C "$repo" checkout -b stack/daily-min <base_tag>
  3. Perf stack:       git -C "$repo" checkout -b stack/perf-exp stack/daily-min
EOF
}

print_overlap() {
  local repo="$1"
  local old_ref="$2"
  local new_ref="$3"
  local branch="$4"
  local tmp_up tmp_br tmp_common
  tmp_up="$(mktemp)"
  tmp_br="$(mktemp)"
  tmp_common="$(mktemp)"

  git -C "$repo" diff --name-only "${old_ref}..${new_ref}" | sort -u >"$tmp_up"
  git -C "$repo" diff --name-only "${old_ref}..${branch}" | sort -u >"$tmp_br"
  comm -12 "$tmp_up" "$tmp_br" >"$tmp_common"

  if [ -s "$tmp_common" ]; then
    local count
    count="$(wc -l <"$tmp_common" | tr -d ' ')"
    printf '  Potential conflict files (%s):\n' "$count"
    sed 's/^/    /' "$tmp_common"
  else
    printf '  Potential conflict files: 0\n'
  fi
  rm -f "$tmp_up" "$tmp_br" "$tmp_common"
}

cmd_triage() {
  [ "$#" -ge 3 ] || usage
  local repo="$1"
  local old_ref="$2"
  local new_ref="$3"
  shift 3

  require_repo "$repo"
  require_ref "$repo" "$old_ref"
  require_ref "$repo" "$new_ref"

  local total
  total="$(git -C "$repo" rev-list --count "${old_ref}..${new_ref}")"
  printf '=== Upstream Triage: %s..%s (%s commits) ===\n' "$old_ref" "$new_ref" "$total"
  if [ "$total" -gt 0 ]; then
    git -C "$repo" log --oneline "${old_ref}..${new_ref}" | sed -n '1,40p'
    if [ "$total" -gt 40 ]; then
      printf '  ... (%s more commits omitted)\n' "$((total - 40))"
    fi
  fi

  printf '\n=== Hot Subsystems Changed in %s..%s ===\n' "$old_ref" "$new_ref"
  local p count
  for p in \
    package/PianoDpu \
    package/PianoA830 \
    package/NativeGopDisplay \
    package/PianoTouch \
    package/PianoBluetooth \
    package/PianoPower \
    configs/userland.toml \
    tooling; do
    count="$(git -C "$repo" diff --name-only "${old_ref}..${new_ref}" -- "$p" | wc -l | tr -d ' ')"
    if [ "$count" -gt 0 ]; then
      printf '  %-28s %s file(s)\n' "$p" "$count"
    fi
  done

  local branches=()
  if [ "$#" -gt 0 ]; then
    branches=("$@")
  else
    for candidate in stack/daily-min stack/perf-exp; do
      if git -C "$repo" show-ref --verify --quiet "refs/heads/${candidate}"; then
        branches+=("$candidate")
      fi
    done
  fi

  if [ "${#branches[@]}" -eq 0 ]; then
    printf '\n(No local branches specified and neither stack/daily-min nor stack/perf-exp exists.)\n'
    return 0
  fi

  local br
  for br in "${branches[@]}"; do
    printf '\n=== Branch Check: %s (vs %s) ===\n' "$br" "$new_ref"
    if ! git -C "$repo" rev-parse --verify --quiet "${br}^{commit}" >/dev/null; then
      printf '  [SKIP] Branch/ref not found: %s\n' "$br"
      continue
    fi
    printf '  git cherry -v (- = already in %s, + = still needed):\n' "$new_ref"
    local cherry_out
    cherry_out="$(git -C "$repo" cherry -v "$new_ref" "$br" || true)"
    if [ -n "$cherry_out" ]; then
      printf '%s\n' "$cherry_out" | sed 's/^/    /'
    else
      printf '    (no commits unique to %s)\n' "$br"
    fi
    print_overlap "$repo" "$old_ref" "$new_ref" "$br"
  done
}

cmd_rebase() {
  [ "$#" -eq 3 ] || usage
  local repo="$1"
  local new_ref="$2"
  local branch="$3"

  require_repo "$repo"
  require_ref "$repo" "$new_ref"
  git -C "$repo" show-ref --verify --quiet "refs/heads/${branch}" || die "Local branch not found: $branch"

  if [ -n "$(git -C "$repo" status --porcelain)" ]; then
    die "Working tree is not clean in $repo; commit or stash changes first."
  fi

  configure_git_defaults "$repo"

  local sanitized ts backup
  sanitized="$(printf '%s' "$branch" | tr '/' '-')"
  ts="$(date '+%Y%m%d-%H%M%S')"
  backup="archive/${sanitized}-${ts}"
  if git -C "$repo" show-ref --verify --quiet "refs/heads/${backup}"; then
    backup="${backup}-$$"
  fi

  git -C "$repo" branch "$backup" "$branch"
  printf 'Created backup branch: %s\n' "$backup"

  git -C "$repo" checkout "$branch"
  if git -C "$repo" rebase --empty=drop "$new_ref"; then
    printf 'Rebase complete: %s is now based on %s\n' "$branch" "$new_ref"
  else
    printf '\nCONFLICT during rebase of %s onto %s\n' "$branch" "$new_ref" >&2
    printf 'Conflicting files:\n' >&2
    git -C "$repo" diff --name-only --diff-filter=U | sed 's/^/  /' >&2 || true
    cat >&2 <<EOF

After resolving conflicts:
  git -C "$repo" add <resolved-files>
  git -C "$repo" rebase --continue

To abort safely (backup branch $backup is untouched):
  git -C "$repo" rebase --abort
EOF
    exit 1
  fi
}

cmd_export_patches() {
  [ "$#" -eq 4 ] || usage
  local repo="$1"
  local base_ref="$2"
  local branch="$3"
  local out_dir="$4"

  require_repo "$repo"
  require_ref "$repo" "$base_ref"
  require_ref "$repo" "$branch"

  mkdir -p "$out_dir"
  local manifest="$out_dir/MANIFEST.txt"

  git -C "$repo" format-patch --no-stat -o "$out_dir" "${base_ref}..${branch}" >/dev/null
  {
    printf '# Exported patch manifest\n'
    printf '# base_ref=%s (%s)\n' "$base_ref" "$(git -C "$repo" rev-parse --short "$base_ref")"
    printf '# branch=%s (%s)\n' "$branch" "$(git -C "$repo" rev-parse --short "$branch")"
    printf '# exported_at=%s\n\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
    git -C "$repo" log --reverse --format='%H %s' "${base_ref}..${branch}" | while IFS= read -r line; do
      local sha subject
      sha="${line%% *}"
      subject="${line#* }"
      printf '%s  %s\n' "$sha" "$subject"
      git -C "$repo" show --pretty=format: --name-only "$sha" | sed '/^$/d; s/^/    /'
    done
  } >"$manifest"

  printf 'Exported patches and MANIFEST.txt to: %s\n' "$out_dir"
}

[ "$#" -ge 1 ] || usage
cmd="$1"
shift
case "$cmd" in
  init) cmd_init "$@" ;;
  triage) cmd_triage "$@" ;;
  rebase) cmd_rebase "$@" ;;
  export-patches) cmd_export_patches "$@" ;;
  *) usage ;;
esac
