/* SPDX-License-Identifier: MIT */
// dm-196 (W-180): the kernel admits display holds from WindowServer alone and answers every other process NotPrivileged.
// A client sends one hold request, not one per submit, and commitAndWaitUntilSubmitted waits as before. Other refusals
// are asked again. It reuses dm42Fixture, so dm196() is defined in 42-surface-wait-scheduled.inc.
