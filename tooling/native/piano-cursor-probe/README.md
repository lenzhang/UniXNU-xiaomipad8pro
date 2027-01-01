# piano-cursor-probe

`cursorprobe` prints the read-only answers that decide the hardware-cursor path of the NativeGopDisplay panel on macOS 27.
It is the tablet read-back of the `IOMFBSupportsGPLite` change (`package/NativeGopDisplay/NativeGopDisplay.cpp`,
`createDisplayAttributes`; docs/drivers/native-gop-display.md, "Layer contract and the cursor layer").

```sh
bash tooling/native/piano-cursor-probe/build.sh /tmp/cursorprobe   # on the Mac: arm64e, the host's SDK
/tmp/cursorprobe                                                    # on the tablet: no arguments, root not required
```

It prints, and changes nothing (no window, no setting, no user client):

- **MobileGestalt** `IsVirtualDevice`: the branch the `AppleDisplay` constructor takes. Real silicon reads `IOMFBSupportsGPLite`
  (the published key); a virtual device reads `CursorPlane` instead. `ChipID` and the two SCL-cursor gates follow it; the panel
  fails those by design, and that is expected (its cursor is not the SCL path).
- **provider**: `IOMFBSupportsGPLite`, `IOMFBRGBSupportsCursorOnSCLregionKey` and `IOMFBNumLayers` as the registry holds them.
  On the fix image the built-in panel shows `IOMFBSupportsGPLite: Yes` with `MaxNumLayers = 2`.
- **SkyLight**: this process's copy of the cursor state (`SLSHardwareCursorActive`, `SLCursorIsDrawnInFramebuffer`) and whether
  it has a WindowServer connection. Without one the two are the library's defaults, not the display's state.

The AppleDisplay cursor mode itself is WindowServer's own memory and is not reachable from another process. Its evidence is the
driver's log: `sudo dmesg | grep -E 'layer policy|swap layers 0x2|layer 1:|cursor: surface'`, then `plane_moves` rising in the
`flip mode:` lines while the pointer moves.

## dragprobe

`build.sh --drag /tmp/dragprobe` builds the second tool. `dragprobe [SECONDS]` prints the left button and the pointer's place, one line per
change, with the time; it makes no event and needs no permission, but has to run in the desktop's session. It is the read-back of the
three-finger drag's end (docs/drivers/keyboard.md §6a, "After a three-finger drag").
