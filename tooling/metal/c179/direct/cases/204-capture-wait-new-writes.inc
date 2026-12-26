/* SPDX-License-Identifier: MIT */
// dm-204: a submit whose reader is not the display waits for every surface the command buffer writes (dm-197), also where
// an indirect command buffer's dispatch or draw writes it, or the encode of an extended-range texture's companion image.
// It uses dm-197's stopped worker, so dm204() is defined in 42-surface-wait-scheduled.inc.
