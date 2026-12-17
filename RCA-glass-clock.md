# Liquid Glass clock: slanted grey band and diagonal streaks

**Result: NEEDS-HOST-RUN. The clock's live pass has not been identified; no
production defect or fix is proved.** The distance/gradient image consumed by
fixed SDF effects and glass-background passes is a plausible lead. The photos
cannot distinguish a corrupt field from an incorrect consumer, shadow, or
attachment fetch. No production change has been selected.

Branch `codex/cx-rca-glass-clock-streaks-1218` starts at
`2869da8eded177a769f9eddbc9c779477b2be1db`, exactly the supplied
`main-repo/claude/display-batch1k-1217` / `origin/claude/display-batch1k-1217`.
The launcher supplied this isolated worktree and writable `_gitdir`; they were
used. No push, tablet/USB/SSH access, process termination, image/KC build, or
`land.sh`. Host executables and Apple-derived material remain outside Git.

Report location: copying this report to `F/RCA-glass-clock.md` was refused
with `Operation not permitted`. This committed worktree-root copy is the
user-authorized fallback; no escalation or external write was pursued.

## Photo evidence

F is the external evidence folder specified in the task (ending in `host-checks/20261217-display`).
All four specified JPEGs were viewed, including both complete montages.

| Path relative to F | Observation | Limit |
| --- | --- | --- |
| `owner-clock-0000/full.jpg` | Grey region crosses the text box, gaps and glyph interiors; slanted left edge and roughly baseline-aligned bottom | Camera image cannot identify a draw |
| `owner-clock-0000/clock-64-63-62-61-59-57.jpg` | Reading order 64,63,62,61,59,57: band in the five FBF-enabled steps; 57 dark/near absent | Different times/glyphs, not a pixel-matched shader A/B |
| `owner-clock-0000/clock-8s.jpg` | Same pattern in eight successive seconds | Fits either cached bad content or deterministic bad shading |
| `owner-clock-0000/lockscreen-s63-t140.jpg` | Actually desktop/Finder/OSK, not the large login/lock clock | Cannot attribute a clock pass from this file |

The no-fault login observation is supplied evidence, not a newly measured
kernel-log result. Enabling FBF can expose an effect that was previously
invisible; correlation does not prove that our fetch implementation draws
the streaks. Persistence across builds does not exclude cached bad fields.

## Path table and scene extension

Paths in this table are relative to the worktree.

| Path:line | Purpose / finding |
| --- | --- |
| `tooling/metal/c179/direct/test-ca-desktop-host.sh:4` | CARenderer desktop over DirectRenderMock; checks calls/state, not pixels |
| `tooling/metal/c179/direct/CADesktopHost.mm:969` | New `WSDRAG_GLASS_TEXT` scene replaces desktop with glass digits on a gradient |
| `tooling/metal/turnip-a830/render_trace_host.mm:448` | Existing `CA_SDF`: analytic shape fill |
| `tooling/metal/turnip-a830/render_trace_host.mm:484` | Existing `CA_GLASS`: circle/capsule displacement; no glyph image |
| `tooling/metal/turnip-a830/render_trace_host.mm:544` | New `CA_GLASS_TEXT`: same glyph scene on system Metal, with pass-state log |
| `tooling/metal/c179/direct/CAGlassTextScene.inc:28` | CoreText rasterizes `12:00` into one 640x240 image, including colon and holes |
| `tooling/metal/c179/direct/CAGlassTextScene.inc:91` | Common CASDFGenerator request and encoding for every ablation; includes gradient |
| `tooling/metal/c179/direct/CAGlassTextScene.inc:107` | Real CASDFLayer/CASDFElementLayer, `mode=distanceField`, image contents and matching zero/one decode distances |
| `tooling/metal/c179/direct/CAGlassTextScene.inc:125` | Preserves original field bytes/metadata; no PNG color conversion of the field |
| `tooling/metal/c179/direct/test-ca-glass-text-host.sh:1` | Six reference cases, optional Direct mock comparison, source checks, raw BGRA differential |
| `tooling/metal/direct-a830/render/DirectGlassReplayTests.cpp:85` | Existing real-QC replay covers background/downsample/fixed families |
| `tooling/metal/direct-a830/render/DirectGlassReplayTests.cpp:187` | Deliberately poisoned argument-arena bytes; descriptor/lifetime test, not a pixel or shader-math oracle |

