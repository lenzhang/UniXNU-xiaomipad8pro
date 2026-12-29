# ArmCpu patch provenance

- ArmCpu `16040839b17e55e01ab1ec0c2b0f73f431fd472b` (BSD-2-Clause-Patent). Patch 0001 adapts the pinned registration path and preserves the source header.
- Linux `linux-sm8750-piano@51d28211803b`, `sm8750.dtsi` CPU, MDSS, GIC, PCIe0 and UFS nodes supply the affinities and interrupts. The GICv3 irqchip driver provides the reference order for fixed routing. The port uses ArmCpu's existing masked registration sequence.
- `0008-self-ipi-default-on.patch` restores the boot self-IPI default of ArmCpu `b83b1ac2` (the installed June source: on, `armcpu-self-ipi=0` disables), which `16040839` ships off.
- `0009-timer-stats-mach-timebase.patch` is a local correction to 0006. The 50, 200 and 1000 µs boundaries and maximum lateness use Mach ticks because both the deadline and the sample are in that domain. The raw counter can run at a different frequency.
- `0010-irq-drain-record.patch` adds the last INTID of the longest interrupt drain beside `armcpu_irq_long_drains` and `armcpu_irq_drain_most`, and prints the three as the last line of `machdep.armcpu_timer_stats`.
- `0011-spi-storm-guard.patch` follows [UniXNU/ArmCpu](https://github.com/UniXNU/ArmCpu) `3c8744f` (BSD-2-Clause-Patent); what it takes and what is local is in [NOTICE-idle.md](NOTICE-idle.md).
- `0012-irq-line-counters.patch` is local: the counts of every core and line (`armcpu_irq_lines_format`, k27 0178) and the storm count at the end of `machdep.armcpu_timer_stats`.
- `0013-spi-slots-for-virtual-machines.patch` is local: 36 handler slots instead of 24, and a 64-bit word per INTID for them. The drivers fill the 24; PianoGunyah (`package/PianoGunyah`) attaches two lines of the resource manager and one for each vCPU, up to eight.
