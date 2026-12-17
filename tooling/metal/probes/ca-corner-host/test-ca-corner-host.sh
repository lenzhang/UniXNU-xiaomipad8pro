#!/bin/bash
# SPDX-License-Identifier: MIT
# Real QuartzCore circle/superellipse image guard: Apple Metal vs our frontend on host Vulkan.
# Lives outside tooling/metal/c179/adapter: that tree is digest-pinned as a bridge build input (bridge-inputs/c179.json), so a
# host-only instrument change there breaks every bridge build. uber_diff_host.mm here is the fixed copy (CA texture-matrix rows).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
qc=${PIANO_REAL_QUARTZCORE_METALLIB:-}
frontend=${NMB_FRONTEND_BUNDLE:-}
loader=${PIANO_HOST_VULKAN_LOADER:-/opt/homebrew/lib/libMoltenVK.dylib}
if [ -z "$qc" ] || [ -z "$frontend" ] || [ ! -f "$loader" ]; then
    printf 'SKIP ca-corner-host: set PIANO_REAL_QUARTZCORE_METALLIB, NMB_FRONTEND_BUNDLE and PIANO_HOST_VULKAN_LOADER\n'
    exit 0
fi
out=$(mktemp -d /tmp/piano-ca-corner.XXXXXX)
cleanup() {
    python3 -I -c 'import shutil,sys; shutil.rmtree(sys.argv[1], ignore_errors=True)' "$out"
}
trap cleanup EXIT

xcrun clang++ -std=c++17 -fobjc-arc -I"$root/tooling/metal/c179/adapter" \
    -framework Foundation -framework Metal \
    "$here/uber_diff_host.mm" \
    -Wl,-undefined,dynamic_lookup -o "$out/uber"
python3 -I -c 'import sys
bools = """fc_framebuffer_fetch fc_has_asg_77_weights fc_has_attachment_0 fc_has_attachment_1 fc_has_attachment_2 fc_has_color_cube0 fc_has_color_cube1 fc_has_color_params fc_has_color_trc0 fc_has_color_trc1 fc_has_gamma_luts fc_has_image_0A fc_has_image_0B fc_has_image_0C fc_has_image_1A fc_has_image_1B fc_has_image_1C fc_has_lod_bias fc_has_noise_scale fc_has_noise_tex fc_has_ycbcr_matrix fc_clamp_color fc_color_match_skip_premultiply0 fc_color_match_skip_premultiply1 fc_color_opaque0 fc_color_opaque1 fc_debug_xr fc_extended_range fc_has_edr_factor fc_has_hdr_scale fc_has_lut_tex fc_has_premultiply fc_unbounded_range""".split()
uchars = """fc_vertex_layout fc_texcoord_count1 fc_attachment_count fc_color_inputs0 fc_color_inputs1 fc_coord_function0 fc_coord_function1 fc_dest_count fc_dest_index fc_destination_function fc_filter0 fc_filter1 fc_image_count fc_image_function0 fc_image_function1 fc_memoryless_index0 fc_memoryless_index1 fc_noise_width fc_plane_count0 fc_plane_count1 fc_texture_function""".split()
tokens = ["fixed_frag_lph_cpf", "fc_generic:bool:true", "fc_base_color:bool:false", "fc_perspective:bool:false", "fc_texcoord_count0:uchar:1", "fc_blend_function:uchar:63", "fc_dest_count:uchar:1"]
tokens += [name + ":bool:false" for name in bools]
tokens += [name + ":uchar:0" for name in uchars]
tokens += ["fc_color_opcodes0:uchar4:0,0,0,0", "fc_color_opcodes1:uchar4:0,0,0,0", "fc_color_opcodes_ext0:uchar2:0,0", "fc_color_opcodes_ext1:uchar2:0,0"]
open(sys.argv[1], "w").write(" ".join(tokens) + "\n")' "$out/recipe"

for shape in 10 11; do
    mkdir "$out/apple-$shape" "$out/ours-$shape"
    UBER_IMAGE_FUNCTION=$shape UBER_TEXTURE_FUNCTION=1 NMB_FRONTEND_BUNDLE=$frontend \
        "$out/uber" apple "$out/cache-apple" "$qc" "$out/recipe" "$out/apple-$shape" > "$out/apple-$shape.log" 2>&1
    UBER_IMAGE_FUNCTION=$shape UBER_TEXTURE_FUNCTION=1 NMB_FRONTEND_BUNDLE=$frontend \
        "$out/uber" "$loader" "$out/cache-ours" "$qc" "$out/recipe" "$out/ours-$shape" > "$out/ours-$shape.log" 2>&1
    cmp "$out/apple-$shape/R001.bgra" "$out/ours-$shape/R001.bgra"
done
python3 -I -c 'import sys
pixels = open(sys.argv[1], "rb").read()
alpha = lambda x,y: pixels[(y * 64 + x) * 4 + 3]
assert alpha(32,32) == 255, ("circle center", alpha(32,32))
assert 16 <= alpha(45,45) <= 192, ("45-degree circle coverage, diamond would be zero", alpha(45,45))
assert alpha(46,46) == 0, ("outside quarter circle", alpha(46,46))
print("PASS ca-corner-host: Apple == ours for circle/superellipse; 45-degree coverage", alpha(45,45))' "$out/ours-10/R001.bgra"
