/* V810 cycle trace for offline replay (profiler builds only: -DV810_PROFILE, Makefile.headless PROFILE=1).
 *
 * V810_KTRACE_OUT=FILE turns it on; V810_KTRACE_FROM=F (default 0) and V810_KTRACE_FIELDS=N (default 10) pick the fields
 * (emulated frames) traced. Every instruction executed in that window is written with the cycles the emulator charged it
 * and the parts of those cycles a replay can recompute: instruction fetch (cache refill, cache-off fetch, the 4n+2 branch
 * target clock), the flag-use stall, and for each data access its offset in the instruction, its cost, and the waits of the
 * KING I/O bus (posted-write queue, the KRAM write latch, reads behind queued writes), the DRAM page change and the DRAM
 * write queue. tools/v810sim (pcfx_toolchain) replays the file: the replay reproduces the emulator's clock, then reruns it
 * with a KRAM latch, cache-off ranges or flag stalls changed, and reports the cycles lost between KING writes.
 * The format is v810_ktrace.c's (and tools/v810sim/v810sim.c's) KT_* records. Nothing here changes emulated timing. */
#ifndef V810_KTRACE_H
#define V810_KTRACE_H
#ifdef V810_PROFILE
#include <stdint.h>

/* access kinds (low 4 bits of a memory record's kind byte) */
enum { KT_RAMR = 0, KT_RAMW = 1, KT_KBUSR = 2, KT_KBUSW = 3, KT_KRAMW = 4, KT_OTHR = 5, KT_OTHW = 6, KT_CACHEOP = 7 };
/* flags (high 4 bits): 0x10 the KING data port (AR != 0x0E: waits for the KRAM latch), 0x20 an I/O read that waited for the
 * queued writes (core.c BUSHOLD_R / PCFX_IODRAIN), 0x40 a port-space access (sets the CPU's last bus cycle to I/O) */
#define KT_F_KDATA 0x10
#define KT_F_DRAIN 0x20
#define KT_F_PORT  0x40

typedef struct
{
	uint32_t wait;        /* KING bus: clk the CPU waited for room in the write queue (writes) / for the bus (reads, start - t) */
	uint32_t start;       /* KING bus: clk from the access to its bus cycle's start (after the hold) */
	uint32_t len;         /* KING bus: the bus cycle's length (busy-until - start) */
	uint32_t drain;       /* KRAM write: clk the latch holds the word (latch-free - start) */
	uint32_t hold;        /* KING bus: clk the per-line I/O hold moved the start */
	uint32_t drainw;      /* port read: clk waited for the queued writes before it (BUSHOLD_R) */
	uint32_t ldw;         /* RAM load: clk waited behind an I/O write (core.c FitLdWin) */
	uint32_t turn;        /* RAM load: clk waited for a posted RAM write + turnaround */
	uint32_t stq;         /* RAM store: clk waited for the DRAM write queue */
	uint32_t pen;         /* RAM access: DRAM page-change clk (a load's are on the CPU's clock, a store's on the write's) */
	uint32_t kind;        /* 0, or KT_KBUSR / KT_KBUSW / KT_KRAMW set by king.c */
	uint32_t flags;
} v810kt_side_t;

extern int v810kt_on;                 /* tracing the current field */
extern v810kt_side_t v810kt_side;     /* the access in flight */
extern uint32_t v810kt_ic, v810kt_unc, v810kt_flag, v810kt_bt2, v810kt_agen;   /* the instruction in flight: fetch / stall clk */
extern int v810kt_areg, v810kt_wreg;   /* the instruction in flight: base register its load-address check read (-1 none), register it wrote (-1 none) */

void v810kt_instr(uint32_t pc, int32_t ts, int cache_on);
void v810kt_rebase(int32_t delta);    /* core.c: the timestamps were moved back by delta at the field's end */
void v810kt_field_end(void);          /* core.c: a field ended (starts / stops the trace) */
void v810kt_cache_op(int op, uint32_t start, uint32_t count);  /* v810_cpu.c: CHCW cache clear (op 1: entries start.., count) */
void v810kt_wrap(int which, void *p8, void *p16, void *p32);   /* v810_cpu.c: 0 mem read, 1 mem write, 2 io read, 3 io write */

/* The same instruction records added up by address instead of written: whole runs can be profiled. The columns are v810sim.py's; each is
 * a part of cycles, but ld_solo (what pairing the load could save), and mul (all clk of MUL and MULU). */
#define V810KT_SLOTS (0x200000u / 2 + 1)      /* a halfword of RAM each, the last for everything outside */
typedef struct
{
	uint64_t count, cycles, fetch, flag, agen, kram_stall, kbus_wait, ld_wait, dram_pen, dram_queue, kram_writes, kbus_writes, ld_solo, br_busy, mul;
} v810kt_count_t;
int v810kt_count_start(uint32_t from, uint32_t to);   /* fields from .. to, before the CPU is set up; 0: no memory */
const v810kt_count_t *v810kt_counts(void);
uint32_t v810kt_count_fields(void);                   /* fields counted so far */

/* accessors for the start-of-trace snapshot (v810_cpu.c, core.c, king.c) */
void V810_KTUncQueue(int32_t ts, uint32_t *qaddr, int32_t *qlen, int32_t *busfree, int32_t qts[4]); /* cache-off queue, times - ts */
void V810_KTSnapshot(uint32_t tag[128], uint8_t valid[128][2], uint32_t *unc_word, int *bus_data, int *bt2);
uint32_t PCFX_KTRamLPA(void);
void PCFX_KTBusHold(int32_t ts, uint32_t hb[2]);                 /* bus hold phase at ts, W | mask << 8 | close << 20 | 1 << 31 */
void KING_KTState(int32_t ts, int32_t rel[4], int32_t par[4]);   /* rel: prev-until, busy-until, KRAM busy, write issued; par: iow, ior, sys, ioissue */
void PCFX_KTParams(int32_t par[4]);                              /* IODrain, LdWin, LdAdj, LdDrain */
void PCFX_KTRamTimes(int32_t ts, int32_t rel[2]);                /* the last posted write's end, the last DRAM cycle; times - ts */
void V810_KTBusy(int32_t par[2]);                                /* a load, store, port access or MUL since the last taken branch; its clk */
void V810_KTParams(int32_t par[8]);                              /* refill, unc seq/data/io/branch, irq pre/post, rom wait */

/* load-address wait (v810_oploop.inc V810_AGEN_WAIT): clk added and the base register it read; the register a writer wrote (FLAG_TRACK) */
#define KT_AGEN_REC(clk, reg) { v810kt_agen += (uint32_t)(clk); v810kt_areg = (reg); }
#define KT_WREG_REC(reg) { v810kt_wreg = (reg); }
#define KT_SIDE(field, v) { if(v810kt_on) v810kt_side.field += (uint32_t)(v); }
#define KT_SIDE_SET(field, v) { if(v810kt_on) v810kt_side.field = (uint32_t)(v); }
#else
#define KT_AGEN_REC(clk, reg) {}
#define KT_WREG_REC(reg) {}
#define KT_SIDE(field, v) {}
#define KT_SIDE_SET(field, v) {}
#endif
#endif
