#!/bin/bash
# Fetch, build and stage the conformance suites for macOS arm64 (Mac oracle and tablet use the same binaries).
#
#   CONFORMANCE_WORK=/path/on/external/disk  recipes/suites.sh fetch|build|stage NAME
#   CONFORMANCE_WORK=...                      recipes/suites.sh manifest
#
# NAME: dawn | vkgl | moltenvk | piglit | metalmatrix
# Everything (sources, build trees, caches, staged binaries, result sets) lives under $CONFORMANCE_WORK;
# the repository holds only this recipe, pins.txt and the runner. Builds run under nice -n 19 with -j4.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CF=$(cd "$HERE/.." && pwd)
W=${CONFORMANCE_WORK:?set CONFORMANCE_WORK to the work folder on the external disk}
JOBS=${CONFORMANCE_JOBS:-4}
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
export SDKROOT=${SDKROOT:-$DEVELOPER_DIR/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk}
export TMPDIR=$W/tmp/ XDG_CACHE_HOME=$W/cache PIP_CACHE_DIR=$W/cache/pip CCACHE_DIR=$W/cache/ccache
export CLANG_MODULE_CACHE_PATH=$W/cache/clang-modules PYTHONPYCACHEPREFIX=$W/cache/pycache
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_TERMINAL_PROMPT=0
unset GITEA_TOKEN CLAUDE_CODE_MESSAGING_TOKEN || true
mkdir -p "$W"/{src,build,bin,tmp,cache,logs}

pin_of() { awk -v n="$1" '$1==n {print $2, $3}' "$HERE/pins.txt"; }

git_pin() { # dir name
  local d=$W/src/$1 url rev
  read -r url rev <<<"$(pin_of "$2")"
  [ -d "$d/.git" ] || git init -q "$d"
  (cd "$d" && git fetch -q --depth 1 "$url" "$rev" && git checkout -q FETCH_HEAD && echo "PIN $2 $(git log -1 --format='%H %cd')")
}

fetch() {
  case $1 in
    dawn) git_pin dawn dawn
          (cd "$W/src/dawn" && nice -n 19 python3 tools/fetch_dawn_dependencies.py --use-test-deps --shallow) ;;
    vkgl) git_pin vk-gl-cts vk-gl-cts
          (cd "$W/src/vk-gl-cts" && nice -n 19 python3 external/fetch_sources.py) ;;
    piglit) git_pin piglit piglit; git_pin waffle waffle ;;
    moltenvk)
      local url sum d=$W/src/moltenvk-1.4.2
      read -r url sum <<<"$(pin_of moltenvk)"
      mkdir -p "$d"
      [ -f "$d/MoltenVK-macos.tar" ] || curl -sSL -o "$d/MoltenVK-macos.tar" "$url"
      echo "$sum  $d/MoltenVK-macos.tar" | shasum -a 256 -c -
      (cd "$d" && tar xf MoltenVK-macos.tar) ;;
    metalmatrix) : ;;
    *) echo "unknown suite $1" >&2; exit 2 ;;
  esac
}

build() {
  case $1 in
    dawn)
      local B=$W/build/dawn-release
      nice -n 19 cmake -S "$W/src/dawn" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DDAWN_BUILD_TESTS=ON -DDAWN_BUILD_SAMPLES=OFF -DTINT_BUILD_TESTS=OFF -DTINT_BUILD_CMD_TOOLS=OFF \
        -DDAWN_BUILD_PROTOBUF=OFF -DDAWN_ENABLE_VULKAN=OFF -DDAWN_ENABLE_DESKTOP_GL=OFF -DDAWN_ENABLE_OPENGLES=OFF \
        -DDAWN_USE_GLFW=ON -DDAWN_ENABLE_METAL=ON -DDAWN_ENABLE_NULL=ON -DDAWN_FETCH_DEPENDENCIES=OFF
      nice -n 19 ninja -C "$B" -j"$JOBS" dawn_end2end_tests ;;
    vkgl)
      local B=$W/build/vkgl-osx P=$HERE/vkgl-apple-gl-state-reset.patch
      # Apple's GL fails glcts's between-case state reset; the patch makes the reset log and continue (same binary on
      # the Mac and the tablet, so the diff stays valid).
      if ! git -C "$W/src/vk-gl-cts" apply --reverse --check "$P" 2>/dev/null; then git -C "$W/src/vk-gl-cts" apply "$P"; fi
      nice -n 19 cmake -S "$W/src/vk-gl-cts" -B "$B" -G Ninja -DDEQP_TARGET=osx -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64
      nice -n 19 ninja -C "$B" -j"$JOBS" glcts deqp-vk ;;
    piglit)
      echo "piglit: see README (waffle CGL backend + piglit CMake, PIGLIT_USE_WAFFLE)"; exit 2 ;;
    moltenvk) : ;;
    metalmatrix)
      mkdir -p "$W/build/metalmatrix"
      nice -n 19 clang -arch arm64 -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations \
        -framework Foundation -framework Metal "$CF/metalmatrix/mtlmatrix.m" -o "$W/build/metalmatrix/mtlmatrix" ;;
    *) echo "unknown suite $1" >&2; exit 2 ;;
  esac
}

