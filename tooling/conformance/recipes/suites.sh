#!/bin/bash
# Fetch, build and stage the conformance suites for macOS arm64 (Mac oracle and tablet use the same binaries).
#
#   CONFORMANCE_WORK=/path/on/external/disk  recipes/suites.sh fetch|build|stage NAME
#   CONFORMANCE_WORK=...                      recipes/suites.sh manifest
#
# NAME: dawn | vkgl | moltenvk | piglit | angle | metalmatrix | direct-metal
# Everything (sources, build trees, caches, staged binaries, result sets) lives under $CONFORMANCE_WORK;
# the repository holds only this recipe, pins.txt and the runner. Builds run under nice -n 19 with -j4.
set -euo pipefail
unset "${!GIT_@}"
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
    angle)  # no CMake: depot_tools + gclient (public, no account); HOME and caches on the work disk
      local url rev
      read -r url rev <<<"$(pin_of depot_tools)"
      [ -d "$W/src/depot_tools/.git" ] || git clone -q --depth 1 "$url" "$W/src/depot_tools"
      read -r url rev <<<"$(pin_of angle)"
      [ -d "$W/src/angle/.git" ] || git clone -q "$url" "$W/src/angle"
      git -C "$W/src/angle" checkout -q "$rev"
      (cd "$W/src/angle" && angle_env && python3 scripts/bootstrap.py && nice -n 19 gclient sync -j2 --no-history --shallow) ;;
    metalmatrix|direct-metal) : ;;
    *) echo "unknown suite $1" >&2; exit 2 ;;
  esac
}

angle_env() {
  export HOME=$W/home VPYTHON_VIRTUALENV_ROOT=$W/home/.vpython-root CIPD_CACHE_DIR=$W/cache/cipd DEPOT_TOOLS_METRICS=0 \
         DEPOT_TOOLS_UPDATE=0 PATH=$W/src/depot_tools:$PATH
  mkdir -p "$HOME"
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
    angle)
      (cd "$W/src/angle" && angle_env && mkdir -p out/Release && cp "$HERE/angle-args.gn" out/Release/args.gn &&
       nice -n 19 buildtools/mac/gn gen out/Release &&
       nice -n 19 third_party/ninja/ninja -C out/Release -j"$JOBS" angle_deqp_gles2_tests angle_deqp_gles3_tests angle_end2end_tests) ;;
    piglit)  # Apple GL through GLUT (piglit's default on macOS); mako + numpy in a venv on the work disk. No Homebrew libpng
             # and an rpath relative to the executable: the tablet has neither Homebrew nor this build folder.
      [ -x "$W/venv/bin/python3" ] || { python3 -m venv "$W/venv" && "$W/venv/bin/pip" install -q mako numpy; }
      nice -n 19 cmake -G Ninja -S "$W/src/piglit" -B "$W/build/piglit-tablet" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 -DPYTHON_EXECUTABLE="$W/venv/bin/python3" -DPIGLIT_BUILD_CL_TESTS=OFF \
        -DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON -DCMAKE_BUILD_RPATH=@executable_path/../lib -DCMAKE_SKIP_BUILD_RPATH=OFF
      nice -n 19 ninja -C "$W/build/piglit-tablet" -j"$JOBS" ;;
    moltenvk) : ;;
    direct-metal)
      nice -n 19 make -C "$CF/direct-metal" BUILD="$W/build/direct-metal" check workflow "$W/build/direct-metal/piano-metal" ;;
    metalmatrix)
      mkdir -p "$W/build/metalmatrix"
      nice -n 19 clang -arch arm64 -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations \
        -Wno-four-char-constants -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore "$CF/metalmatrix/mtlmatrix.m" \
        -o "$W/build/metalmatrix/mtlmatrix" ;;
    *) echo "unknown suite $1" >&2; exit 2 ;;
  esac
}

stage() { # copy into $W/bin/<bundle>, the folder the runner pushes to a tablet
  case $1 in
    dawn) mkdir -p "$W/bin/dawn-end2end"
          cp "$W/build/dawn-release/dawn_end2end_tests" "$W/bin/dawn-end2end/" ;;
    direct-metal) mkdir -p "$W/bin/direct-metal"
          cp "$W/build/direct-metal/piano-metal" "$CF/direct-metal/"{LICENSE,NOTICE,UPSTREAM} "$W/bin/direct-metal/" ;;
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
    piglit)  # binaries + libs + one exec wrapper + the quick_gl commands as NAME<TAB>ARGS (paths relative to the bundle)
      local B=$W/build/piglit-tablet P=$W/bin/piglit
      mkdir -p "$P"
      rsync -a --delete "$B/bin/" "$P/bin/"; rsync -a --delete "$B/lib/" "$P/lib/"
      printf '#!/bin/sh\n# one piglit test: the command line of the case\nexec "$@"\n' > "$P/run1"; chmod +x "$P/run1"
      (cd "$B" && PIGLIT_BUILD_DIR=$B PIGLIT_SOURCE_DIR=$W/src/piglit "$W/venv/bin/python3" "$W/src/piglit/piglit" print-cmd \
         --format '{name} ::: {command}' quick_gl) | python3 -c '
import os, shutil, sys
B, P, S = sys.argv[1], sys.argv[2], sys.argv[3]
out = []
for ln in sys.stdin:
    name, _, cmd = ln.rstrip("\n").partition(" ::: ")
    args = cmd.split()
    if not args or "\t" in name:
        continue
    args[0] = "bin/" + os.path.basename(args[0])
    if not os.path.exists(os.path.join(P, args[0])):   # GLX/WGL/X11-only tests are not built on macOS
        continue
    for i, a in enumerate(args[1:], 1):
        if a.startswith(B + "/"):   # data files named in the build tree (found there or in the source): copied
            rel = a[len(B) + 1:]
            src = a if os.path.exists(a) else os.path.join(S, rel)
            if os.path.exists(src):
                os.makedirs(os.path.dirname(os.path.join(P, rel)), exist_ok=True)
                shutil.copy2(src, os.path.join(P, rel))
            args[i] = rel
    out.append(name + "\t" + " ".join(args))
open(os.path.join(P, "cases-quick_gl.tsv"), "w").write("\n".join(out) + "\n")
print(f"piglit: {len(out)} cases")' "$B" "$P" "$W/src/piglit" ;;
    angle)  # the files of the three tests' runtime_deps (paths relative to out/Release), python helpers left out
      python3 - "$W/src/angle/out/Release" "$W/bin/angle" <<'PY'
import os, shutil, sys
from pathlib import Path
out, dst = Path(sys.argv[1]), Path(sys.argv[2])
n = 0
for t in ('angle_deqp_gles2_tests', 'angle_deqp_gles3_tests', 'angle_end2end_tests'):
    for rel in (out / f'{t}.runtime_deps').read_text().split():
        if rel.endswith(('.py', '/')) or 'vpython' in rel or '/testing/' in rel or rel.startswith('../../build/'):
            continue
        src = (out / rel).resolve()
        tgt = dst / os.path.normpath(Path('out/Release') / rel)
        if src.is_file() and not tgt.exists():
            tgt.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, tgt)
            n += 1
print(f'angle: {n} files staged')
PY
      ;;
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
