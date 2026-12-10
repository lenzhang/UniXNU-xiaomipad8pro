# SM8750 CDSP and FastRPC

PianoCdsp loads the stock CDSP images at run time from the firmware partition.
The PAS 18 image lives at `0x9d200000` and its PAS 0x25 DTB at `0x9eb00000`.
PianoSensors and PianoAudio use the two camera carve-outs for ADSP buffers.
A build with `PIANO_DSP_MEMORY_CDSP_CARVEOUT=1` restores the original
ADSP layout and keeps PianoCdsp off to prevent overlapping ownership.

| RAM boot arguments | Mode |
|---|---|
| `piano-cdsp=0` or omitted | ADSP buffers use the new layout. CDSP stays off. |
| `piano-cdsp=1` | CDSP PAS and GLINK. Read `machdep.piano_cdsp_state`. |
| `piano-cdsp=1 piano-fastrpc=1 piano-fastrpc-selfpd=0` | CDSP and the FastRPC SMMU and DMA pool stages. |
| `piano-cdsp=1 piano-fastrpc=1` | FastRPC unsigned PD and user client. Read `machdep.piano_fastrpc_state`. |

Set `PIANO_CDSP_AB=1` when building a RAM image to get CDSP off and CDSP
on menu entries sharing the same kernel collection and Data seed. Use the
two 8-CPU entries for the comparison. The on entry selects the
`/chosen/piano-boot-args-cdsp` ADT tail. Both leave FastRPC disabled.

PianoA830 retains ownership of the host CX vote. PianoCdsp combines its MXC
request with the camera and video requests through the shared regulator helper.
It releases its MXC and NSP proxy requests at handover and sends a zero
bandwidth vote to CO0 on stop.

FastRPC uses compute-cb@1 with 32-bit physical DMA addresses. The VM provides
wired contiguous memory for the internal pool and for each client buffer.
If low DMA memory is unavailable, the relevant stage or allocation fails.
A request that loses its reply after being sent can still have DMA in flight.
FastRPC keeps those pages wired and stops serving user requests for that boot.
Wake restarts PianoCdsp. FastRPC currently requires a fresh boot after losing
the CDSP edge.

The user client offers selectors 0 through 6 for invoke, allocate, free, mmap,
munmap, set option and DSP info. DMA buffer handles belong to the opening
connection. The reverse file service reads the DSP shell and libraries at run
time. Vendor firmware and DSP binaries are outside the repository.

Host tests exercise the protocol and build paths. The B1 audio and sensor
regression boot, B2 PAS and GLINK, and B3 calculator round trip require a tablet.