The cases are `fill`, `displacement`, `highlight`, `shadow`, `inner-shadow`
(invert+punchout), and `all` (shadow, displacement, highlight in that order).
All use the same gradient, glyph raster, and field request. Font/effect
defaults are diagnostic fixtures, **not a claimed duplicate of loginwindow's
private settings**. Pre-generating the field does not automatically exercise
QuartzCore's GPU field-generation/jump-flood path.

One exact command for the lead, from this worktree, outside the sandbox:

```sh
bash tooling/metal/c179/direct/test-ca-glass-text-host.sh /private/tmp/clock-glass-host-1218
```

It builds only a host executable and writes six PNGs, tightly packed 960x540
`result.bgra` files, `field.raw`, `field.txt`, `glyph.png`, and `state.log`
under `/private/tmp/clock-glass-host-1218/reference/<case>/`. It rejects missing
classes/fields, invalid decode ranges, shader errors, missing fixed-shader
draws, and absent/identical fill/highlight output. Success means the reference
fixture ran, **not that this RCA is closed**.

Append a current bundle and matching Direct build directory for mock
calls/state/compilation comparison. An exact bring-up command using artifacts
found on this host is:

```sh
bash tooling/metal/c179/direct/test-ca-glass-text-host.sh /private/tmp/clock-glass-host-1218-mock CURRENT_BUNDLE MATCHING_DIRECT_BUILD
```

Those prebuilt artifacts predate the baseline; they cannot prove baseline
pixels. DirectRenderMock does not execute shaders; pixel export from it is
explicitly refused. No such runtime run was attempted here. Given real A830
output in the same directory layout, comparison is:

```sh
bash tooling/metal/c179/direct/test-ca-glass-text-host.sh --compare /private/tmp/clock-a830 /private/tmp/clock-glass-host-1218/reference
```

It reports maximum channel error and pixels with error >2 for every case.
There is no A830 output or passing pixel comparison in this investigation.

## Shader evidence outside the repository

Read host QuartzCore's `default.metallib` directly, SHA-256
`c7fa32fbf5d0e08564b3d4cf7f3c489f641e1dca67145689e4bdcac17edfea8d`.
Selected modules report macOS 27.2 / AIR 2.9. This identifies the host input;
equivalence to the tablet's framework bytes is unverified.

Validated LLVM bitcode wrappers were extracted and decoded with Homebrew
`llvm-dis`. All `.bc` and `.ll` files are under
`/private/tmp/clock-rca-source/air/`, never in Git. The following are external
analysis file:line references, not checked-in Apple code. Descriptions are
paraphrases of dataflow, not shader listings.

| External listing | Evidence |
| --- | --- |
| `143c9e.ll:9` (`sdf_gen_field_lph`) | Reads nearest-seed coordinates from uint texture slot 3 and coverage from half texture slot 4; signed Euclidean distance, uniform scale/bias, output R plus 0,0,1 |
| `144f6e.ll:9` (`sdf_gen_gradients_lph`) | Center/four-neighbour reads at explicit level 0; right-minus-left and up-minus-down differences; normalize; distance in R, gradient in G/B, A=1 |
| `20634e.ll:9405` (`sdf_rgba_image`) | Affine decode of R and G/B with separate scale/bias; A=1. Color transfer or channel reinterpretation would alter the normal |
| `20634e.ll:6939` (`sdf_gaussian_resolve`) | Rejects insufficient coverage, divides distance by coverage, renormalizes G/B, returns full coverage |
| `20634e.ll:7291` (`sdf_glass_displacement`) | Distance, gradient and uniforms produce a displacement/mask value; fwidth coverage; this helper does not itself sample wallpaper |
| `20634e.ll:7366` (`sdf_glass_highlight`) | Normalizes G/B; directional light dot product; fwidth edge coverage; discards negligible contribution |
| `20634e.ll:7439`, `:7489` | Punchout/ordinary shadows consume distance and shadow uniforms; corrupt R can affect them even if G/B are correct |
| `16103e.ll:14`, `:20`, `:1059` (`glass_background_cr_lph`) | Texture 3 is background; texture 4 explicitly `sdf_texture`; field sampling and half fwidth. Buffers 1,9,6 are background uniforms, extended uniforms, EDR scale |

