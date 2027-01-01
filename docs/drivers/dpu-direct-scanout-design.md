# B1 direct scanout and two-plane design

Goal #12 is to scan out the original fullscreen app IOSurface when Core Animation detaches it. The fullscreen desktop handoff
is enabled by default on the fixed internal flip profile. The existing `piano-dpu-direct-scanout=0` argument serves as the A/B control. The display publishes
`MaxNumLayers=1` (and its pointer plane through `IOMFBSupportsGPLite`). [NativeGopDisplay](native-gop-display.md) · [PianoDpu](dpu.md)

## Fullscreen desktop handoff

With `piano-dpu=2 piano-dpu-flip=4`, the new path admits a fresh, exact-panel slot 0 frame when that is the only active slot.
It requires the IOMFB layer-ready bit, a retired A830 watermark captured for that swap, and matching descriptor and IOSurface
unlock seed across the handoff. It accepts linear BGRA and verifies the explicit BGRA-compatible plane of `&BGA`. The display
engine pins and maps the backing into a guarded SMMU window, verifies CPU page
attributes, and cleans the backing before the flush. The live CTL, mixers and source split must match the single-plane plan.

The departing backing remains wired through the next confirmed frame latch. If latch state is unknown, both windows stay pinned
and the copy worker holds swap completion until the shadow latches. A supported fallback draws the current layers into the
shadow. If an unsupported slot move or an unreadable layer prevents that, the last complete image stays visible.

The boot framebuffer (the shadow) is a picture to show only when a composition or a copy has just been completed there. Until
W-452 a rate change went back to it without one, and the panel showed the picture of the start. The ways out of a direct frame are now:

| Case | On the panel |
|---|---|
| Rate change, last client closed, lease lost while idle | The same frame. Only the lease ends (`kPianoDpuFlipKeepFrame`); PianoDpu's window retains and wires the surface until a later flush replaced it. No copy: it needs the GPU client to decode the tiles in time, and a copy that fails leaves the panel black until the next frame (with the copy, 7 of 13 rate changes were black: tablet 1, 2026-12-31, W-457). After a rate change WindowServer draws its second frame into this surface without waiting for the first to be shown, so `swap_submit` returns only once a frame submitted after the change is on the panel |
| A scaled desktop whose next picture cannot be scanned out | That picture's packed copy, through the same scaler (`runScaledJob`), with the pointer drawn in it. The next picture is offered again |
| A frame that gets no lease, while its pixels are whole and readable | The CPU's copy of it in the boot framebuffer, about 20 ms later. While the rows are copied the pointer moves on its own plane, and it stays there; the copy has none. A frame that brings another image of the pointer, or a swap that sets both layers at once, is copied with the pointer drawn in it, and the pointer stands still meanwhile |
| The same surface drawn again in place | The surface, shown again as an ordinary flip |
| A new frame whose tiles did not decode (`res=fault`) | The frame before it, put back by PianoDpu. If a job that writes the surface came after the fence the frame was judged finished by, the frame is offered again once that job is done; its swap stays open until then. Else it is composed at once |
| A swap that completes without its picture (late GPU, changed or unreadable layer) | A copy of the last frame in the boot framebuffer, stretched by the CPU when it was a scaled desktop: the producer may draw the old surface again. The GPU decodes the tiles for that copy. While it does not, the surface itself stays on the panel and the swap stays open, so its producer does not get it back (W-568) |
| A flush without an answer | Black: which window the pipes read is unknown, so there is no frame known to be whole to keep or to copy |
| Display off, driver stop | Black: a wake must not show the desktop of before |

**A busy GPU never makes the panel black (W-568).** On tablet 1 (2027-01-01) Maps had GPU jobs of about 1 s. The next frame's fence had not
passed after 1000 ms, its swap was to complete without a picture, and the copy of the last one failed after 50 ms (`error 16`), because the
decoder needs the same GPU. The boot framebuffer was cleared and shown, at 20:30:29 and at 20:35:36, until the GPU was done. The job now
keeps its swap and runs again every 16 ms, with a fence wait of up to 1000 ms each time. It ends by showing its own frame, or by the copy if
that frame was written again or given up. PianoDpu's window holds a reference to the surface and its wired memory, so an app or a WindowServer
that ends cannot free what the pipes read. WindowServer's last close ends the open swap, and the next one's first frame replaces the window.

