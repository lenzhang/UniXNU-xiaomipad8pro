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

### PAS completes and ready times out

The piano boot DT and the SM8750 Linux DTSI list CDSP SMP2P items `<94 432>`
in **inbound, outbound** order from the APPS host's perspective. The CDSP
firmware writes `slave-kernel` to item 94 and reads `master-kernel` from
item 432. The step3.6.1 driver uses the inverse directions in the APPS/CDSP
private SMEM partition (PIDs 0 and 5). It publishes item 94 and then waits on
item 432, which the host itself should have published. This accounts for the
item-discovery timeout at step 18. The DSP writes its initial failure-reason
text to separate global item 601 before the SMP2P handshake.

The analysis selects a single correction to the CDSP item directions.
The corrected handshake still needs silicon qualification.

The boot DT has consecutive `no-map` carveouts for the PAS 18 image
(`0x9d200000 + 0x1900000`) and PAS 0x25 DTB (`0x9eb00000 + 0x80000`).
The CDSP node also references the `0x82600000 + 0x100000` global-sync region.
PianoCdsp uses these exact reservations and gates GLINK and FastRPC on
SMP2P readiness.
