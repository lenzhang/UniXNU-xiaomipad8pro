# Liquid Glass clock streaks: investigation

Branch: `codex/cx-rca-glass-clock-streaks-1218`, based on
`main-repo/claude/display-batch1k-1217` (`2869da8eded177a769f9eddbc9c779477b2be1db`).
This is the isolated worktree supplied for this job. No device access, image/KC
builds, push, or deployment is authorized by this investigation.

Initial evidence: all four owner JPEGs inspected. The six-step montage shows
the band with FBF enabled; the eight-second montage shows a static pattern.
The file `lockscreen-s63-t140.jpg` actually depicts the desktop/Finder/OSK,
not the large lock/login clock. Photos alone do not identify a shader.

Closest scenes:

| Path | Existing coverage | Gap |
| --- | --- | --- |
| `tooling/metal/c179/direct/test-ca-desktop-host.sh` / `CADesktopHost.mm` | CARenderer desktop; Direct mock call/state census | No glass glyphs; mock cannot validate pixels |
| `tooling/metal/turnip-a830/render_trace_host.mm` | `CA_SDF` fill; `CA_GLASS` displacement over analytic rounded shapes; system Metal PNG | No text distance field or highlight/shadow isolation |
| `tooling/metal/direct-a830/render/DirectGlassReplayTests.cpp` | Real QC AIR, glass background/downsample/fixed pipelines, descriptor lifetime | Deliberately poisoned uniform bytes; mock execution; no glyph SDF or pixel oracle |

## Fix-image gate

OPEN. Do not build an image from a visual hypothesis. Need an identified clock
pass and either a host pixel differential or a bounded live pass/texture capture.
No production fix has been selected.
