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
  parameters in force, so a replay starts exactly where the emulator was. Since 2026-12-13 also the once-a-line bus hold (`rsv[0]`
  its phase at the first instruction, `rsv[1]` W | mask << 8 | close << 20 | 1 << 31) and the cache-off prefetch queue (address,
  length, bus-free time and word times, relative to the first instruction; header 1,328 bytes, was 1,300). Older headers still load.
- Since 2026-12-29 the header (1,344 bytes) also has the end of the last posted store, the last DRAM cycle (relative) and the state and size of the
  taken-branch clock (`v810_fit_busy`): what a replay's cache-off fetch needs. Older headers still load.
- Without a file: `pcfx-headless-prof --elf GAME.elf --profile-top 20 --profile-range 20-59` adds the same records up by address while running
  (`v810kt_count_start()`), so whole runs can be profiled; `--profile-csv` writes v810sim's columns. The totals equal v810sim's of the same window.
- Format: `mednafen/hw_cpu/v810/v810_ktrace.c`. The v2 additions only record (under `V810_PROFILE`; the other build compiles with
  them as empty macros). Not yet re-checked against an older build byte for byte: do that before relying on a profile's timing
  against the non-profile build.
- The replay (`v810sim`) reproduces the trace's clock exactly on roam fields 3000..3007 (2,866,482 clk; 2026-12-13), and its
  cache-off fetch model matches all 309,993 cache-off instructions of a RAM test disc. Its fetch and load-address waits are the trace's and the writer model's, checked exact. Emulator
  model only, not retail hardware timing.
