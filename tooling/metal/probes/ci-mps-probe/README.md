# On-pad Core Image and MPS probe

Build with the Mac's SDK and run the Apple GPU baseline.

```sh
tooling/metal/probes/ci-mps-probe/build.sh /tmp/ci-mps-probe
/tmp/ci-mps-probe --all
```

The executable is arm64 macOS, ad-hoc signed, with no entitlements. Run
`--device`, `--ci`, or `--mps` to repeat one stage. Keep stdout and stderr
together. Each CI or MPS case forks and re-execs, so an assert still leaves a
signal number, the original stderr, and a result for the next case. The final
`PROBE` line reports the default device and the two workload results. Exit
status 1 means a missing device or a failed case.

Core Image uses default Metal CIContext options and renders a generated RGBA8
image to a bitmap at 64 and 1024 pixels square with radius 4. The S46 REAs leave
iconservicesagent's working format and intermediate caching options unspecified.
The checksum is FNV-1a of the bitmap. Direct MPS encodes sigma 2 into separate
source and destination textures of each format and checks command completion.

## Login-window (`--login-window` runbook)

On the host, set `PAD_SSH` to the tablet account's SSH destination, then copy the
binary. The first SSH run below installs a root-owned copy for use before login.

```sh
PAD_SSH=leo@PAD2_ADDRESS
scp /tmp/ci-mps-probe "$PAD_SSH:ci-mps-probe"
ssh -t "$PAD_SSH" 'sudo /usr/bin/install -o root -g wheel -m 0755 "$HOME/ci-mps-probe" /private/var/tmp/cx-ci-mps-probe-1217'
# Before GUI login, at the login window
ssh -t "$PAD_SSH" 'sudo /private/var/tmp/cx-ci-mps-probe-1217 --all'
```

After GUI login, run the installed path as the logged-in user from Terminal,
then repeat as root. A normal SSH shell is another audit session.

```sh
/private/var/tmp/cx-ci-mps-probe-1217 --all
sudo /private/var/tmp/cx-ci-mps-probe-1217 --all
```

For the pre-login bootstrap, run these from the tablet SSH shell while the login
window is showing. If there is more than one `loginwindow`, use the PID for the
console instance as identified by `ps` and `launchctl procinfo`.

```sh
pgrep -x loginwindow
loginwindow_pid=PID_FROM_PGREP
sudo launchctl procinfo "$loginwindow_pid"
sudo launchctl bsexec "$loginwindow_pid" /private/var/tmp/cx-ci-mps-probe-1217 --all
```

For a logged-in GUI session, `asuser` enters the user's bootstrap and audit
session. The inner `sudo` sets the effective user.

```sh
gui_uid=$(stat -f %u /dev/console)
sudo launchctl asuser "$gui_uid" sudo -u "#$gui_uid" /private/var/tmp/cx-ci-mps-probe-1217 --all
```

Compare the probe's `euid` and `asid` to the target context. The probe has its
own executable identity, entitlements, environment, and sandbox policy.
If NAM is absent, expect `nam_loaded=0`, `direct_loaded=0`, and either
`device=none` or another device class. A loaded bundle can still decline device
creation. Check the default device class and its image even when the loaded
image flag is 1.

## Device discovery

