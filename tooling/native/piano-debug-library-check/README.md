# piano-debug-library-check: do shaders with debug information draw

```sh
bash debug-library-check.sh pad2     # or pad1; `here` runs the same on this Mac
```

One small Metal source, built three ways: without debug information, with variables (`metal -g`), and with lines and the source
(`-gline-tables-only -frecord-sources`), as some applications ship their shaders. Each build draws a shape with four samples,
resolves it with a kernel and composites it; the three pictures are compared byte for byte. A good run ends in
`PASS debug-library`.

With a driver older than W-574 `plain` passes, and the other two fail at the first pipeline with an error about metadata
(`llvm.dbg.cu` or `llvm.module.flags`).
