# PC-FX CD drive MCU (uPD78C10): CPU core and LLE status

The PC-FX CD drive runs its own microcontroller. The firmware is a 32 KB EPROM
(27C256, Rev A and Rev B; see `Microcontroller/` in the PCFX_SCSI_Research
folder). Its findings are in `DRIVE_MCU_FINDINGS.md` there.

## What is in the tree

| File | What it is |
|---|---|
| `mednafen/cdrom/upd7810.h`, `upd7810.c` | uPD7810 / uPD78C10 CPU core in GNU C. The peripheral code (ports, interrupts, serial, timers, A/D) is a hand port of MAME's `upd7810.cpp` (7810 family). |
| `mednafen/cdrom/upd7810_ops.inc`, `upd7810_tables.inc` | Opcode functions and the opcode tables. **Generated** by `tools/gen_upd7810.py` from MAME's `upd7810_opcodes.cpp` and `upd7810_table.cpp`. Do not edit by hand. |
| `tools/gen_upd7810.py` | The generator. `python3 tools/gen_upd7810.py <mame>/src/devices/cpu/upd7810 mednafen/cdrom` |
| `tests/upd7810_firmware_test.c` | Runs the firmware image on the bare core and checks the boot sequence. |
| `tests/upd7810_handler_probe.c` | Runs one command handler of the firmware with a chosen CDB and state, and reports how it ends (GOOD, or the error sub-code and sense). Used for the HLE answers in "HLE changes made from the firmware". |