IOGPU discovers the accelerator's `MetalPluginName` and initializes the NAM
bundle's principal class. See [NativeAdrenoMetalPlugin.mm:2](../../c179/adapter/NativeAdrenoMetalPlugin.mm#L2)
and [stage.py:1323](../../../userland/stage.py#L1323). The installed Pure bundle
calls `native_bridge_metal_open_direct` from
[plugin-installed.patch:250](../../c179/direct/plugin-installed.patch#L250).
Discovery is available to normal and root clients that can see/open the
accelerator and load the bundle. The source has no login-window session gate.
S52's actual selection in the failing login-window agent is unknown. The
host harness's `DYLD_INSERT_LIBRARIES` interposer is specific to the harness.

## createCGImage and IOSurface cases (added 12-17)

`--ci` also runs `ci-cgimage-64`, `ci-cgimage-1024` and `ci-cgimage-1024-rgbah`: the blur rendered through
`CIContext createCGImage:fromRect:`, the path in the iconservicesagent crash (render_intermediate_node with IOSurface
intermediates -> CIBlurProcessor -> MPS "source may not be nil"). `--iosurface` (also in `--all`) creates IOSurface-backed
textures (RGBA8Unorm, BGRA8Unorm, RGBA16Float; 64 and 1024 square; usage Read, Read|Write, Read|Write|RenderTarget;
shared and managed) and prints every nil with its inputs, then `iosurface textures made=N nil=M`.

## CI wrap cases (added 12-17, after the pad2 reproduction)

`--iosurface` (and `--all`) also runs: `cvmtc` (CVMetalTextureCacheCreate + CreateTextureFromImage over IOSurface-backed
BGRA8 and RGBAHalf pixel buffers, every CVReturn printed); `ci-processor-cgimage` / `ci-processor-texture` (a probe
CIImageProcessorKernel with no MPS: prints the input/output metalTexture, class, pixel format, usage, storage and IOSurface
CI hands it; when a metalTexture is NIL it dumps the IOSurface (id, size, bytes per row, alloc size, fourcc) and re-wraps it
with newTextureWithDescriptor:iosurface:plane: to show whether our device refuses it); `ci-blur-texture` (CIGaussianBlur
rendered into an explicit private MTLTexture). `ci-pitch-preflight` also creates the 72px/1032px RGBA16Float
blur-expanded surfaces with 576/8256-byte rows, prints both device IOSurface alignment answers and CI's modulo result,
and independently checks that Direct can wrap each surface. On the Mac (Apple GPU) CI passes a 256x256 IOSurface-backed RGBA16Float
texture (format 115, usage 0x7, shared) to the kernel.

`--formats` (v3): one- and two-channel formats (R8Unorm, RG8Unorm, R16Float, RG16Float, A8Unorm): private, shared and
IOSurface-backed textures with three views each (same format, a same-size reinterpretation, an R-broadcast swizzle), then one
child per format for CIGaussianBlur (CIImage from a texture of that format, rendered through CIRenderDestination without
color matching) and for a direct MPSImageGaussianBlur. A child that aborts names its format. On the host (Apple GPU) every
case passes.

## Process-local NAM bundle redirect

`build.sh OUTPUT [REDIRECT_DYLIB]` also builds an ad-hoc-signed
`OUTPUT.redirect.dylib` by default. IOGPU 27.3's accelerator-plugin path uses
`+[NSBundle bundleWithPath:]` followed by `principalClass` (the decoded IOGPU
imports `_objc_msgSend$bundleWithPath:` at `0x1940ea800` and
`_objc_msgSend$principalClass` at `0x1940ec6e0`). The redirect swizzles only
that class method and only in a process with both variables below. The requested
basename must equal the replacement bundle's basename, so an ABI-6 candidate
redirects `NativeAdrenoMetal6.bundle` (not the ABI-5 prefix):

```sh
DYLD_INSERT_LIBRARIES="$PWD/ci-mps-probe.redirect.dylib" \
PIANO_NAM_REDIRECT_BUNDLE="$PWD/NativeAdrenoMetal.bundle" \
./ci-mps-probe --redirect-check

DYLD_INSERT_LIBRARIES="$PWD/ci-mps-probe.redirect.dylib" \
PIANO_NAM_REDIRECT_BUNDLE="$PWD/NativeAdrenoMetal.bundle" \
PIANO_DIRECT_TRACE_SELECTORS=1 ./ci-mps-probe --all
```

No installed file is changed. The probe has no hardened runtime or
entitlements. Its `image` and `device ... image=` lines must name the redirect
bundle, not `/System/Library/Extensions`, before any pass/fail result counts.
