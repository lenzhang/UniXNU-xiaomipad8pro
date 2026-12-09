# SPDX-License-Identifier: GPL-2.0-or-later
"""Known-positive guard for the tile wiring: frontend 0156 and the bridge's tile exports.

The base (0121 no-ops, 0154 nil refusal, a bridge without tile symbols) must not build a tile
pipeline, carry a pass's tile fields or record a tile binding or dispatch: `FAIL-BEFORE ...
tile-wired=0`. The fixed frontend and bridge compile their production blocks (the factory, the tile
state, the encoder's tile methods, the pass helper; the bridge's tile pipeline, encoder, stage and
dispatch exports) against a stand-in runtime that keeps the runtime's own refusal rules, and every
selector must reach it with its arguments: `PASS-AFTER`. No translation, compilation or GPU
execution happens here: the interpreter leg is test-tile-translator-host.sh, and
supportsTileShaders stays NO (host/capability, test-family-host.sh are unchanged by design).
"""
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
HERE = NAM / "host/tile"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
ADAPTER = NAM / "source/work/adapter"
FIX = NAM / "source/bridge-inputs/patches/tile-functions-installed.patch"
FRONTEND_FIX = "0156-frontend-tile-functions.patch"
FACTORY_END = "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:"
# 0155 (stitch signature dump) follows the tile factories in the series; whichever comes first ends the factory block.
FACTORY_NEXT = "// UniXNU-piano (0155): keep the inputs of a stitching Signature refusal."
ENCODER_END = "- (void)setStencilReferenceValue:(uint32_t)v {"
# (start marker, end marker) of each production block of the patched bridge source.
BRIDGE_BLOCKS = (
    ("/// The tile pipeline (`MTLTileRenderPipelineDescriptor`)", '#[unsafe(no_mangle)]\npub extern "C" fn nmb_render_pipeline_max_total_threads'),
    ("/// `maxTotalThreadsPerThreadgroup` of a render pipeline's state", "fn color_attachment("),
    ('#[repr(C)]\npub struct NmbPassAttachment {', '#[unsafe(no_mangle)]\npub extern "C" fn nmb_encoder_end('),
    ("/// The tile stage of a render encoder", "fn bad_stage("),
    ('#[unsafe(no_mangle)]\npub extern "C" fn nmb_encoder_set_buffer(', '#[unsafe(no_mangle)]\npub extern "C" fn nmb_render_set_vertex_buffer_with_stride('),
    ('#[unsafe(no_mangle)]\npub unsafe extern "C" fn nmb_encoder_set_bytes(', '#[unsafe(no_mangle)]\npub extern "C" fn nmb_compute_set_pipeline('),
    ("/// `setThreadgroupMemoryLength:offset:atIndex:`: the tile memory", '#[unsafe(no_mangle)]\npub extern "C" fn nmb_render_set_pipeline('),
)


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, timeout=300, **kwargs)


def checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode:
        raise AssertionError(f"command failed ({result.returncode}): {command!r}\n"
                             f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def apply(patch, target):
    with patch.open("rb") as source:
        checked(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", str(target)],
                stdin=source, env={**os.environ, "LC_ALL": "C"})


def block(text, start, end, *also):
    begin = text.index(start)
    return text[begin:until(text, begin, end, *also)]


def until(text, begin, *markers):
    # the first of the markers that follows `begin`
    return min(text.index(marker, begin) for marker in markers if marker in text[begin:])


def factory_block(text, start):
    begin = text.rindex(start) if start.startswith("- (") else text.index(start)
    return text[begin:until(text, begin, FACTORY_END, FACTORY_NEXT)]


def frontend(work, fixed):
    target = work / "frontend.mm"
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    checked(["python3", "-B", str(FRONTEND / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in sorted(FRONTEND.glob("*.patch")):
        if fixed or patch.name != FRONTEND_FIX:
            apply(patch, target)
    source = target.read_text()
    if fixed:
        declarations = block(source, "struct NmbFunctionArray {NmbFunction *const *functions;uint64_t count;};", "struct NmbMeshStage {")
        # 0155's own declarations follow this block in the series: the block ends at its last line, not at the next extern.
        last = 'extern "C" bool nmb_render_dispatch_threads_per_tile_in_region(NmbEncoder *,const uint64_t threads[3],const uint64_t region[6]);\n'
        start = source.index("// UniXNU-piano (0156): tile pipelines. The bridge's record")
        declarations += source[start:source.index(last, start) + len(last)]
        state = block(source, "// UniXNU-piano (0156): a pipeline made from an MTLTileRenderPipelineDescriptor",
                      "// SPDX-License-Identifier: MIT\n// NativeMetal PR #5.")
        factory = factory_block(source, "// UniXNU-piano (0156): MTLTileRenderPipelineDescriptor into the bridge's record.")
        encoder = block(source, "- (void)setTileBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:", ENCODER_END)
        passing = block(source, "static NmbEncoder *renderEncoderWithTile(NmbCommandBuffer *commandBuffer,", "// Adapted from UniXNU/AdrenoMetal")
    else:
        declarations = state = ""
        # 0155's own code follows the base's tile factories: the block ends where 0155 begins.
        factory = factory_block(source, "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:")
        encoder = block(source, "// Tile pipeline creation signals clients to use their ordinary render/compute path.", ENCODER_END)
        passing = ""
    fixture = (HERE / "tile_frontend_host.mm").read_text()
    include = '#include "bridge/NativeMetalObjects.h"\n'
    assert fixture.count(include) == 1
    fixture = fixture.replace(include, include + declarations + "\n")
    for mark, production in (("// @PRODUCTION_TILE_STATE@", state), ("// @PRODUCTION_FACTORY@", factory),
                             ("// @PRODUCTION_ENCODER@", encoder)):
        assert fixture.count(mark) == 1, mark
        fixture = fixture.replace(mark, production)
    if passing:
        stand_in = ('static NmbEncoder *renderEncoderWithTile(NmbCommandBuffer *,const struct NmbRenderPassDescriptor *,'
                    'MTLRenderPassDescriptor *) {return nullptr;}\n')
        assert fixture.count(stand_in) == 1
        fixture = fixture.replace(stand_in, passing)
    return fixture


# The base bridge's stage exports: every stage but the tile stage, which it refuses as a stage that fits no encoder.
BASE_STAGE_EXPORTS = """
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer(encoder: *mut NmbEncoder, stage: u32, buffer: *mut NmbBuffer, offset: u64, index: u32) -> bool {
    guard(false, || { match (get_mut(encoder)?, stage) { (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer(optional(buffer)?.map(|b| &b.0), offset, index), _ => return Err(bad_stage(stage)) }.map_err(e("set buffer"))?; Ok(true) })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_buffer_offset(encoder: *mut NmbEncoder, stage: u32, offset: u64, index: u32) -> bool {
    guard(false, || { match (get_mut(encoder)?, stage) { (NmbEncoder::Compute(c), COMPUTE) => c.set_buffer_offset(offset, index), _ => return Err(bad_stage(stage)) }.map_err(e("set buffer offset"))?; Ok(true) })
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_encoder_set_bytes(encoder: *mut NmbEncoder, stage: u32, bytes: *const c_void, length: usize, index: u32) -> bool {
    guard(false, || { if bytes.is_null() { return Err("null bytes".into()); } let bytes = unsafe { std::slice::from_raw_parts(bytes as *const u8, length) }; match (get_mut(encoder)?, stage) { (NmbEncoder::Compute(c), COMPUTE) => c.set_bytes(bytes, index), _ => return Err(bad_stage(stage)) }.map_err(e("set bytes"))?; Ok(true) })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_texture(encoder: *mut NmbEncoder, stage: u32, texture: *mut NmbTexture, index: u32) -> bool {
    guard(false, || { match (get_mut(encoder)?, stage) { (NmbEncoder::Compute(c), COMPUTE) => c.set_texture(optional(texture)?.map(|t| &t.0), index), _ => return Err(bad_stage(stage)) }.map_err(e("set texture"))?; Ok(true) })
}
#[unsafe(no_mangle)]
pub extern "C" fn nmb_encoder_set_sampler(encoder: *mut NmbEncoder, stage: u32, sampler: *mut NmbSampler, index: u32) -> bool {
    guard(false, || { match (get_mut(encoder)?, stage) { (NmbEncoder::Compute(c), COMPUTE) => c.set_sampler_state(optional(sampler)?.map(|s| &s.0), index), _ => return Err(bad_stage(stage)) }.map_err(e("set sampler"))?; Ok(true) })
}
"""


def bridge(work, fixed):
    shutil.copytree(ADAPTER, work / "adapter")
    production = "" if fixed else BASE_STAGE_EXPORTS
    if fixed:
        source = work / "adapter/bridge/NativeMetalObjects.rs"
        apply(FIX, source)
        text = source.read_text()
        production = "\n".join(block(text, start, end) for start, end in BRIDGE_BLOCKS)
    fixture = (HERE / "tile_bridge_host.rs").read_text()
    # The production pass records replace the stand-in's where they are extracted; the stand-in keeps the options and function array.
    if fixed:
        for stand_in in ("#[repr(C)]\npub struct NmbPassAttachment {", "#[repr(C)]\npub struct NmbRenderPassDescriptor {"):
            begin = fixture.index(stand_in)
            fixture = fixture[:begin] + fixture[fixture.index("}\n", begin) + 2:]
    assert fixture.count("// @PRODUCTION_TILE_EXPORTS@") == 1
    return fixture.replace("// @PRODUCTION_TILE_EXPORTS@", production)


def rustc():
    # The bridge's own toolchain where it is installed (bridge-manifest.json names it); any rustc of edition 2024 otherwise.
    toolchain = "nightly-2026-11-15"
    user = Path(pwd.getpwuid(os.getuid()).pw_dir)
    homes = [os.environ.get("RUSTUP_HOME"), Path.home() / ".rustup", user / ".rustup"]
    for home in homes:
        found = sorted(Path(home).glob(f"toolchains/{toolchain}*/bin/rustc")) if home and Path(home).is_dir() else []
        if found:
            return str(found[0])
    for candidate in (shutil.which("rustc"), user / ".cargo/bin/rustc"):
        if candidate and Path(candidate).is_file():
            return str(candidate)
    raise AssertionError("rustc is required for the production bridge guard")


def variant(root, fixed):
    with tempfile.TemporaryDirectory(prefix=f"nam-tile-{'after' if fixed else 'before'}-", dir=root) as temporary:
        work = Path(temporary)
        rust = work / "tile.rs"
        objc = work / "tile.mm"
        rust.write_text(bridge(work, fixed))
        objc.write_text(frontend(work, fixed))
        library = work / "libtile.a"
        executable = work / "tile-test"
        checked([rustc(), "--edition=2024", "--crate-type=staticlib", "-A", "dead_code", str(rust), "-o", str(library)])
        checked(["xcrun", "clang++", "-fobjc-arc", "-O1", "-std=c++17", "-Wno-unused-function", "-Wno-unused-variable",
                 f"-DTILE_FIXED={int(fixed)}", "-I", str(work / "adapter"), "-I", str(work / "adapter/bridge"),
                 str(objc), str(library), "-o", str(executable), "-framework", "Foundation", "-framework", "Metal"])
        return run([str(executable)])


def main():
    with tempfile.TemporaryDirectory(prefix="nam-tile-") as temporary:
        before = variant(temporary, False)
        print("BEFORE stdout:\n" + before.stdout + "BEFORE stderr:\n" + before.stderr, end="")
        if before.returncode == 0 or "tile-wired=0" not in before.stdout:
            print("FAIL: the base unexpectedly wires tile pipelines")
            return 1
        print("FAIL-BEFORE: no tile pipeline, pass tile fields, tile binding or tile dispatch reaches the runtime")
        if not FIX.is_file() or not (FRONTEND / FRONTEND_FIX).is_file():
            print("RESULT FAIL: the tile function patches are absent")
            return 1
        after = variant(temporary, True)
        print("AFTER stdout:\n" + after.stdout + "AFTER stderr:\n" + after.stderr, end="")
        if after.returncode or "PASS tile-wired=1" not in after.stdout:
            print("RESULT FAIL: fixed tile wiring")
            return 1
        print("PASS-AFTER: tile pipeline descriptor, state answers, reflection and both factories reach the runtime")
        print("PASS-AFTER: pass tile fields reach the runtime's pass descriptor; an invalid tile refuses the pass")
        print("PASS-AFTER: tile bindings, tile memory and tile dispatches reach the runtime; a non-tile dispatch is refused")
        print("HOST STAND-IN ONLY: the runtime's rules are stood in; no translation, compilation or GPU execution")
        print("CAPABILITY UNCHANGED: supportsTileShaders/supportsImageBlocks NO; no end-to-end tile render is claimed")
        print("RESULT PASS: tile selectors reach the runtime through the bridge")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