MAME's upd7810 code is BSD-3-Clause (copyright Juergen Buchmueller and the MAME
team). The generated files keep the license header. The generator keeps only the
7810-family opcodes (985 of MAME's 1009 functions); the 7801, 7807, 78C05 and
78C06 variants are not included.

The core keeps MAME's register and flag semantics. Two C-level choices differ
from MAME:

- The context pointer is `cpu`, not `m`, because MAME's opcode bodies use a
  local called `m`.
- Callbacks replace MAME's devcb objects: `upd7810_host_t` carries the external
  bus read/write, port in/out, serial and timer pins, and the A/D inputs.

Internal RAM (`FF00h`-`FFFFh`) overlays the external bus while `MM` bit 3 is set.
MAME does this through its `ram_view`, and the generator maps `MOV MM,A` onto it.

## Verified

- Builds with no warnings under the headless build (`make -f Makefile.headless`).
- `tests/upd7810_firmware_test.c` passes on Rev A and Rev B. The boot sequence
  matches the findings: `MM` is `0Fh`, the internal RAM and SRAM clears run, and
  the program reaches its main loop at `0A00h`.

## Not done: the LLE bridge

The core runs the firmware, but nothing connects it to the emulator's SCSI path
yet. `scsicd.c` is still the HLE. The firmware's hardware interface is mapped only
in part:

- **`A080`–`A08F` (gate array IC402, the host bus side).** `A08B` is the data
  register. `A08C` bit 5 is the "byte pending from host" handshake (tested at
  `4733` and `48C5`). `A088` is read after the data phase. `A089`, `A08D`, `A08E`
  and `A08F` are control bits set through `4062` and `4071`. The `A080`/`A081`,
  `A082`/`A083` and `A086`/`A087` pairs hold 16-bit counts and addresses.
- **`8000`–`9FFF`.** `900B` gets the bus phase code (`DE` at selection). `900E`,
  `900F` and `9011` are set at boot. The `9000` window is not plain RAM: `67BB`
  reads a latched parallel bus through `PA` (`PA` bit 3 is `inrst_n`). So `9003`
  is an event register for the mechanism ICs, and `41F1` waits for its bit 6.
- **`A/D` inputs.** `AN4`-`AN7` are the lid switch, the sled end switch and two
  unused inputs (`28C2` loop, `C460`-`C463`).
- **Serial port.** The sync serial port talks to the DSP and SSP (`CALT 86`,
  `2E4A`). The listing's pin names (`SQSO`/`SQCK`, on `PC0`/`PC2`) are the
  original author's assumption, not checked against hardware.
- **Interrupts.** The `INT1/INT2_n` vector (`0010`) goes to `018F`, which jumps to
  `62B8` when INT2 is unmasked. `62B8` reads the `9003` event register and dispatches
  on its bits (bit 0 → `C4D3` bit 5 and `41F1`, bit 2 → `63A6`, bit 4 → `62FA`). So
  INT2 is a mechanism-event path. Nothing in that handler is shown to be the SCSI
  selection. The earlier note "INT2 is the selection event from the gate array (`PC3`)"
  was taken from a listing comment and is not verified. `INT1` is the subcode block
  sync. `INTT` is the timer tick. The selection path is still unidentified: `C4DC`
  bit 1 gates `CALL 4704` at `0A42`, and it is set only at `58BD`, in the
  command-completion routine, not by an interrupt.

Experiment (`lle.c`, not in the tree): a TEST UNIT READY was driven through a
minimal gate-array model with a selection pulse. The firmware handled `INT2`
(the `41F1` acknowledge path with `9003` bit 6 held high), returned to its
service loop, and did not enter the command phase (`4704`). The `9003` event bit
was swept over `01`, `02`, `04`, `08`, `10`, `20` and `80`, and the result was the
same for all of them. What is missing is the gate array's selection semantics and
the flag that gates `CALL 4704` (`C4DC` bit 1, checked at `0A42`).

Next steps, in order:

1. Pin down the selection and command-phase handshake on `A08C`/`A08B`/`A089`, and
   what sets `C4DC` bit 1. Check each step against the firmware code, not against
   the existing comments, some of which are wrong. The bus side is now decoded in
   `Microcontroller/BOOT_BUS_TRANSCRIPT.md` (from the DSLogic boot capture, with
   `tools/scsi_bus_decode.py`). It gives the real selection timing, the CDBs and
   the replies, to test the bridge against.
2. Model `9000`-`900F` as the mechanism interface. Start with the values the
   firmware needs to report "disc present, spindle locked, sled home".
3. Connect the gate array to `scsicd.c`'s bus signals (`SCSICD_Set*`/`Get*`),
   behind an option (for example `PCFX_DRIVE_MCU=<firmware>`), so the HLE stays
   the default until the LLE path passes the existing tests.

## Bring-up findings (2026-12-01)

`tests/upd7810_bringup_trace.c` runs the Rev A image on the bare core with a
guessed bus (options in its header). What the firmware needs, traced from the
code and checked by the runs:

- **Board ID.** `41C1` reads AN0-AN3 and stores `C4D0 = B ^ 0Fh`. With AN0, AN2
  and AN3 high and AN1 low (the PC-FX pull-ups, per the comment at `41C1`), the
  ID is 2 (`C4CC`). `C4D0` bit 3 must then be clear for the command section.
- **Command gate.** `0A03` needs `C4DF` bit 6 set, and `0A08` needs `C4D0`
  bit 3 clear. Both hold after init. The command section then reaches
  `0A32`, which calls the tick `CALT 90h` (`12CC`). In mode 0 that tick ends in
  `JMP 0A00` through `12C6`, so `0A3C`-`0A63` (the `0A42` gate and the `4704`
  CDB receive) is not reached in the runs so far.
- **Mode machine.** The tick dispatches on the mode byte `C40E` through the
  table at `1FCC`. Mode 0 goes to `1FF3`: if `C403 != 1` it runs `CALT 9Ah`
  (`12C6`, the restart). `C403` is written only inside the mode handlers, so
  mode 0 does not leave by itself. Only `CALT 8Eh` (`2578`: `C40E = A`,
  `C403 = 1`) releases it.
- **What calls `CALT 8Eh`.** The servo routines at `0494`-`051A`, and the mode
  handlers. With AN4-AN7 low (the default) none of them run. With AN4-AN7 high
  (`80h`, `FFh` or `40h`) `2578` runs and the firmware walks the spin-up steps:
  `C40E` = 02, 00, 06, 04 and `C402` = 0-4. Within 100 M machine cycles it falls
  back to mode 0 and restarts. In 300 M cycles it never reaches `0A42`.
- **Init ack.** `41F1` waits for `9003` bit 6 (the ACK). With bit 6 clear the
  firmware stalls there. Bit 6 set is needed, and nothing else in `9003` was
  tested as a gate.
- **Interrupts.** INTT (`0008` → `018A`, which only sets `C40D` bit 7) runs about
  1,600 times per 30 M cycles. INT2 is masked during init (`41F1` sets `MKL` bit
  4 at `420E`) and is unmasked only at `4256` (reached from `59B9` → `4218`) and
  at `0BF9`. An INT2 pulse therefore has no effect in mode 0.

So the blocker is the servo side: which `9003` bits and AN4-AN7 levels the
spindle, focus and sled report, and in what order. None of that is in the SCSI
capture. The next step is a mechanism model (`9000`-`900F` and `A080`-`A08F`
answers) chosen by trying what lets the firmware pass `2578` and reach `0A42`,
then checking each answer against the code that reads it.

## HLE changes made from the firmware

- **WRITE BUFFER (3Bh) and READ BUFFER (3Ch)** are in the command table now. Both
  go to `DoNEC_BUFFERCMD`, which checks the CDB the way the firmware's shared
  handler does (`4DF4`): byte 1 must be `01h`, byte 2 `00h`, byte 9 `00h`, or the
  command gets INVALID PARAMETER. A well-formed CDB still gets INVALID COMMAND,
  because the firmware's data phase for these commands has not been traced. The
  LLE path is the way to settle that.
- **EJECT (DCh) and PREVENT/ALLOW (1Eh).** The findings said the HLE ejects on
  DCh. It does not. `DoNEC_EJECT` and `DoPREVENTALLOWREMOVAL` already return
  ILLEGAL REQUEST with INVALID REQUEST IN CDB (27h). That matches the firmware,
  where both opcodes jump to `61E4` at `6F85`. The EJECT routine after `6F85` is
  dead code. The findings document has been corrected.
- **RESERVE (16h) and RELEASE (17h)** are GOOD in the HLE. Probed on the firmware
  (`tests/upd7810_handler_probe.c`, handlers `6DF8` and `6E0C`): the only error is
  INITIATOR'S ID UNDEFINED (2Fh), and it comes when the initiator ID taken from the
  selection (`C4CB`) equals the drive's own ID (`C4CC`). The PC-FX console is the only
  initiator, so that does not arise here. The reservation byte (`C4CF`) only matters
  to a second initiator and is not kept.
- **VERIFY (2Fh and AFh)** is GOOD when the transfer length is 0 (probed, 10- and
  12-byte forms; the handler is `5199`). With a length above 0 the firmware runs a
  capacity check and answers END OF VOLUME (25h) when there is no capacity (probed
  with no disc). The HLE uses READ's limit for that check. The firmware's exact
  comparison was not traced. No disc data is read.
- **SEND DIAGNOSTIC (1Dh) is GOOD in the HLE** (SELF=1 and SELF=0, no data phase).
  The firmware's handler (`6FC2`) runs a mechanism self-test through the `9003`
  window and the PA handshake (`6FE2`, `672D`). With the `9xxx` answers held
  constant the probe does not finish, so the firmware's own result is not known.
  The HLE assumes a healthy drive passes, as NEC SCSICMD_E 1-14 describes, and
  reports no self-test failure. Until the mechanism model exists this is an
  assumption, not a measured answer.
