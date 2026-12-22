#!/bin/bash
# SPDX-License-Identifier: MIT
# Core Animation's own renderer on the Direct device, on this Mac: CADesktopHost.mm draws a desktop-shaped layer tree (wallpaper,
# menu bar text, windows with shadows, rounded corners and title bars, a dock with a backdrop blur) with CARenderer into an IOSurface
# texture of BUNDLE's Direct device, over the fake PianoA830 of DirectBundleInterposer.cpp + DirectRenderMock.cpp (the setup of
# test-bundle-host.sh). This is the path the render server takes on the tablet: QuartzCore's universal default.metallib, its
# specialized shaders, its command-buffer SPI, its pipelines, passes and IOSurface textures. The mock runs no shaders, so this checks
# that every Metal call Core Animation makes is answered (no abort, no unrecognized selector, no "unsupported", no command-buffer or
# pipeline error, draws reach the engine), not the pixels.
#
# usage: test-ca-desktop-host.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [VARIANT ...]
#   VARIANT: glass-text (glyph SDF glass; CA_GLASS_TEXT_EFFECT=all|fill|displacement|highlight|shadow|inner-shadow),
#   base (default set: base surf static noblur shapes shadow blur partial selectors), surf (IOSurface-backed windows), static (an unchanged frame: renders,
#   draws nothing), noblur, shapes (the rounded primitives pad1 renders as polygons: a circle, a pill, a cornerCurve-continuous
#   clipped image and bordered keyboard keys), shadow (shadow panels with and without a shadowPath, the two shadow paths CA takes),
#   blur (the vibrancy material path: a CABackdropLayer with gaussianBlur and vibrancy keys under a sidebar, plus a
#   backgroundFilters panel), partial (frame 1 renders whole, then a changed text sublayer re-renders its region alone through
#   CARenderer's update rect — the partial-redraw path), swap-sync (WindowServer's MetalContext::Flush -> IOMFB::swap_submit
#   contract: every CARenderer and flush render pass must already be submitted to PianoA830 when the swap is programmed),
#   selectors (every row of ws-stack-selectors.txt, the Metal selectors
#   SkyLight's compositor and the rest of
#   the WindowServer stack send, is a method of the Direct object itself: WindowServer's CompositorMetal is not CARenderer, and a
#   selector the host scene never sends still ends WindowServer on the tablet).
# Prints one line per variant and a final "CA-DESKTOP PASS" or "CA-DESKTOP FAIL <variant>: <first reason>"; exit 0 only on PASS.
# CA_DESKTOP_FRAMES (default 6) frames after 2 warm-up frames.
set -uo pipefail
export PATH="$PATH:/opt/homebrew/bin"
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
if [ "$#" -eq 0 ]; then
    user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
    has_ca_build() {
        local cand=$1
        [ -f "$cand/src/piano-direct-a830/libpiano_a830_direct.dylib" ] &&
        [ -f "$cand/src/piano-direct-a830/gpu_bvh.metallib" ] &&
        [ -d "$(dirname "$cand")/mesa/include" ] &&
        [ -d "$cand/src/freedreno/registers/adreno" ]
    }
    build=${DIRECT_A830_BUILD:-}
    if [ -n "$build" ]; then
        if ! has_ca_build "$build"; then
            echo "CA-DESKTOP FAIL input: DIRECT_A830_BUILD lacks direct library/headers: $build" >&2
            exit 1
        fi
    else
        common_dir=$(git -C "$root" rev-parse --git-common-dir 2>/dev/null || true)
        common_root=
        if [ -n "$common_dir" ]; then
            case "$common_dir" in
                /*) common_root=$(cd "$common_dir/.." 2>/dev/null && pwd || true) ;;
                *) common_root=$(cd "$root/$common_dir/.." 2>/dev/null && pwd || true) ;;
            esac
        fi
        for cand in "$root/out/direct-a830/arm64e" "$root/out/direct-a830/arm64" \
                    ${common_root:+"$common_root/out/direct-a830/arm64e" "$common_root/out/direct-a830/arm64"} \
                    "$user_home/scratch/wt-land-check/out/direct-a830/arm64e" \
                    "$user_home/scratch/wt-land-check/out/direct-a830/arm64" \
                    "$user_home/scratch/wt-nam-s37/out/direct-a830/arm64e" \
                    "$user_home/scratch/wt-nam-s37/out/direct-a830/arm64"; do
            if has_ca_build "$cand"; then
                build=$cand
                break
            fi
        done
        if [ -z "$build" ]; then
            echo "SKIP: direct-a830 build not found (pass BUNDLE DIRECT-A830-BUILD OUTPUT-DIR or set DIRECT_A830_BUILD)"
            exit 0
        fi
    fi
    build=$(cd "$build" && pwd) || exit 1
    out=$(mktemp -d "${TMPDIR:-/tmp}/ca-desktop-host.XXXXXX") || exit 1
    trap 'rm -rf "$out"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    build_lib="$build/src/piano-direct-a830/libpiano_a830_direct.dylib"
    build_arch=$(xcrun lipo -archs "$build_lib") || exit 1
    if [ -n "${DIRECT_BUNDLE:-}" ]; then
        bundle=$(cd "$DIRECT_BUNDLE" && pwd) || exit 1
    elif [ -f "$root/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle/Contents/MacOS/libpiano_a830_direct.dylib" ] &&
         [ "$(xcrun lipo -archs "$root/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle/Contents/MacOS/libpiano_a830_direct.dylib")" = "$build_arch" ]; then
        bundle=$(cd "$root/out/metal-unified/pure-direct/NativeAdrenoMetal.bundle" && pwd) || exit 1
    else
        inputs="$root/tooling/metal/nam-ssbo-range/source/build/c179-frontend-inputs"
        stage="$out/pure-direct"
        mkdir -p "$stage/work" || exit 1
        ln -s "$inputs/AdrenoMetal" "$stage/work/frontend" || exit 1
        ln -s "$inputs/piano" "$stage/work/piano" || exit 1
        echo installed-direct >"$stage/release"
        PIANO_BUNDLE_ARCH="$build_arch" bash "$here/../relink-plugin.sh" --no-vulkan-icd "$stage" "$build_lib" || {
            echo "CA-DESKTOP FAIL build: pure-direct bundle relink"
            exit 1
        }
        bundle="$stage/NativeAdrenoMetal.bundle"
    fi
elif [ "$#" -lt 3 ]; then
    echo "usage: $0 BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [VARIANT ...]" >&2
    exit 2
else
    bundle=$(cd "$1" && pwd) || exit 1
    build=$(cd "$2" && pwd) || exit 1
    mkdir -p "$3" || exit 1
    out=$(cd "$3" && pwd) || exit 1
    shift 3
fi
[ "$#" -gt 0 ] || set -- base surf static noblur shapes shadow blur partial swap-partial selectors
# The output checks (CADesktopOutputModel.hpp) need no chain change: the two backdrop paths and the glass and window-move scenes run after every list.
set -- "$@" compute-blur glass ghost
direct="$root/tooling/metal/direct-a830"
source="$(dirname "$build")/mesa"
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$direct" -I "$root/package/PianoA830/adreno830" -I "$root/package/PianoA830/kits/AdrenoPM4"
    -I "$root/package/NativeGopDisplay"
    -I "$source/include" -I "$source/src" -I "$source/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend")
sanitizer_flags=()
if [ "${PIANO_BUNDLE_SANITIZE:-none}" != none ]; then
    sanitizer_flags=(-fsanitize="$PIANO_BUNDLE_SANITIZE" -fno-omit-frame-pointer)
    flags+=("${sanitizer_flags[@]}")
    export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1}
    export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
fi
mkdir -p "$out/home/Library/Preferences" "$out/tmp"
# The interposer includes <Metal/Metal.h> since 28cf69817 (GL renderer SPI): build it as Objective-C++ like test-bundle-host.sh does.
xcrun clang++ "${flags[@]}" -dynamiclib -Wl,-headerpad_max_install_names -x objective-c++ -Wno-deprecated-declarations \
    "$here/DirectBundleInterposer.cpp" -x c++ "$direct/render/DirectRenderMock.cpp" -x none \
    "$library" -framework IOKit -framework CoreFoundation -framework Foundation -framework Metal -framework IOSurface \
    -o "$out/phase3-iokit.dylib" || { echo "CA-DESKTOP FAIL build: interposer"; exit 1; }
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/phase3-iokit.dylib"
codesign --force --sign - --timestamp=none "$out/phase3-iokit.dylib" 2>/dev/null
xcrun clang++ -target "$arch-apple-macos14.0" -O2 -std=c++17 -fobjc-arc ${sanitizer_flags[@]+"${sanitizer_flags[@]}"} \
    "$here/CADesktopHost.mm" -framework Foundation -framework Metal \
    -framework QuartzCore -framework CoreGraphics -framework IOSurface -framework CoreText -framework ImageIO -o "$out/ca-desktop-host" ||
    { echo "CA-DESKTOP FAIL build: CADesktopHost"; exit 1; }
codesign --force --sign - --timestamp=none "$out/ca-desktop-host" 2>/dev/null
frames=${CA_DESKTOP_FRAMES:-6}
first_fail=
for variant; do
    case $variant in
        base) env_variant=() ;;
        surf) env_variant=(WSDRAG_SURFACES=1) ;;
        static) env_variant=(WSDRAG_STATIC=1) ;;
        noblur) env_variant=(WSDRAG_NOBLUR=1) ;;
        shapes) env_variant=(WSDRAG_SHAPES=1) ;;
        shadow) env_variant=(WSDRAG_SHADOW=1) ;;
        blur) env_variant=(WSDRAG_BLUR=1) ;;
        partial) env_variant=(WSDRAG_PARTIAL=1) ;;
        shape-mask) env_variant=(WSDRAG_SHAPE_MASK=1 PIANO_DIRECT_TRACE=1) ;;
        fbf-waitset) env_variant=(WSDRAG_FBF_WAITSET=1) ;;
        glass-text) env_variant=(WSDRAG_GLASS_TEXT="${CA_GLASS_TEXT_EFFECT:-all}" PIANO_DIRECT_TRACE=1) ;;
        swap-partial) env_variant=(WSDRAG_SWAP_PARTIAL=1) ;;
        wallpaper) env_variant=(WSDRAG_WALLPAPER="${CA_DESKTOP_WALLPAPER:-/System/Library/Wallpapers/.default/DefaultAerial.jpg}") ;;
        selectors) env_variant=(WSDRAG_SELREQUIRE="$here/ws-stack-selectors.txt") ;;
        iosprobe) env_variant=(WSDRAG_IOSPROBE=1) ;;
        swap-sync) env_variant=(WSDRAG_SWAP_SYNC=1) ;;
        # The same desktop with the Step 3.6.76 device answer (a4a954167: Apple1 through Apple7): Core Animation's compute backdrop blur.
        compute-blur) env_variant=(WSDRAG_FAMILIES=3001,2002,1001,1002,1003,1004,1005,1006,1007,5001 WSDRAG_EXPECT_PATH=compute) ;;
        # One glass panel over the wallpaper; one moving window over the wallpaper (the region it leaves behind).
        glass) env_variant=(WSDRAG_GLASS=1 WSDRAG_EXPECT_PATH=fragment) ;;
        ghost) env_variant=(WSDRAG_GHOST=1 WSDRAG_EXPECT_PATH=fragment) ;;
        *) echo "unknown variant $variant" >&2; exit 2 ;;
    esac
    log="$out/$variant.log"
    scene_size=${CA_DESKTOP_SIZE:-640 400}
    if [ "$variant" = glass-text ]; then scene_size=${CA_DESKTOP_SIZE:-960 540}; fi
    rm -rf "$out/tmp" && mkdir -p "$out/tmp"
    env -u PIANO_METAL_DIRECT -u NMB_DEVICE_BASE_NSOBJECT -u PIANO_METAL_DIRECT_RENDER -u PIANO_METAL_DIRECT_COMPUTE \
        DYLD_INSERT_LIBRARIES="$out/phase3-iokit.dylib" PIANO_PHASE3_HOST_TMP="$out/tmp/" CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" \
        NATIVE_METAL_NO_SHADER_CACHE=1 PIANO_METAL_DIRECT_STATS=1 PIANO_DIRECT_RENDER_MODE=auto TU_DARWIN_VIRTGPU=0 PIANO_METAL_DIRECT_RT=0 \
        PIANO_DIRECT_HEAP_POISON_ON_FREE="${PIANO_DIRECT_HEAP_POISON_ON_FREE:-1}" \
        WSDRAG_DEVICE_BUNDLE="$bundle" WSDRAG_CENSUS=1 WSDRAG_CENSUS_STREAM=1 ${env_variant[@]+"${env_variant[@]}"} \
        timeout "${CA_DESKTOP_TIMEOUT_S:-600}" "$out/ca-desktop-host" "$frames" 2 $scene_size > "$log" 2>&1
    rc=$?
    reason=
    unsupported=$(grep -Ec 'native-metal direct: unsupported |census-first unanswered' "$log")
    formats=$(sed -En 's/.*unsupported pixel format ([0-9]+) .*/\1/p' "$log" |
        sort -n | uniq -c | awk '{printf " %s=%s", $2, $1}')
    shipping_formats=$(awk '
        NR == FNR { if ($1 ~ /^[0-9]+$/) shipping[$1] = 1; next }
        { for (i = 1; i <= NF; i++) { split($i, format, "="); if (format[1] in shipping) printf " %s", $i } }
        ' "$here/ws-stack-formats.txt" - <<< "$formats")
    iosurface_formats=$(sed -n 's/^iosurface-formats-refused://p' "$log" | tail -1)
    # If the host aborted before its exit census, use the available first/milestone evidence.
    shipping_iosurface=$(awk '
        NR == FNR {
            if ($1 == "[iosurface]") { iosurface = 1; next }
            if (iosurface && length($1) == 4 && $1 !~ /^#/) shipping[$1] = 1
            next
        }
        /^iosurface-formats-refused:/ {
            for (i = 2; i <= NF; i++) {
                split($i, format, "=")
                if (format[1] in shipping || format[1] == "overflow") exact[format[1]] = format[2]
            }
        }
        /^direct-failure (first|milestone) reason=creation_texture_refused .* op=newTextureIOSurface / {
            for (i = 1; i <= NF; i++)
                if ($i ~ /^fourcc=/ && substr($i, 8) in shipping) seen[substr($i, 8)] = 1
        }
        END {
            for (code in exact) printf " %s=%s", code, exact[code]
            for (code in seen) if (!(code in exact)) printf " %s>=1", code
        }
        ' "$here/ws-stack-formats.txt" "$log")
    cberr=$(sed -n 's/.*command_buffer_errors=\([0-9]*\).*/\1/p' "$log" | tail -1)
    plerr=$(sed -n 's/.*pipeline_errors=\([0-9]*\).*/\1/p' "$log" | tail -1)
    draws=$(sed -n 's/^host_stats .* draws=\([0-9]*\).*/\1/p' "$log" | tail -1)
    caerr=$(sed -n 's/^census \([0-9]*\) ca-command-buffer-error.*/\1/p' "$log" | awk '{s+=$1} END {print s+0}')
    poison_pixels=$(sed -n 's/^poison_check=1 poison_pixels=\([0-9]*\).*/\1/p' "$log" | tail -1)
    swap_sync_unsubmitted=$(sed -n 's/^swap_sync=1 unsubmitted_frames=\([0-9]*\).*/\1/p' "$log" | tail -1)
    swap_sync_wait=$(sed -n 's/^swap_sync_wait //p' "$log" | tail -1)
    status=$(sed -n 's/^frames=.* status=\([A-Z]*\).*/\1/p' "$log" | tail -1)
    if [ "$variant" = selectors ]; then
        missing=$(sed -n 's/^selectors rows=.* missing=\([0-9]*\).*/\1/p' "$log")
        [ "$rc" = 0 ] && [ "${missing:-x}" = 0 ] || reason="${missing:-?} WindowServer-stack selectors missing: $(grep -m1 -E '^selector-missing|FAIL|Terminating' "$log" | cut -c1-200)"
        if [ -n "$shipping_formats" ]; then reason="unsupported WindowServer-stack formats:$shipping_formats"; fi
        if [ -n "$shipping_iosurface" ]; then reason="refused WindowServer-stack IOSurfaces:$shipping_iosurface"; fi
        echo "$variant: rc=$rc $(grep -m1 '^selectors rows=' "$log")"
        echo "formats-unsupported:$formats"
        echo "iosurface-formats-refused:$iosurface_formats"
        [ -z "$reason" ] || [ -n "$first_fail" ] || first_fail="$variant: $reason"
        continue
    fi
    if [ -n "$shipping_iosurface" ]; then reason="refused WindowServer-stack IOSurfaces:$shipping_iosurface"
    elif [ -n "$shipping_formats" ]; then reason="unsupported WindowServer-stack formats:$shipping_formats"
    elif [ -n "$poison_pixels" ] && [ "$poison_pixels" != 0 ]; then reason="heap poison in presented frame: $poison_pixels pixels"
    elif [ -n "$swap_sync_unsubmitted" ] && [ "$swap_sync_unsubmitted" != 0 ]; then reason="unsubmitted frames at swap programming: $swap_sync_unsubmitted"
    elif [ "$rc" != 0 ]; then reason="exit $rc: $(grep -m1 -E 'Terminating|abort|reason|invalid descriptor|FAIL' "$log" | cut -c1-200)"
    elif [ "$unsupported" != 0 ]; then reason="$unsupported unsupported: $(grep -m1 'native-metal direct: unsupported ' "$log")"
    elif [ "${cberr:-x}" != 0 ] || [ "${plerr:-x}" != 0 ] || [ "$caerr" != 0 ]; then reason="errors: command_buffer=${cberr:-?} pipeline=${plerr:-?} ca=$caerr"
    elif [ "$status" != OK ]; then reason="frame status ${status:-missing}"
    # An unchanged frame draws nothing (Core Animation skips it, on Apple's GPU too); every other variant draws.
    elif [ "$variant" != static ] && [ "${draws:-0}" = 0 ]; then reason="no draws reached the engine"
    fi
    if [ "$variant" = shape-mask ] && [ -z "$reason" ]; then
        fbf_supported=$(sed -n 's/^shape_mask fbf_supported=\([0-9]*\).*/\1/p' "$log" | tail -1)
        fbf_draws=$(grep -c '^fbf-desc ' "$log" || true)
        if [ "${fbf_supported:-0}" != 1 ]; then reason="device answered isFramebufferReadSupported=${fbf_supported:-missing} (CA corner/avatar mask falls back to dead fc_dest_count=1 without FBF)"
        elif [ "${fbf_draws:-0}" = 0 ]; then reason="no FBF corner/avatar mask draws reached DirectRenderEngine (fbf-desc count=0)"
        fi
    fi
    if [ "$variant" = swap-sync ] && [ -z "$reason" ] && [ -z "$swap_sync_wait" ]; then
        reason="missing swap_sync_wait timing summary"
    fi
    if [ "$variant" = fbf-waitset ] && [ -z "$reason" ]; then
        ws_fbf_cap=$(sed -n 's/^fbf_waitset_cap fbf_supported=\([0-9]*\).*/\1/p' "$log" | tail -1)
        ws_fbf_draws=$(sed -n 's/^fbf_waitset .* fbf_draws=\([0-9]*\).*/\1/p' "$log" | tail -1)
        ws_full_waits=$(sed -n 's/^fbf_waitset .* full_wait_sets=\([0-9]*\).*/\1/p' "$log" | tail -1)
        ws_elided=$(sed -n 's/^fbf_waitset .* elided=\([0-9]*\).*/\1/p' "$log" | tail -1)
        ws_render_line=$(grep -m1 '^native-metal render: ' "$log" || true)
        if [ "${ws_fbf_cap:-0}" != 1 ]; then reason="device answered isFramebufferReadSupported=${ws_fbf_cap:-missing}"
        elif [ "${ws_fbf_draws:-0}" = 0 ]; then reason="no FBF draws recorded by fbf-waitset variant"
        elif [ "${ws_full_waits:-x}" != 0 ]; then reason="fbf-waitset emitted ${ws_full_waits:-?} full Turnip-0007 wait sets"
        elif [ "${ws_elided:-0}" = 0 ]; then reason="fbf-waitset elided 0 non-overlapping FBF draws"
        elif ! printf '%s\n' "$ws_render_line" | grep -q 'fbf_full_wait_sets=0'; then reason="native-metal render stats line missing fbf_full_wait_sets=0"
        fi
    fi
    pipelines=$(grep -c '^census [0-9]* pipeline ' "$log")
    # The distinct Metal function names Core Animation used: vertex/fragment names from its pipeline descriptors,
    # functions it loaded by name, and compute functions — so the REAs can see which shaders each primitive hits.
    fns=$( { sed -n 's/^census [0-9]* pipeline vs=\([^ ]*\) fs=\([^ ]*\).*/\1\n\2/p' "$log";
             sed -n 's/^census [0-9]* function [^ ]* \(.*\)/\1/p' "$log";
             sed -n 's/^census [0-9]* compute-pipeline \(.*\)/\1/p' "$log"; } | sort -u | grep -c . )
    echo "$variant: rc=$rc unsupported=$unsupported command_buffer_errors=${cberr:-?} pipeline_errors=${plerr:-?} ca_errors=$caerr engine_draws=${draws:-0} pipelines=$pipelines metal_functions=$fns ${poison_pixels:+poison_pixels=$poison_pixels }${swap_sync_wait:+$swap_sync_wait }${reason:+FAIL $reason}"
    echo "formats-unsupported:$formats"
    echo "iosurface-formats-refused:$iosurface_formats"
    [ -z "$reason" ] || [ -n "$first_fail" ] || first_fail="$variant: $reason"
done
if [ -n "$first_fail" ]; then echo "CA-DESKTOP FAIL $first_fail"; exit 1; fi
echo "CA-DESKTOP PASS ($*; logs $out)"