Every other way to a cleared boot framebuffer, and what a busy GPU does there (read from the code):

| Path | Black with a busy GPU |
|---|---|
| Rate change, a lease lost while idle, the 30 Hz still | No: the same window goes on |
| A frame composed by the CPU, a desktop of another size, a movie under the desktop | No: the old frame stays until all rows are there |
| A frame after a packed scaled one; WindowServer's first frame | No: cleared only after the new surface latched |
| USB-C display | No: the frame before stays, the new one is offered again at each vsync. Black while the link trains |
| Wake | Black until the first new frame, as before: the desktop of before must not show. The backlight waits for that frame (`piano-wake-framesync`) |
| Display off, driver stop | Black, at once, also while a swap is held |
| A DPU flush without an answer, an SMMU fault, a rate that no check verifies | Black is possible, a busy GPU does not cause them |

The picture of the start is cleared once WindowServer's first frame is on the panel and the boot cover is over, so PianoDpu's own
reverts to the boot framebuffer cannot show it either. Autonomous `piano-dpu-refresh=auto` uses the shadow
path, since its timer can request a timing change outside the display worker. `machdep.piano_dpu_direct_scanout` reports
confirmed hits and fallback decisions with refusal counts. `compose-cursor-moves` counts the places the pointer's plane got while the CPU
copied a frame, `compose-cursor-us` and `compose-cursor-max-us` the time the copy thread spent looking for them (the rows are other
threads' then; W-506, host tested, tablet pending).

### A desktop of another size (W-465)

System Settings offers 3600×2403, 2800×1869, 2400×1602 and 2000×1335 beside the panel's own size. WindowServer draws those as UBWC
tiles where its surface has the room for them, else as linear BGRA rows (below). Each such swap used to be composed by the CPU into the
boot framebuffer with a software pointer. It now takes the path above: the same lease, seed and fence checks, the same release after the
vblank, the same behaviour at a rate change. What differs:

- The VIG pair reads its two source halves through QSEED3-lite, with a filter of four pixels a direction and one grid for both halves
  ([dpu.md](dpu.md#the-scalers-filter), W-559; until then bilinear, with the steps of Linux's `_dpu_plane_setup_scaler3`).
- Each half reads the columns of the other one that its filter needs, as the scaler's pixel extension.
- The pointer stays on DMA4 in panel coordinates, its picture scaled in software as on a native desktop.
- The first frame after a packed one clears the boot framebuffer: a revert reads it in the panel's own rows.
- The core clock and the MM0 vote are checked for the source before any register is written. A refusal is `dpu-scale`.
  The clock refuses 3600×2403 at 144 Hz, so the panel runs 120 Hz at that size ([dpu-m3.md](dpu-m3.md), "A size a rate cannot carry").
- After the flip that changes the size, the scaler words are read back. A difference turns the scaler off for this boot.

Verified on tablet 1 with rows (2026-12-31): at 120 Hz a drag cost the kernel 27 % of a core at 2800×1869 (180 % before) and 28 % at
3600×2403 (190 %), with every picture scanned out.

**Tiles at these sizes (W-463).** The pipe decodes UBWC before its scaler, so a scaled desktop can be the same tiles as a native one
(Linux `dpu_12_0_sm8750.h`: the VIG pipes have both; `dpu_formats.c` has no rule on the size). The program is the two existing ones
together: the decoder's formats, strides and addresses, and the scaler's words. They meet in `SSPP_SRC_OP_MODE`, which needs bit 0
(decoder) and bit 31 (the scaler's pixel extension) at once. Clock and MM0 vote stay those of the rows, more than tiles need.

`surfacePixels()` decides per surface, the same arithmetic in Metal and in the display: the flags and the tiles must fit in the
allocation Core Animation made for Apple's own compression.

| Desktop | Tiles and flags | Room in the surface (inferred) | Result |
|---|---|---|---|
| 3600×2403 | 35,409,920 bytes | 35,340,288 | rows |
| 2800×1869 | 21,180,416 | 21,233,664 | tiles |
| 2400×1602 | 15,802,368 | 15,777,792 | rows |
| 2000×1335 | 11,055,104 | 10,895,360 | rows |

The room is CoreVideo's for `&BGA` on a Mac, rounded up to 16 KiB. That gives exactly the 27,983,872 bytes seen on the tablet at the
panel's size; the four scaled surfaces have not been read on a tablet. The kernel log gives both after a change of the size:
`RGB scaler scans the desktop out: 2800x1869 tiles pitch 11264 in 21233664 bytes, ...`. No size is listed in the code: a surface with more room gets tiles.

The Metal driver draws such tiles only when the kernel's device flag `NativeAdrenoDeviceScaledTiles` is set, and the display reads tiles
only from a surface with the driver's mark. An older one of the two means rows. `machdep.native_gop_flip_compressed=0` turns tiles
off at every size for the next WindowServer. Host tested, tablet pending.

### A830 producer lease

PianoA830 answers the kernel-only `native-adreno-display-lease` request for the current IOSurface descriptor and unlock seed.
It prepares the descriptor, matches its physical pages to one writable imported BO, and refuses ambiguous aliases. The page by
page comparison is done once and holds while four things stand: the descriptor, its preparation ID (XNU gives each wiring a new
one), the BO's mapping handle (never reused) and the VM's count of pages mapped a second time. The VM keeps the last four results.
The BO's import state, its quarantine, the length, the first page's owner and the write permission are checked at every lease. A
descriptor that is no `IOGeneralMemoryDescriptor` is compared every time. The VM then marks the BO leased. None of this holds the
ring issue lock: the VM's table lock can be behind another process's map, and every submission would wait with the lease.

With the BO leased and the ring issue lock held, it requires a current producer and reset epoch, completion covering the swap, and no
unfinished job that may write this BO; otherwise the lease ends again. A submission looks for leases and gets its fence in one hold of
that lock, so a writer is either found here or has found the lease and marked it, which the last check refuses
(`tests/test_leaserace.cpp`).

A later job may write the BO when it names it, unless its complete manifest left the BO's first page out
(`NativeAdrenoSubmit::writerOpen`, the surface fence table of `NativeAdrenoSurfaceFence.h`). A job that names the BO and has no complete
manifest counts as a writer, and so does every job that names it while the table does not know its page. That is the question
submissions are asked once the BO is leased (below). Each job answers for itself (W-547): before, one undeclared job of any process made
writers of all the older ones that name the BO, also of WindowServer's next frame, which only reads the shown one. Photos sends such jobs
while it scrolls: 27 copies in a minute, each after 75 to 150 ms without a picture (measured in a user's report, v1.3.7). Until
W-203 the lease wanted an empty ring instead. In a drag WindowServer draws the next frame while this one is handed over, and each
refusal under a direct frame cost a composed copy of the whole panel, 140 to 180 ms without a picture. The refusal is still counted as
`lease-locked-ring-busy` in `machdep.piano_dpu_direct_scanout`; `lease-pre-ring-busy` stays 0.

A SubmitJob record names every BO its job uses, and a complete manifest names the ones it writes. Only a job that names the
leased BO and may write it (listed as written, or no complete manifest) retries until retirement. The rest of its window goes
on: the next frame, a read of the shown one, and the compressed copy the display worker waits for while it holds the lease.
New aliases, unmapping and cache-mode changes are blocked while leased. A pending writer asks the display worker to end the
lease. The worker also detects producer close, WindowServer exit, and reset while swaps are idle. The DPU rechecks the retained lease after wiring and after the latch.
Final release clears the exclusion once the old window can no longer fetch. Last display-client close and mode transitions
end the lease and keep the frame; blanking and stop go to a black shadow. Ordinary flip and copy remain available for refused frames outside an active direct handoff.

Detached app surfaces and hardware overlays need the additional evidence and fallback support in the design below. The host
tests exercise simulated frame latches and DMA backing ownership. Tablet qualification remains open.

## Admission and visible fallback

The IOMFB request has four slots. Each changed bit replaces its slot or clears it when the incoming surface is null. Each
clear bit preserves the previous slot. Apply the entire change before resolving roles. In `20261117-flash2242` swap 1952
turned slot 0 off, moved the fullscreen `&BGA` desktop to slot 1 and put `420v` video in slot 2. The fixed slot mapping
treated the desktop as cursor input and ignored the video. A missing slot 0 must never erase a visible frame.
[Admission model](../../package/NativeGopDisplay/GopDirectScanout.h)

| Opt-in mode | Required layer roles |
|---|---|
| `MaxNumLayers=1` | One detached, opaque RGB surface covering exactly 3200×2136 at the origin in both source and destination. Require `0x1000` in the incoming CA detach flags, before translation to IOMFB flags. Any of the four slots can carry the plane. |
| `MaxNumLayers=2` | Allow a single detached fullscreen surface or one opaque fullscreen base and one premultiplied overlay above it in verified Z-order. At least one surface must be detached. Base and overlay can arrive in either slot order and must use distinct backing identities. |

Every direct surface requires identity geometry, matching SDR color, an unscaled and in-bounds integer rectangle with even
coordinates and extents, and a linear four-byte plane. BGRA accepts zero or one explicit plane. `&BGA` requires exactly one
explicit plane proven to hold linear pixels. Pass its plane-0 offset and pitch to scanout as BGRA. Pitch and offset use
64-byte alignment, pitch fits the 16-bit SSPP field, and the final pixel and fetch margin fit the allocation and guarded
SMMU window under the existing flip policy. Each plane requires a retired GPU producer fence tied to the backing and seed.
Verify the backing page attributes for either cache mode. Write-combined pages require an initialized clean epoch and
barrier. Write-back pages require a completed clean after producer retirement. Missing layout, color, fence or visibility
proof refuses the entire direct request.
[DPU validation and SMMU mapping](dpu.md)

A refusal can switch only to a ready composited image for that exact swap revision, including every active layer in its
current role. Otherwise keep the last confirmed scanout, or the initial visible target during bootstrap. Keep the shown and
pending backings pinned. Publish the new frame and retire the old backing only after its matching latch is confirmed.
A timeout with unknown hardware state keeps both pinned and blocks further presentation until readback or a confirmed
revert settles it. This contract needs a compositor fallback that can consume every requested role and format. The
existing slot-0/slot-1 composition path cannot supply that guarantee on its own.
[Swap state and latch model](../../package/NativeGopDisplay/GopDirectScanout.h)

## SM8750 DPU 12.0 contract

The panel route uses one video CTL, LM0 at `0x44000` and LM1 at `0x45000`, with VIG0 and VIG1 fetching 1600 pixels each.
Read back this exclusive topology and the base stage before enabling. The model accepts the background selector or a
verified foreground stage, with the overlay immediately above it. The saved survey used foreground register index 5 on
both mixers, which puts the overlay at index 6. [Panel survey](dpu.md)

| Pipe pair, left then right | DPU-relative bases | Fetch and pipe active bits | CTL flush bits |
|---|---|---|---|
| VIG0 + VIG1, base | `0x4000`, `0x6000` | 16, 17 | 0, 1 |
| DMA0 + DMA1, first choice | `0x24000`, `0x26000` | 0, 1 | 11, 12 |
| DMA2 + DMA3 | `0x28000`, `0x2a000` | 2, 3 | 24, 25 |
| VIG2 + VIG3 | `0x8000`, `0xa000` | 18, 19 | 2, 18 |

Lease each required pipe exclusively. DMA4/5 stay reserved by this model. Intersect the overlay destination with
`[0,1600)` and `[1600,3200)`. Advance source X by the matching destination delta. For a split, the two source widths must
sum to the original width with no shared pixels or gap. The right pipe uses the pair's panel X coordinate in `OUT_XY`.
Both mixers select the same ordered pair for a split. A wholly left or right overlay uses only that half's pipe and mixer.
The SSPPs use one linear rectangle each and enable pixel alpha only for the overlay.
[Geometry and pipe planner](../../package/PianoDpu/DpuOverlayPlan.h)

On v12, use `LM_BG_SRC_SEL` at LM `+0x14` and foreground `FG_SRC_SEL` at `+0x44 + 0x30 × index`. There are two byte
selectors per stage with `0xc0` for no source. The base split is `0x4140`, DMA0+DMA1 is `0x0100`, and an unused stage is
`0xc0c0`. The blend-op word at `+0x40 + 0x30 × index` is `0x100` for an opaque foreground or `0x600` for
premultiplied foreground over the base. The 10-bit constant alpha word at `+0x48 + 0x30 × index` is `0x03ff0000` for
each. `LM_OP_MODE` bit 31 marks the right mixer. The model provides equivalent pre-v12 `CTL_LAYER` and `EXT1..4` words for
comparison only. DPU 12.0 programs stage selection through the LM crossbar.
[Upstream CTL register change](https://lkml.iu.edu/hypermail/linux/kernel/2506.2/04706.html)

Replace `CTL_FETCH_PIPE_ACTIVE` at `+0xfc` and `CTL_PIPE_ACTIVE` at `+0x12c` with `0x00030000` plus the new overlay
bits. `CTL_LAYER_ACTIVE` at `+0x130` is `0x3`. Flush once at CTL `+0x18` with base `0x000200c3` (VIG0/1, LM0/1 and
CTL), plus the arriving and departing SSPP flush bits. Teardown writes empty overlay selectors and replaces the active
masks with the VIG-only image in the same transaction. For a full DMA0/1 overlay this gives a teardown flush of
`0x000218c3` and a latched fetch and pipe mask of `0x00030000`. Keep INTF, DSC, MERGE_3D, PCC and panel timing outside
these writes.
[Register and transition model](../../package/PianoDpu/DpuOverlayPlan.h)

Register facts were checked against the Linux SM8750 catalog and `dpu_hw_ctl.c`, `dpu_hw_lm.c` and `dpu_hw_sspp.c` at
`b5100d5f2e0bb80e1191d521a48596674608eb3d`. The model code is GPL-2.0-or-later and was written from those facts.

## Installed `detach-diag` gate

1. On frozen installed `v13.1y12w`, run the observation-only `detach-diag` control at the original 60 fps. Record successful
   positive samples over drawable reuse and across windowed/fullscreen, pointer visibility and overlay transitions. Keep
   display capabilities and the installed scanout configuration in their control state.
2. Correlate monotonic time, frame, IOSurface ID and seed with raw `IOSurfaceGetDetachModeCode`, raw
   `displayCompositingInternalStatus`, real FourCC, plane/offset/pitch/allocation, effective color, geometry, opacity,
   cursor and visibility. Decode CA, server and display reasons from bits 0–15, 16–31 and 32–47. Capture the incoming
   detach flags (especially `0x1000`) and accepted IOMFB slots, rectangles and flags for the same candidate where
   observable. `0x002200070017` would show the ordinary layer-count rejection for that attempt. An earlier rejection
   needs its own identified condition. Zero, stale or missing values leave the gate open.
3. Establish original versus submitted versus displayed IOSurface identity with separate GPU completion and DPU latch
   evidence. Before enabling, qualify real producer ordering, cache/page visibility, SMMU guards and reuse after
   retirement. Demonstrate visible fallback and clean latch/revert in attended RAM tests across cursor and Z-order
   changes, fullscreen/app exit, color, screenshot and sleep/wake. Require optical continuity, no DPU faults or
   underruns, a qualified bandwidth vote, and active thermal protections. Installed enablement requires its own
   qualification after RAM.
   [Presentation feedback](presented-time.md) · [Cache-clean qualification](dpu-m2-analysis.md)
