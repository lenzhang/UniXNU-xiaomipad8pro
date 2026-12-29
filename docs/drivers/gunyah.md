# Virtual machines: PianoGunyah and piano-vm

Gunyah holds EL2 on this tablet, so Apple's Hypervisor.framework cannot work here. Gunyah's resource manager (RM) creates machines for
the system at EL1 instead, as it does under Android and Ubuntu. `piano-vm` runs one arm64 Linux guest with it:

    sudo piano-vm -m 2048 -c 4 Image disk.img

Port of yzddmr6/onepluspad-2pro-macos pull request 858 ([origin](../../package/PianoGunyah/UPSTREAM)). Built and host-tested;
**it has not run on this tablet yet** (below).

## Parts

- **Boot.** The capabilities and interrupts of the RM's message queues are only in the live device tree that the firmware hands over
  (`/hypervisor`, compatible `gunyah-resource-manager`; the capabilities differ from boot to boot). DarwinBoot copies the 40 bytes into
  `/chosen/gunyah-resource-manager` ([0016](../../firmware/patches/darwinboot/0016-DarwinBoot-gunyah-resource-manager-queues.patch),
  `em_find_gunyah_rm`). The property is a slot of fixed size and stays zero without such a node.
- **The driver, [PianoGunyah](../../package/PianoGunyah/PianoGunyah.cpp).** Its user client is open to root only, one machine per
  connection. There is no boot argument: without the queues there is no service and nothing is attached. `start()` does not wait for the
  RM's first answer, the service appears after it.
- **Interrupts.** The RM's two queues and every vCPU have a line of their own. ArmCpu had 24 handler slots, which the drivers fill;
  [0013](../../patches/armcpu/0013-spi-slots-for-virtual-machines.patch) makes them 36. The kernel must have it.
- **The tool, [piano-vm](../../tooling/native/piano-vm/piano-vm.c).** Each vCPU is a thread inside `VCPU_RUN`, scheduled by XNU like any
  other. It gives the guest a console, a disk and a network over virtio-mmio. The network is the system's vmnet, which needs Apple's
  `IOUserEthernet` in the kernel collection ([kc-keep.txt](../../tooling/kc/kc-keep.txt)).

## Memory

The guest's memory is contiguous physical blocks, 2 MiB where possible and down to 64 KiB, wired, and lent with `MEM_LEND`. While it is
lent the host may not touch it, and it has no kernel address. Guest and host share only one region of 4 MiB, through which all virtio data
goes (`restricted-dma-pool`); the driver keeps one from its start on. All machines together take at most half of memory.

When the connection closes, also because the process was killed, the driver

1. wakes the vCPU threads and waits until none is inside the hypervisor,
2. stops the machine and waits for its end, then masks the vCPUs' lines,
3. resets it and waits until the RM says so,
4. reclaims both regions and gives the VMID back,
5. frees the pages of each region **only if the RM returned it**. What it did not return, or may still hold because a reply was lost,
   stays wired and counted for good, with a line in the log.

Each RM request has a five-second deadline covering both the transmit queue and the reply. The exit and reset notifications each have
the same limit. If the RM refuses a stop, the machine may already be exiting, so the driver still waits for its exit notification.
After a timeout the driver returns an error and sends no further requests for that machine. Any region whose return was unconfirmed
stays wired, including a lend or share that timed out before the RM supplied a handle.
If a vCPU is still inside the hypervisor five seconds after the driver wakes it, close returns a timeout and the last vCPU to leave
performs local cleanup. The client stays alive until then.

## Sleep and idle

The lines are masked for the system's sleep, so a guest does not wake the tablet; it stands still and goes on afterwards. While a vCPU
runs, and for 10 ms after the last one waits, idle CPUs go no deeper than WFI.

ArmCpu sends every external interrupt to the boot CPU. The origin also moves a vCPU's line to the CPU its thread waits on; that needs
`armcpu_spi_distribute`, which our ArmCpu does not have, and is left out. It costs speed, not function.

## Tests

- `tooling/k27/build-native-piano-gunyah.sh`: the driver's own sources against a model of the hypervisor and the RM in which every physical
  page has an owner. A page that is freed or written while the guest owns it ends the test. 20 machines run and stopped, 20 killed with
  their vCPUs inside, each request of a machine's life refused, lost and unsent, each allocation failed, sleep, fragmentation, a region
  that is still mapped, malformed resource replies, a stalled transmit queue, silent requests and missing exit or reset notifications.
  `package/PianoGunyah/tests/run.sh OUT NAME` runs one.
- `tooling/native/piano-vm/tests/run.sh OUT`: the devices against a hostile guest.
- `tests/bootram/test_dynamic_memory.py`: the queues' way into `/chosen`.

## On the tablet

Needs a kernel with ArmCpu 0013, a kernel collection with PianoGunyah and `IOUserEthernet`, a firmware with DarwinBoot 0016, and
`piano-vm` in a trust cache. The userland stage installs it as unit `piano-vm` at `/usr/local/bin/piano-vm`, with its CDHash in
the boot's trust cache.

1. `ioreg -c PianoGunyah` shows the service, and the log has `PianoGunyah: the RM answers`. `sysctl machdep.armcpu_irq_lines` lists 992
   and 993.
2. `tooling/native/piano-vm/guest/build.sh OUT` (Docker, on a computer) makes `Image` and `root.img`.
3. As root, with `piano-vm` beside it: `device.sh life Image root.img 20`, then `device.sh kill Image root.img 20`. Each run prints free and
   wired memory before and after: wired must come back to where it was.
4. Sleep and wake with a guest running; `ping` out of the guest; `device.sh bench Image root.img 1`.
