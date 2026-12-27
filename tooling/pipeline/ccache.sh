# SPDX-License-Identifier: GPL-2.0-or-later
# Source from a shell builder. Sets piano_ccache to ccache when ccache is on PATH and PIANO_NO_CCACHE is unset, and
# exports the bounded cache defaults; works on macOS and Linux. The rule lives in tooling/pipeline/ccache.py.
_ccache_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
piano_ccache=$(python3 -B "$_ccache_dir/ccache.py" path 2>/dev/null || true)
if [ -n "$piano_ccache" ]; then
  if [ "$(uname -s)" = Darwin ]; then
    : "${CCACHE_DIR:=$HOME/Library/Caches/piano-ccache}"
  else
    : "${CCACHE_DIR:=${XDG_CACHE_HOME:-$HOME/.cache}/ccache}"
  fi
  : "${CCACHE_MAXSIZE:=20G}"
  export CCACHE_DIR CCACHE_MAXSIZE
fi
unset _ccache_dir
