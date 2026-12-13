# V810 cycle trace (`V810_KTRACE_OUT`)

Profiler builds (`make -f Makefile.headless PROFILE=1 PRGNAME=pcfx-headless-prof`) can write every instruction of a window of
fields with the cycles the emulator charged it, for offline replay by `tools/v810sim` in the PC-FX toolkit (pcfx_toolchain).

```sh
V810_KTRACE_OUT=roam.kt V810_KTRACE_FROM=3000 V810_KTRACE_FIELDS=4 \
    ./pcfx-headless-prof --pcfx --frames 3005 --pad SELECT roam.cue
```

- `V810_KTRACE_FROM` (default 0): the first field traced; `V810_KTRACE_FIELDS` (default 10): how many. About 5 MB a field (format v2).
- Per instruction: pc, opcode index, cycles, and the parts of them that depend on machine state: cache refill, cache-off fetch,
  the 4n+2 branch-target clock, the flag-use stall, and (v2) the load-address wait (AGEN: a load or store waiting for its base
  register, `v810_oploop.inc` V810_AGEN_WAIT) with the base register it read, and the register the instruction wrote (the replay
  rebuilds the wait from these; the writer timing is 3 clk after an ALU writer, 4 after a load). A cache hit on a word still
  arriving (the 4-word fill burst) counts as fetch. Per data access (the CPU's memory and port handlers are wrapped): offset in
  the instruction, cost, and the KING I/O-bus waits (posted-write queue, KRAM latch: the bus cycle's start, length and the
  latch's hold), the per-line I/O hold, reads behind queued writes (`PCFX_IODRAIN`), RAM loads behind an I/O write
  (`PCFXEMU_FIT_LDWIN`), the DRAM page change and the DRAM write queue. CHCW cache clears are recorded too.
- Format v2 (2026-12-13): the instruction record grew to 24 bytes (`u16` fetch / cache-off / flag / branch-target / load-address
  clk, `i8` base and written register). Format v1 files are refused by `v810sim` (`not a V8KT v2 trace`).
- The header has the start state (icache tags, the open DRAM page, the cache-off fetch word, KING's bus state) and the fit
  parameters in force, so a replay starts exactly where the emulator was.
- Format: `mednafen/hw_cpu/v810/v810_ktrace.c`. The v2 additions only record (under `V810_PROFILE`; the other build compiles with
  them as empty macros). Not yet re-checked against an older build byte for byte: do that before relying on a profile's timing
  against the non-profile build.
- The replay (`v810sim`) reproduces the trace's clock to within the KING-bus residue on roam fields 3000..3007 (4 KING writes,
  20 clk of 2.87 M; 2026-12-13). Its fetch and load-address waits are the trace's and the writer model's, checked exact. Emulator
  model only, not retail hardware timing.
