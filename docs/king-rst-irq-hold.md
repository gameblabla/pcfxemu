# KING SCSI bus-reset interrupt is held while RST is asserted

**Default on**; `PCFX_KING_RST_IRQ_HOLD=0` restores the old edge-only latch.

## What the console does

C6272 §3.3.3 lists a SCSI bus reset ("SCSIバスリセット時") as a cause of the SCSI block interrupt
(SCSIBK.I, KING status bit 0x4000), cleared by a dummy read of REG.7. Following the NCR 5380 the
SCSI block is modelled on, the read clears the request only once RST has been let go: while the
program still drives RST (REG.1 bit 7), the request is raised again at once.

## The evidence

The Virgin Angel PC-FX port, `make DIAG=1` disc, on a real console (2026-12-20): the boot stops
on its fourth block, blue, "about to call eris_cd_reset()". The display and field interrupt were
already running (white, yellow, green), and no drive LED came on. `eris_scsi_reset` (libpcfx
scsi.S) writes REG.1 = 0x80 1024 times and then 0. The port's KING interrupt was unmasked, so the
first write raised SCSIBK.I. Its handler read REG.7 and returned, and the interrupt was taken
again before the next instruction, so the release write was never reached and the drive stayed
in reset.

The emulator before this change latched SCSIBK.I only on the RST edge and the REG.7 read cleared
it. The handler ran once, and the disc went on to its menu.

## The model

`king.c`, the REG.7 read: `CDInterrupt = king_rst_irq_hold && SCSICD_GetRST()`. The rising edge
still sets it as before. With the knob on, the Virgin Angel diagnostic disc shows exactly the
console's four blocks. The BIOS and all of `tests/official_games_test.py` (13 checks) still pass.

## For programs

Reset the SCSI bus with the KING interrupt masked (`irq_disable()` around `eris_cd_reset()`, or
call it before the interrupts are enabled, as the toolkit examples do). Then read REG.7 once
after the release.
