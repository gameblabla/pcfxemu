# A drive that hangs in its reply to READ SUB Q

`PCFX_CD_SUBQ_HANG=command|data|status` makes the first DDh (READ SUB Q) after the end of the
audio never finish: the drive keeps BSY and raises REQ no more. The bus stays in COMMAND, half
way through DATA IN, or in STATUS. Only a bus reset (RST) ends it. It happens once per run and is off by default.

## Why

pcfxengine on a console, with a disc of Dracula X (2026-12-27): the picture stays black after
the title. The sound that Run started stops 4.73 s later, and the drive light is off.
The emulator never showed this, because its drive always finishes a reply.

With `data` or `status`, the same program goes black here too, and that sound stops after
4.70 s: the program waits for the drive at its next audio command and never resets the bus.
With `command` it comes back after ten seconds.

## What is not known

This is fault injection, not a model of the cause. The recording shows that the program stopped at that
command. It does not show the bus, so neither the phase nor the reason for the hang is measured.
The commented firmware (0EA7) waits for a fresh Q frame before it replies to DDh, and that wait
looks bounded. A logic analyzer on the bus, or a program that shows REG.602 when it gives up, would tell.