stage() { # copy into $W/bin/<bundle>, the folder the runner pushes to a tablet
  case $1 in
    dawn) mkdir -p "$W/bin/dawn-end2end"
          cp "$W/build/dawn-release/dawn_end2end_tests" "$W/bin/dawn-end2end/" ;;
    metalmatrix) mkdir -p "$W/bin/metalmatrix"
          cp "$W/build/metalmatrix/mtlmatrix" "$CF/metalmatrix/shaders.metal" "$W/bin/metalmatrix/" ;;
    vkgl)
      local B=$W/build/vkgl-osx S=$W/src/vk-gl-cts M=$W/src/moltenvk-1.4.2/MoltenVK/MoltenVK/dynamic/dylib/macOS
      local MP=$S/external/vulkancts/mustpass/main/vk-default g
      mkdir -p "$W/bin/vk-cts" "$W/bin/glcts"
      cp "$B/external/vulkancts/modules/vulkan/deqp-vk" "$M/libMoltenVK.dylib" "$W/bin/vk-cts/"
      rsync -a --delete "$B/external/vulkancts/modules/vulkan/vulkan/" "$W/bin/vk-cts/vulkan/"
      # first Vulkan selection: the groups closest to what the Metal driver translates (raster rules incl. points and
      # lines, textures and samplers, draws, clipping, depth, fragment ops, queries, memory, uniform/storage buffers,
      # image load/store and reinterpretation); about 140k of the 1.7M mustpass cases
      : > "$W/bin/vk-cts/cases-sel1.txt.new"
      for g in rasterization texture draw clipping depth fragment-operations query-pool memory ubo ssbo \
               image/load-store image/format-reinterpret image/texel-view-compatible; do
        grep -v '^#' "$MP/$g.txt" >> "$W/bin/vk-cts/cases-sel1.txt.new"
      done
      mv "$W/bin/vk-cts/cases-sel1.txt.new" "$W/bin/vk-cts/cases-sel1.txt"
      cp "$B/external/openglcts/modules/glcts" "$W/bin/glcts/"
      rsync -a --delete --exclude mustpass "$B/external/openglcts/modules/gl_cts/" "$W/bin/glcts/gl_cts/" ;;
    *) echo "unknown suite $1" >&2; exit 2 ;;
  esac
  echo "STAGED $1"
}

manifest() { # sha256 of every staged binary and every result file of the oracle sets
  local out=$W/MANIFEST.txt
  {
    echo "# conformance work folder manifest, $(date '+%Y-%m-%d %H:%M')"
    echo "# pins:"; grep -v '^#' "$HERE/pins.txt" | sed 's/^/#   /'
    (cd "$W" && find bin oracle runs -type f \( -path 'bin/*' -o -name results.jsonl -o -name run.json \
        -o -name report.json -o -name report.md \) 2>/dev/null | LC_ALL=C sort | while read -r f; do
          printf '%s  %10d  %s\n' "$(shasum -a 256 "$f" | cut -c1-64)" "$(stat -f %z "$f")" "$f"; done)
  } > "$out.new" && mv "$out.new" "$out"
  echo "MANIFEST $(grep -vc '^#' "$out") files -> $out"
}

cmd=${1:-}; shift || true
case $cmd in
  fetch|build|stage) for s in "$@"; do "$cmd" "$s"; done ;;
  manifest) manifest ;;
  *) sed -n '2,9p' "$0"; exit 2 ;;
esac
