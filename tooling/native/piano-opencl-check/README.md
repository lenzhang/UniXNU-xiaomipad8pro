# piano-opencl-check: does OpenCL compute the right numbers

```sh
bash opencl-check.sh pad2     # or pad1; `here` runs the same on this Mac
```

Four programs, built on the tablet by Apple's own OpenCL: a buffer kernel (also with an offset), an image kernel that reads one
image and writes another, a barrier with local memory as an argument, and the same with a local variable. Every number is compared
with the processor's. A good run ends in `PASS opencl` with five `PASS` lines and `wrong=0` in each.

The `driver` line names the Metal driver in use and its UUID. A driver older than W-549 gives `clBuildProgram -11` and
`module 'monolithic_metal' requires feature 'metal'` in every case.