The GPU gradient generator uses neighbouring texel loads, not dfdx/dfdy.
Its y sign belongs to its coordinate convention; this is no basis to flip
our derivative y sign globally. Consumers do use fwidth, so derivative
translation remains a separate hypothesis.

## Pass-chain audit

This is the **possible QC SDF glass chain**, including optional stages, not
an invented loginwindow trace. In this table `ours-OK` certifies only the
specified source wiring, not hardware pixels. No row is `ours-wrong` on the
evidence obtained. Our paths below start at `tooling/metal/`.

| Stage | Status | Our operation / file:line; limit |
| --- | --- | --- |
| Glyph raster / supplied field | **unknown** | New fixture `c179/direct/CAGlassTextScene.inc:28`, `:102` supplies real glyphs; live producer, encoding and pixels absent |
| Nearest seed / jump flood | **unknown** | `143c9e.ll:14` reads nearest coordinates; neither their producer nor a jump-flood draw is attributed to clock. Do not assume it runs |
| Distance generation | **unknown** | `direct-a830/gfx/DirectGraphicsCompiler.c:208` lowers texture handles; `tex/DirectFormats.inc:19`, `:21` distinguish uint and half. No execution differential for this shader |
| Field blur / Gaussian resolve | **unknown** | Optional helper `20634e.ll:6939`; existing replay downsample chain is background blur, not proof of glyph-field blur |
| Gradient generation | **unknown** | `144f6e.ll:9`: explicit reads/normalization; need bytes/execution for zero-length gradients, edge reads, layout, half conversion |
| Numeric texture format | **ours-OK, mapping only** | `direct-a830/tex/DirectFormats.inc:17`, `:21`, `:23`, `:60`, `:62`, `:65` distinguish half-float/SNORM; no blanket SNORM-to-UNORM substitution found. Live choice unknown |
| Sampler clamp / mip | **ours-OK, packing only** | `direct-a830/gfx/air.rs:341`, `gfx/DirectGraphicsPipeline.cpp:566`, `tex/DirectTextureDescriptors.cpp:624` convey immutable address/filter/LOD state. Generation reads level 0; background may use blur mips. Bound clock views/words unknown |
| Derivative / fwidth | **unknown** | `direct-a830/gfx/DirectGraphicsCompiler.c:321` imports SPIR-V via VTN. Pinned staged translator `lower/sync/barrier.rs:517` maps fragment derivatives to expected fine ops. No local x/y swap found; no ir3/silicon differential |
| SDF decode / displacement map | **unknown** | Fixed image/filter specialization chooses effect; `direct-a830/gfx/air.rs:690` supplies formats, `gfx/DirectGraphicsCompiler.c:208` resources. Need constants, uniforms, field/map pixels |
| Background displacement | **unknown** | `16103e.ll:1060`: `glass_background_cr_lph` consumes slot-4 SDF; `direct-a830/render/DirectGlassReplayTests.cpp:89` compiles family but does not check math |
| Highlight | **unknown** | `20634e.ll:7366` and same translation path; need decoded G/B and fwidth differential |
| Shadow / inner shadow | **unknown** | `20634e.ll:7439`, `:7489`; new ablations select effects. Bounding-box support makes these candidates, not established band-producing passes |
| Foreground blend | **unknown** | `c179/direct/DirectRender.inc:53` copies per-attachment blend ops/factors; actual clock source/destination and specialization absent |
| MRT write mask | **ours-OK, conversion only** | `c179/direct/DirectRender.inc:55` reverses Metal RGBA bits; `direct-a830/rop/DirectRopStatePm4.cpp:605`, `:810` use per-target mask. Need live target-1 mask/pixels |
| Framebuffer fetch value | **unknown** | Capability already YES (`c179/direct/DirectDevice.inc:1425`); `direct-a830/render/DirectRenderEngine.cpp:1104`, `:1166` bind target-indexed descriptors; `gfx/DirectGraphicsCompiler.c:217`, `:369` lower subpass reads. Actual pixels/timing not established |
| Scissor / tile load | **unknown** | `c179/direct/DirectRender.inc:537`, `:543`; `direct-a830/render/DirectRenderEngine.cpp:2432` records pass/area; `sysmem/DirectSysmemPass.cpp:409`, `tiler/DirectGmemTiler.cpp:202` handle clear/load. No clock rect or before/after pixels |
| Depth / stencil | **unknown** | `c179/direct/DirectRender.inc:243`, `:557` convey attachments/references. No live clock state; another glass scene cannot exclude them here |

