# V810 cycle trace (`V810_KTRACE_OUT`)

Profiler builds (`make -f Makefile.headless PROFILE=1 PRGNAME=pcfx-headless-prof`) can write every instruction of a window of
fields with the cycles the emulator charged it, for offline replay by `tools/v810sim` in the PC-FX toolkit (pcfx_toolchain).

```sh
V810_KTRACE_OUT=roam.kt V810_KTRACE_FROM=3000 V810_KTRACE_FIELDS=4 \
    ./pcfx-headless-prof --pcfx --frames 3005 --pad SELECT roam.cue
```

- `V810_KTRACE_FROM` (default 0): the first field traced; `V810_KTRACE_FIELDS` (default 10): how many. About 2.7 MB a field.
- Per instruction: pc, opcode index, cycles, and the parts of them that depend on machine state: cache refill, cache-off fetch,
  the 4n+2 branch-target clock, the flag-use stall. Per data access (the CPU's memory and port handlers are wrapped): offset in
  the instruction, cost, and the KING I/O-bus waits (posted-write queue, KRAM latch: the bus cycle's start, length and the
  latch's hold), the per-line I/O hold, reads behind queued writes (`PCFX_IODRAIN`), RAM loads behind an I/O write
  (`PCFXEMU_FIT_LDWIN`), the DRAM page change and the DRAM write queue. CHCW cache clears are recorded too.
- The header has the start state (icache tags, the open DRAM page, the cache-off fetch word, KING's bus state) and the fit
  parameters in force, so a replay starts exactly where the emulator was.
- Format: `mednafen/hw_cpu/v810/v810_ktrace.c`. Nothing in it changes emulated timing: with and without `V810_KTRACE_OUT` the
  RAM dump, the screenshot and the profile of a 2500-field roam run are byte-identical to the build before it (2026-12-11).
- The replay (`v810sim`) reproduces the trace's cycles exactly (checked on roam, kos, battle, the xb demo with program loads,
  the game menu, the BIOS boot from power-on with cache-off code). Emulator model only, not retail hardware timing.