Staged translator inspected at
| Background displacement | **unknown** | The external background shader listing identifies its field input at texture slot 4; the existing real-QC replay compiles this family but does not check its pixels |
Revision file starts `624bab3918de5b978e1101517abca2b4fa426565`, matching
`direct-a830/build-air.sh:12`. Its patch provenance is not assumed to be a
fresh build of this branch.

## Shared cause with BR_SP: tested boundary

- The field generator, gradient generator, `glass_background_cr_lph` and
  complete `fixed_frag_lph_cpf` AIR modules contain no inttoptr/ptrtoint.
  The small displacement/highlight/shadow helpers take and return values;
  they do not derive buffer addresses from normals. This excludes an
  explicit float-to-pointer cast there, **not a later translator/register
  allocation or descriptor bug**.
- In `144f6e.ll:37` a vector temporary starts with undef; its second lane
  is filled at `:39` before dot/normalization. Displacement's analogous
  temporaries also have both lanes written before use. Undef tokens alone
  therefore do not prove uninitialized live data.
- Numeric degeneracy is different: gradient generation normalizes without
  a zero-length guard; highlight and Gaussian resolve normalize G/B too.
  A plateau can reach a fast-math edge case. Actual input values and a
  host differential are required before blaming NaN handling or changing
  Apple shader semantics.
- Existing app-launch trace contains `glass_background_sdf_cr_lph`
  (`F/brsp-capture/pad1-2219/brsp-trace-1.out:475`), but is not attributed
  to the clock. The poisoned lifetime replay is not an arithmetic
  reproduction of either the fault or streaks.

A shared downstream compiler defect is possible and **unproved**. The
source audit does not justify a production shader, derivative, sampler,
format, blend, fetch, or cache change.

## Smallest capture if host ablations do not reproduce it

Use existing **Direct RuntimeTrace** on one full clock recomposite while
login/lock remains visible, rather than an app-launch fault capture. Lead-only
tablet command, not executed here; arm before a clock minute change:

```sh
printf 'frames=1000\nmatch=_lph\ndescriptors=1\nheap=0\n' > /var/tmp/piano-direct-trace
```

Frames are engine submits, not display frames. Detection is rate limited
to 1 Hz and the detecting submit is not traced (`DirectRuntimeTrace.hpp:64`,
`DirectRuntimeTrace.cpp:321`). `_lph` includes fixed effects and SDF/background
families in one run; filtering only background could omit its producer.
Retain the single recomposite containing the clock box, pass/attachment
IOVAs, constants/uniforms, viewports/scissors, blend/masks, samplers/formats
and descriptor mappings. This is the smallest existing **state** capture
that can identify the chain.

The **decisive pixel payload** in that same run is:

1. Uploaded clock distance/gradient image, or nearest-seed/field/gradient
   producer outputs if GPU-generated: raw bytes, channel format,
   row/tile/UBWC metadata and decode uniforms.
2. Its accumulation/displacement attachment just after the SDF writer,
   before first glass consumer. Existing analytic scene uses target 1;
   do not assume that on the clock before tracing it. If consumer is
   `glass_background_cr_lph`, retain **sampled texture slot 4**.
3. Target 0 over clock box before/after background, highlight, shadow,
   inner-shadow and final foreground draws, plus background source and
   needed blur levels. Snapshot before alias/reuse. Final screenshot
   alone cannot separate these.

Replay captured bindings on host Metal. The first divergent stage decides
the pass: bad uploaded field -> producer/upload/encoding; good raw field
but bad decode -> format/sampling; good map but bad refracted target ->
background sample/gradient; only highlight or shadow differs -> that filter;
clean standalone outputs but bad composition -> MRT/fetch/blend/load/depth.
The six host cases make the same distinctions: fill failing implicates the
shared field/decode; highlight-only failing isolates normal/fwidth, etc.

**Capture capability gap:** the existing trigger does not export texture
pixels. `DirectRenderEngine.cpp:1310` dumps at most 1 KiB per bound uniform
buffer; `DirectRenderTransport.cpp:275` dumps descriptors/mappings, not
pointed-to images. `PIANO_DIRECT_RD_DUMP` is an env-at-startup **compute**
submit hook (`direct-a830/README.md:798`), not live graphics capture.
There is no verified existing one-command pixel capture on the running
build. This minimum payload needs a bounded graphics snapshot hook at the
matched draw/pass boundary, with completion and detiling, or debugger
support confirmed on this device. A state-only rerun is **not** claimed
to decide shader math in one run; no invented `textures=1` option is offered.
No snapshot hook, build or tablet experiment was performed by this job.

## Verification and commits

- `bash -n` passed for both changed runners; `git diff --check` passed.
- `test-ca-glass-text-host.sh --check-source` passed for both Objective-C++
  hosts. Both also compiled and linked under `/private/tmp/clock-rca-source/`.
  Only pre-existing SDK deprecation warnings were emitted.
- Read-only runtime type/default inspection confirmed the generator takes
  and returns CGImageRef, effect classes exist, and common request includes
  gradients with distances -30/+30, maximum distance 30 and smoothing 3.
  It did not create Metal devices/IOSurfaces or generate/render a field.
- No Metal reference, Direct pixel execution or tablet capture ran. New
  scene runtime output awaits the lead.
- `f09eb40f6`: initial photo/scene findings.
- `5cb8dd60a`: shared glyph fixture and six host ablations.
- `c8e9e3182`: nonempty reference checks and suitable default dimensions.

## Fix-image gate

**BLOCKED — no fix-image candidate. FIX=none.**

1. Run the exact host command. Inspect six PNGs/logs and confirm intended
   SDF effects, including glyph holes and colon. Keep generated data outside Git.
2. Attribute live clock to shaders/attachments. Require a matching arithmetic
   reproducer or decisive intermediate pixel capture. Mock PASS is insufficient.
3. Identify ONE wrong operation and a meaningful host red/green test before
   selecting production change. Neither has been established here.
4. A later authorized image must then show no band/streaks, soft glass
   highlights, intact background, and no new faults. This job does not build
   or propose deploying such an image.

RESULT: NEEDS-HOST-RUN CAUSE=clock-pass-and-wrong-operation-unidentified FIX=none NEXT=bash tooling/metal/c179/direct/test-ca-glass-text-host.sh /private/tmp/clock-glass-host-1218
