/* V810 Emulator
 *
 * Copyright (C) 2006 David Tucker
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/* Alternatively, the V810 emulator code(and all V810 emulation header files) can be used/distributed under the following license(you can adopt either
   license exclusively for your changes by removing one of these license headers, but it's STRONGLY preferable
   to keep your changes dual-licensed as well):

This Reality Boy emulator is copyright (C) David Tucker 1997-2008, all rights
reserved.   You may use this code as long as you make no money from the use of
this code and you acknowledge the original author (Me).  I reserve the right to
dictate who can use this code and how (Just so you don't do something stupid
with it).
   Most Importantly, this code is swap ware.  If you use It send along your new
program (with code) or some other interesting tidbits you wrote, that I might be
interested in.
   This code is in beta, there are bugs!  I am not responsible for any damage
done to your computer, reputation, ego, dog, or family life due to the use of
this code.  All source is provided as is, I make no guaranties, and am not
responsible for anything you do with the code (legal or otherwise).
   Virtual Boy is a trademark of Nintendo, and V810 is a trademark of NEC.  I am
in no way affiliated with either party and all information contained hear was
found freely through public domain sources.
*/

//////////////////////////////////////////////////////////
// CPU routines

#include "../../pcfx/pcfx_env.h"
#include "mednafen/mednafen-types.h"
#include "mednafen/math_ops.h"
#include "mednafen/mednafen-endian.h"
#include <mednafen/masmem.h>

//#include "debug.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

#include "v810_opt.h"
#include "v810_cpu.h"
#include "v810_profile.h"
#include "v810_ktrace.h"
#include "../../pcfx/pcfx.h"

#include "../../state_helpers.h"

// C11 global V810 instance state.
static uint32 P_REG[32];
static uint32 S_REG[32];
static uint32 PC;
static uint8 *PC_ptr;
static uint8 *PC_base;
static uint32 IPendingCache;
v810_timestamp_t v810_timestamp;
v810_timestamp_t next_event_ts;
static uint8 MemReadBus32[256];
static uint8 MemWriteBus32[256];
static int32 lastop;
#define LASTOP_LD 0x100
/* V810 Family Architecture UM, table 5-11 note 3: the extra minimum
 * cycle applies to consecutive executions of the SAME store/output
 * instruction, not a change of transfer width (e.g. OUT.B -> OUT.H).
 * Keep the old class constants reserved so older save-state history remains
 * safe (an unknown previous width does not incur a fabricated extra cycle). */
#define LASTOP_ST 0x200
#define LASTOP_ST_B 0x201
#define LASTOP_ST_H 0x202
#define LASTOP_ST_W 0x203
#define LASTOP_IN 0x400
#define LASTOP_OUT 0x800
#define LASTOP_OUT_B 0x801
#define LASTOP_OUT_H 0x802
#define LASTOP_OUT_W 0x803
enum { HALT_NONE = 0, HALT_HALT = 1, HALT_FATAL_EXCEPTION = 2 };
static uint8 Halted;
static bool Running;
static V810_EmuTrapHandler EmuTrapHandler;
static bool VBMode;
static int ilevel;
static bool in_bstr;
static uint16 in_bstr_to;
typedef struct { uint32 tag; uint32 data[2]; bool data_valid[2]; } V810_CacheEntry_t;
static V810_CacheEntry_t Cache[128];
static uint32 src_cache;
static uint32 dst_cache;
static bool have_src_cache, have_dst_cache;
static uint8 *FastMap[(1ULL << 32) / V810_FAST_MAP_PSIZE];
static uint8 *FastMapAllocList;
static uint8 DummyRegion[V810_FAST_MAP_PSIZE + V810_FAST_MAP_TRAMPOLINE_SIZE];
static uint8 MDFN_FASTCALL (*MemRead8)(v810_timestamp_t *, uint32);
static uint16 MDFN_FASTCALL (*MemRead16)(v810_timestamp_t *, uint32);
static uint32 MDFN_FASTCALL (*MemRead32)(v810_timestamp_t *, uint32);
static void MDFN_FASTCALL (*MemWrite8)(v810_timestamp_t *, uint32, uint8);
static void MDFN_FASTCALL (*MemWrite16)(v810_timestamp_t *, uint32, uint16);
static void MDFN_FASTCALL (*MemWrite32)(v810_timestamp_t *, uint32, uint32);
static uint8 MDFN_FASTCALL (*IORead8)(v810_timestamp_t *, uint32);
static uint16 MDFN_FASTCALL (*IORead16)(v810_timestamp_t *, uint32);
static uint32 MDFN_FASTCALL (*IORead32)(v810_timestamp_t *, uint32);
static void MDFN_FASTCALL (*IOWrite8)(v810_timestamp_t *, uint32, uint8);
static void MDFN_FASTCALL (*IOWrite16)(v810_timestamp_t *, uint32, uint16);
static void MDFN_FASTCALL (*IOWrite32)(v810_timestamp_t *, uint32, uint32);
static bool V810_bstr_subop(v810_timestamp_t *timestamp, int sub_op, int arg1);
static void V810_fpu_subop(v810_timestamp_t *timestamp, int sub_op, int arg1, int arg2);
static void V810_Exception(uint32 handler, uint16 eCode);
static void V810_ColdInit(void)
{
 MemRead8 = NULL;
 MemRead16 = NULL;
 MemRead32 = NULL;

 IORead8 = NULL;
 IORead16 = NULL;
 IORead32 = NULL;

 MemWrite8 = NULL;
 MemWrite16 = NULL;
 MemWrite32 = NULL;

 IOWrite8 = NULL;
 IOWrite16 = NULL;
 IOWrite32 = NULL;

 memset(FastMap, 0, sizeof(FastMap));

 memset(MemReadBus32, 0, sizeof(MemReadBus32));
 memset(MemWriteBus32, 0, sizeof(MemWriteBus32));

 PC = 0;
 VBMode = false;
 Running = false;
 Halted = HALT_NONE;
 IPendingCache = 0;
 v810_timestamp = 0;
 next_event_ts = 0x7FFFFFFF;
}

static inline void V810_RecalcIPendingCache(void)
{
 IPendingCache = 0;
 { static unsigned long n;
   if(pcfx_env.psw_trace == 2 && ilevel >= 0 && n++ >= pcfx_env.psw_trace_from && n < 100000) fprintf(stderr, "[RECALC] ilevel %d psw %08x halted %d\n", ilevel, S_REG[PSW], (int)Halted); }

 // Of course don't generate an interrupt if there's not one pending!
 if(ilevel < 0)
  return;

 // If CPU is halted because of a fatal exception, don't let an interrupt
 // take us out of this halted status.
 if(Halted == HALT_FATAL_EXCEPTION) 
  return;

 // If the NMI pending, exception pending, and/or interrupt disabled bit
 // is set, don't accept any interrupts.
 if(S_REG[PSW] & (PSW_NP | PSW_EP | PSW_ID))
  return;

 // If the interrupt level is lower than the interrupt enable level, don't
 // accept it.
 if(ilevel < (int)((S_REG[PSW] & PSW_IA) >> 16))
  return;

 IPendingCache = 0xFF;
}


// TODO: "An interrupt that occurs during restore/dump/clear operation is internally held and is accepted after the
// operation in progress is finished. The maskable interrupt is held internally only when the EP, NP, and ID flags
// of PSW are all 0."
//
// This behavior probably doesn't have any relevance on the PC-FX, unless we're sadistic
// and try to restore cache from an interrupt acknowledge register or dump it to a register
// controlling interrupt masks...  I wanna be sadistic~

void V810_CacheClear(uint32 start, uint32 count)
{
	//printf("Cache clear: %08x %08x\n", start, count);
	/* the range ends at entry 127, it does not wrap: FE_game hwtest4 page 2 C5 (console 2026-12-12, CEN 126 CEC 4) and C19 of
	   pcfxengine's hardware tests (console 2026-12-27, CEN 125 CEC 4): the line of entry 0 still ran its old code */
	for(uint32_t i = start; i < 128 && i - start < count; i++)
	{
		memset(&Cache[i], 0, sizeof(V810_CacheEntry_t));
	}
}

static inline void V810_CacheOpMemStore(v810_timestamp_t *timestamp, uint32 A, uint32 V)
{
 if(MemWriteBus32[A >> 24])
 {
  (*timestamp) += 2;
  MemWrite32(timestamp, A, V);
 }
 else
 {
  (*timestamp) += 2;
  MemWrite16(timestamp, A, V & 0xFFFF);

  (*timestamp) += 2;
  MemWrite16(timestamp, A | 2, V >> 16);
 }
}

static inline uint32 V810_CacheOpMemLoad(v810_timestamp_t *timestamp, uint32 A)
{
 if(MemReadBus32[A >> 24])
 {
  (*timestamp) += 2;
  return(MemRead32(timestamp, A));
 }
 else
 {
  uint32 ret;

  (*timestamp) += 2;
  ret = MemRead16(timestamp, A);

  (*timestamp) += 2;
  ret |= MemRead16(timestamp, A | 2) << 16;
  return(ret);
 }
}

/* Dump and restore take a fixed time on the console (FE_game hwtest page 12, 2026-12-01: K3 dump 1847.3, K4 restore 831.0 clk
 * per LDSR, the LDSR 7): 1840 and 824 clk, whatever the memory does.  The memory accesses still run for their side effects. */
#define V810_DUMP_CLK    1824	/* 1840 - 16: the LDSR to CHCW itself now costs 17 (v810_oploop.inc) */
#define V810_RESTORE_CLK 808
void V810_CacheDump(v810_timestamp_t *timestamp, const uint32 SA)
{
 const v810_timestamp_t t0 = *timestamp;
 for(uint_fast8_t i = 0; i < 128; i++)
 {
  V810_CacheOpMemStore(timestamp, SA + i * 8 + 0, Cache[i].data[0]);
  V810_CacheOpMemStore(timestamp, SA + i * 8 + 4, Cache[i].data[1]);
 }

 for(uint_fast8_t i = 0; i < 128; i++)
 {
  uint32 icht = Cache[i].tag | ((int)Cache[i].data_valid[0] << 22) | ((int)Cache[i].data_valid[1] << 23);

  V810_CacheOpMemStore(timestamp, SA + 1024 + i * 4, icht);
 }
 *timestamp = t0 + V810_DUMP_CLK;

}

void V810_CacheRestore(v810_timestamp_t *timestamp, const uint32 SA)
{
 const v810_timestamp_t t0 = *timestamp;
 for(uint_fast8_t i = 0; i < 128; i++)
 {
  Cache[i].data[0] = V810_CacheOpMemLoad(timestamp, SA + i * 8 + 0);
  Cache[i].data[1] = V810_CacheOpMemLoad(timestamp, SA + i * 8 + 4);
 }

 for(uint_fast8_t i = 0; i < 128; i++)
 {
  uint32 icht;

  icht = V810_CacheOpMemLoad(timestamp, SA + 1024 + i * 4);

  Cache[i].tag = icht & ((1 << 22) - 1);
  Cache[i].data_valid[0] = (icht >> 22) & 1;
  Cache[i].data_valid[1] = (icht >> 23) & 1;
 }
 *timestamp = t0 + V810_RESTORE_CLK;
}


/* --- V810 flag-use pipeline stall (measured on real hardware, dshadoff/FPGA 2025) ---
 * A flag-READING instruction (conditional branch, STSR from PSW, SETF) that immediately
 * follows a flag-WRITING instruction eats a +2-cycle decode stall. Mednafen's base model
 * omits this (it counts the cache-hit, no-conflict optimum). Register-register data
 * dependencies do NOT stall (also confirmed); only flag use and load/store address
 * generation do. */
static int v810_flagset;   /* did the immediately-preceding instruction write PSW flags? (kept for the savestate; see below) */
/* Flag and register readiness, fitted to FE_game hwtest4 page 3 (console capture hw_test/test1-6.mkv, 2026-12-12; clk per
 * copy, cache on, console / the old '+2 right after a flag writer' model):
 *   cmp;bne 3.9/3.9  cmp;nop;bne 3.9/2.9  cmp;mov;bne 4.0/2.9  cmp;nop;nop;bne 3.9/3.9  cmp;nnn;bne 5.0/4.9  cmp;nop;be 6.0/5.0
 *   cmp;stsr psw 3.1/4.0  cmp;setf 2.1/1.9  shl;bne 5.0/4.0  mul;bne 17.0/16.0  cmpf.s;bne 15.0/10.0  cmpf.s;nop;bne 15.0/9.0
 *   caxi;bne 21.2/29.0  caxi;nop;bne 22.2/28.0  stsr psw;ldsr psw;bne 15.0/7.0  ...;ldsr psw;nop;bne 16.0/6.0
 *   add 0,r22;ld.w 0[r22] 7.1/3.9  ld.w 0[r20],r13;ld.w 0[r13] 8.3/4.1  ld;add (the loaded register) 4.1/3.9
 * So a flag writer's flags are ready a fixed time after it ends (not only one instruction later): 2 clk for the ALU, 3 for
 * the shifts and MUL/MULU, 7 for CMPF.S (with its 7 clk; the console cannot tell 10 + 4 apart), 0 for CAXI and LDSR.  A
 * Bcond waits for them, STSR PSW 1 clk less, SETF not at all.  A load's base register is ready 3 clk after an instruction
 * that wrote it ends, 4 after a load.  Not measured, left as before: DIV/DIVU and the other FPU ops (2), the stores'
 * and I/O instructions' base registers (no wait). */
v810_timestamp_t v810_flags_ready, v810_wready_ts[2];
static int v810_wready_reg[2] = { -1, -1 };
static int v810_wreg = -1;                /* the register the instruction in progress wrote (V810_SetPREG), -1 none */
static int v810_flag_lat_fpp = 2;         /* the FPU sub-op in progress: CMPF.S 7 */
static uint8 op_flag_lat[256];            /* 1 + clk from a flag writer's end to its flags being ready, 0 if it writes none */
static const uint8 op_writes_flags[256] = {
  0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  0, 0, 1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1,
  0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/* Instruction fetch timing, measured on a real console (DIAG12 K16/K17/K19, 2026-11-13, StarSoldier3D hwtests/16..19.png):
 *  - A cache miss fills the whole 8-byte line (both words) for one refill cost: K16 runs 9-line blocks that evict each other
 *    and executes either only the first word of every line (E) or both (B): 6.2 / 5.7 clk per line miss, i.e. B is NOT twice
 *    E (a per-word fill would make it 2x).  V810_REFILL = 6 clk per line + the DRAM page change of the line's address.
 *  - With the cache off a new 32-bit word of code costs V810_UNC_WORD clk (the bus fetches words, so the second half of a
 *    word is free): nothing in straight-line code (FE_game hwtest3 page 3 C7, 2026-12-08: 1 KB of adds uncached 485 clk a
 *    pass, cached 474), 1 after a RAM load or store (K17 '(ld.w; nop)' from the code's page 6.3 clk, 4.7 base), 6 after an
 *    I/O access (hwtest3 C7 / G5 / M3: a floor handler run uncached); a taken branch refetches (V810_UNC_BRANCH 2: K19
 *    'add; bne' 8.13 clk an iteration = 6 + 2).
 *  - A taken branch to a 32-bit instruction at 4n+2 costs +1 clk (the instruction straddles two fetch words); a 16-bit
 *    instruction there costs nothing: K16 'nop+jr' with the nop at 8n+2 = 4.3 clk like 'jr->jr' at 4n (3.4) + 1 nop.
 *    Only with the cache on (the uncached path pays per word instead). */
int v810_ifetch_flag = 0;                 /* 1 while the access in flight is an instruction fetch (read by core.c) */
/* Fit knobs: PCFXEMU_FIT_<NAME>=n overrides one constant at reset (for fitting the model to a console's numbers; FE_game
 * docs/PCFX-HWTEST3.md has the harness).  The defaults are the fitted values. */
/* unc_io: cache off, the word fetched right after an I/O access waits 1 clk more (the fetch itself, FILLWORD + 2, is paid by the
 *   prefetch queue model since 41ae47b; the old 6 was the whole uncached refetch and counted it twice): FE_game hwtest6 page 2
 *   'off@0' 72.0 clk an interrupt (console 72.7; 87.0 with 6), DIAG12 K19 I$off 215 (console 195; 252 with 6).
 * irq_post: RETI from an interrupt whose handler loaded or stored main RAM, cache on (v810_ram_data_n, op_RETI).  The three
 *   console sets agree only with that condition: hwtest6 page 2's handler (I/O only, no RAM) 39.6 clk warm / 436.4 cold, which
 *   any unconditional penalty overshoots (41ae47b set it to 0 for that); DIAG12 K19 (stack pushes + a RAM counter) 153 / 433,
 *   -22 % / -9 % without it; the KRAM lab's P3 interrupt rows (the same kind of handler) likewise. */
/* v810_fit_* (defaults and PCFXEMU_FIT_<NAME>) live in pcfx/pcfx_env.c */
uint32 v810_ram_data_n = 0;               /* main-RAM loads + stores so far (core.c counts them): did a handler touch RAM (op_RETI) */
static uint32 v810_irq_ram_mark[32];      /* v810_ram_data_n when each open EIPC entry was taken, newest first (as v810_irq_bits) */
int v810_bus_data = 0;                    /* the last bus cycle: 0 a fetch, 1 a RAM load or store, 2 an I/O access (core.c sets it) */
static uint32 v810_irq_bits = 0;          /* a bit per open EIPC entry, newest lowest: 1 an interrupt (its RETI pays irq_post), 0 an exception */
#define V810_REFILL v810_fit_refill
#define V810_UNC_WORD (v810_bus_data == 2 ? v810_fit_unc_io : v810_bus_data ? v810_fit_unc_data : v810_fit_unc_seq)
/* Turning the cache on takes effect at the first fetch after what the prefetch queue holds (4 words, hwtest6 page 4 QOFF; the LDSR's 17
 * clk are enough to fill it) or at a taken branch: the queue's words run from there and do not get into the cache.  Until then
 * S_REG[CHCW] is the end of these words | 1, with bit 1 (on) still clear; GetSREG hides that.
 * Known from ZFighter 3D, which works on a console: the BIOS starts it with the cache off, its loader at 0x8000 turns it on at 0x8054
 * and jumps to a copy of itself.  That unpacks the program over the loader, and the program's crt0 runs through 0x8054 with the cache on.
 * No clear on the way clears anything (0xFFFF8001), so the words at 0x8054 must not have been cached. */
#define V810_CHCW_QUEUE(pc) ((((pc) & ~3u) + 16u) | 1u)
static uint32 v810_unc_word = ~0u;        /* address of the code word in the (uncached) fetch buffer */
static uint32 v810_unc_qaddr = ~0u;       /* 4-word (16-byte) cache-off prefetch queue base address */
static uint32 v810_unc_qdata[4];
static v810_timestamp_t v810_unc_qts[4];
static v810_timestamp_t v810_unc_busfree = -0x20000000;
static int v810_unc_qlen = 0;
static int v810_bt2;                      /* the last taken branch went to a 4n+2 target (cache on); charged at the fetch */
static int v810_setf_post_branch;         /* first SETF after a taken branch costs +1 clk (hwtest6 page 3, hwtest page 12 S1/S3/S5) */

static inline uint32 V810_FILLWORD(v810_timestamp_t *timestamp, uint32 a)
{
 if(MemReadBus32[a >> 24])
  return MemRead32(timestamp, a);
 (*timestamp)++;
 return MemRead16(timestamp, a) | (MemRead16(timestamp, a | 2) << 16);
}

/* I-cache fill, FE_game hwtest5 page 1 (console 2026-12-12, hwtest5/Screenshot 20-29-27..35):
 *  (a) a miss fetches the missed word and the 3 words after it (16 bytes from the target, not aligned), each into its own
 *      subblock and across lines and entries, whether they run or not: a jmp at a slot's byte 0 left words 0..3 valid, at
 *      byte 4 words 1..4 ('bXa'), at byte 60 words 15..18; a br over words 1..3 still filled them.
 *  (c) misses that run on: a w-word block called alternately with a copy at the same entries costs (cold - warm) 14.4 clk
 *      for its first 4 words (jmp target, w 0..2), then 10.3 for every further 4 words of nops and 11.2 of 32-bit moveas.
 *      DIAG12 K16 (2026-11-13: 9-line blocks of jr .+8 or nop;nop;jr .+4, 18 line misses a pass under the old model)
 *      has 113 / 104 clk a pass more than its control: 10 fills.
 * So a fill is one burst: the first word arrives V810_FILL_LAT clk after the request (+ a DRAM page change), each next
 * V810_FILL_WORD later, and the CPU runs each word as it arrives (v810_ic_arrive).  A fetch that finds the word
 * V810_FILL_AHEAD words on not cached starts that fill (sequential code fetches ahead of the CPU: the next 4 words'
 * request goes out while the last word of these runs), after the burst in flight. */
#define V810_FILL_LAT v810_fit_fill_lat
#define V810_FILL_WORD v810_fit_fill_word
#define V810_FILL_AHEAD v810_fit_fill_ahead
static v810_timestamp_t v810_ic_arrive[128][2];  /* when a subblock's word of the burst in flight arrives */
static v810_timestamp_t v810_ic_busfree;         /* when the last burst's last word arrives */
#define V810_IC_PAST (-0x20000000)
static int v810_ic_brtarget;                     /* the next fetch is a taken branch's target */
/* A taken branch costs 3 clk, but 1 when it starts the clock a DIV / DIVU ends: its target is fetched while the divide
 * runs.  FE_game hwtest5 page 1 (b), cache on (console 2026-12-12): 'div; br over a word; k movea; add; bne' is 18.99 + k
 * clk, 'div; k movea; add; bne' 18.00 + k. */
static v810_timestamp_t v810_div_end = V810_IC_PAST;
#define V810_TAKEN_CLK (timestamp == v810_div_end ? 1 : 3)
/* A taken branch costs 1 clk more if a load, a store, a port access or a MUL / MULU ran since the last taken one, however long ago and
 * however many.  pcfxengine's hardware tests C03 to C11, K03 and K04 (console 2026-12-27 18-17-27.mkv, clk a pass with / without it / console):
 * ld 12.2 / 11.1 / 12.2, 3 st 12.2 / 11.2 / 12.2, mul 21.0 / 20.0 / 21.0, in 14.2 / 13.2 / 14.2, out 8.0 / 7.0 / 8.1; not nop 10.0 and div 46.1.
 * The KRAM lab's loops fit with it too ('A +16' 873 ns, 862 without; '+32' 1699, 1675), and page 7's without a fetch (1300, 1261).  Fitted,
 * the reason is not known.  PCFXEMU_FIT_BUSY=0 turns it off. */
static int v810_busy;
#define V810_BUSY_CLK (v810_busy && (S_REG[CHCW] & 0x3) ? v810_fit_busy : 0)
void V810_ICacheRebase(v810_timestamp_t d)
{
 for(int i = 0; i < 128; i++)
  for(int j = 0; j < 2; j++)
   v810_ic_arrive[i][j] = (v810_ic_arrive[i][j] - d < V810_IC_PAST) ? V810_IC_PAST : v810_ic_arrive[i][j] - d;
 v810_ic_busfree = (v810_ic_busfree - d < V810_IC_PAST) ? V810_IC_PAST : v810_ic_busfree - d;
 for(int i = 0; i < 4; i++)
  v810_unc_qts[i] = (v810_unc_qts[i] - d < V810_IC_PAST) ? V810_IC_PAST : v810_unc_qts[i] - d;
 v810_unc_busfree = (v810_unc_busfree - d < V810_IC_PAST) ? V810_IC_PAST : v810_unc_busfree - d;
 v810_div_end = V810_IC_PAST;
}
static void V810_ICacheTimesReset(void)
{
 for(int i = 0; i < 128; i++) v810_ic_arrive[i][0] = v810_ic_arrive[i][1] = V810_IC_PAST;
 v810_ic_busfree = V810_IC_PAST;
 v810_unc_qaddr = ~0u;
 v810_unc_qlen = 0;
 v810_unc_busfree = V810_IC_PAST;
}

/* one 4-word burst from word address wa, its request going out at `start` (or when the burst before it ends) */
static void V810_IFill(v810_timestamp_t start, uint32 wa)
{
 v810_timestamp_t t = start > v810_ic_busfree ? start : v810_ic_busfree;
 v810_ifetch_flag = 1;
 for(int i = 0; i < 4; i++, wa += 4)
 {
  const int CI = (wa >> 3) & 0x7F, SBI = (wa >> 2) & 1;
  const v810_timestamp_t t0 = t;
  const uint32 d = V810_FILLWORD(&t, wa);       /* its DRAM page change / ROM wait */
  t += (i ? V810_FILL_WORD : V810_FILL_LAT);
  (void)t0;
  /* A word that is valid already stays as it is: C01, C02 of pcfxengine's hardware tests (console 2026-12-27 18-17-27.mkv).  New code
   * from entry 127 into entries 0 and 1, of which only 127 was cleared: the miss at 127 did not replace the old words behind it.  The burst
   * takes its time all the same: the loops of FE_game's hwtest pages 1 and 7 fit worse if such a word is there at once. */
  if(Cache[CI].tag == (wa >> 10) && Cache[CI].data_valid[SBI])
  {
   v810_ic_arrive[CI][SBI] = t;
   continue;
  }
  if(Cache[CI].tag != (wa >> 10))
  {
   Cache[CI].tag = wa >> 10;
   Cache[CI].data_valid[0] = Cache[CI].data_valid[1] = FALSE;
  }
  Cache[CI].data[SBI] = d;
  Cache[CI].data_valid[SBI] = TRUE;
  v810_ic_arrive[CI][SBI] = t;
 }
 v810_ifetch_flag = 0;
 v810_ic_busfree = t;
}

static inline uint32 V810_RDCACHE(v810_timestamp_t *timestamp, uint32 addr)
{
 const int CI = (addr >> 3) & 0x7F;
 const int SBI = (addr & 4) >> 2;

 if(Cache[CI].tag == (addr >> 10) && Cache[CI].data_valid[SBI])
 {
#ifdef V810_PROFILE
  v810_prof_cache(V810_PROF_HIT, addr);
#endif
  if(MDFN_UNLIKELY(v810_ic_arrive[CI][SBI] > *timestamp))
  {
#ifdef V810_PROFILE
   v810kt_ic += (uint32)(v810_ic_arrive[CI][SBI] - *timestamp);   /* a hit on a word still arriving: fetch clk (the trace's fetch column) */
#endif
   *timestamp = v810_ic_arrive[CI][SBI];
  }
 }
 else
 {
#ifdef V810_PROFILE
  const v810_timestamp_t kt_t0 = *timestamp;
  v810_prof_cache(Cache[CI].tag == (addr >> 10) ? V810_PROF_MISS_SUB : V810_PROF_MISS_TAG, addr);
  v810p_ram_ifetch = 1;
#endif
  V810_IFill(*timestamp - (v810_ic_brtarget ? v810_fit_fill_bre : 0), addr & ~3u);
  /* FE_game hwtest6 page 5 LOOP (console 2026-12-12): a cold miss at a halfword-unaligned address (addr & 2)
   * fills two consecutive 4-word bursts (words w..w+7: XXXX / bXXXa), whereas word-aligned misses fill 4 words (XX / bXa). */
  if(addr & 2u)
   V810_IFill(v810_ic_busfree, (addr & ~3u) + 16u);
  if(v810_ic_arrive[CI][SBI] > *timestamp)
   *timestamp = v810_ic_arrive[CI][SBI];
#ifdef V810_PROFILE
  v810p_ram_ifetch = 0;
  v810kt_ic += (uint32)(*timestamp - kt_t0);
#endif
 }
 if(V810_FILL_AHEAD > 0)
 {
  const uint32 na = (addr & ~3u) + 4 * V810_FILL_AHEAD;
  const int NCI = (na >> 3) & 0x7F, NSBI = (na >> 2) & 1;
  if(Cache[NCI].tag != (na >> 10) || !Cache[NCI].data_valid[NSBI])
   V810_IFill(*timestamp + v810_fit_fill_ad, na);
 }
 v810_ic_brtarget = 0;
 return(Cache[CI].data[SBI]);
}

static uint16 __attribute__((noinline)) V810_RDOP_Slow(v810_timestamp_t *timestamp, uint32 addr);

/* Opcode fetch.  The common case -- I-cache on, a hit on a word that has already arrived, no fill-ahead -- is inlined
   into the opcode loop; everything else (misses, words still arriving, fill-ahead, cache off) goes through
   V810_RDOP_Slow, which is the full model.  Same result and timing either way. */
static inline uint16 V810_RDOP(v810_timestamp_t *timestamp, uint32 addr, uint32 meow)
{
 (void)meow;
#ifndef V810_PROFILE
 if(MDFN_LIKELY(S_REG[CHCW] & 0x2) && V810_FILL_AHEAD <= 0)
 {
  const int CI = (addr >> 3) & 0x7F;
  const int SBI = (addr & 4) >> 2;
  if(MDFN_LIKELY(Cache[CI].tag == (addr >> 10) && Cache[CI].data_valid[SBI] && v810_ic_arrive[CI][SBI] <= *timestamp))
  {
   v810_ic_brtarget = 0;
   return Cache[CI].data[SBI] >> ((addr & 2) * 8);
  }
 }
#endif
 return V810_RDOP_Slow(timestamp, addr);
}

static uint16 __attribute__((noinline)) V810_RDOP_Slow(v810_timestamp_t *timestamp, uint32 addr)
{
 uint16 ret;

 if((S_REG[CHCW] & 0x1) && (v810_unc_word == ~0u || (S_REG[CHCW] & ~3u) - (addr & ~3u) - 1u >= 16u))
  S_REG[CHCW] = 0x2;		/* past the words of the queue: the cache is on from here */
 if(S_REG[CHCW] & 0x2)
 {
  uint32 d32 = V810_RDCACHE(timestamp, addr);
  ret = d32 >> ((addr & 2) * 8);
 }
 else
 {
#ifdef V810_PROFILE
  const v810_timestamp_t kt_t0 = *timestamp;
#endif
  /* FE_game hwtest6 page 4 QOFF (console 2026-12-12): with the I-cache off, the V810 still has a
   * 4-word (16-byte) prefetch queue fed at 2 clk/word from RAM while the bus is free (e.g. during DIV). */
  const uint32 wa = addr & ~3u;
  uint32 d32;
  if(v810_unc_word == ~0u) { v810_unc_qaddr = ~0u; v810_unc_qlen = 0; }
  /* Advance prefetch queue using bus idle time before any data access or current timestamp */
  if(v810_unc_qlen > 0 && v810_bus_data == 0)
  {
   const uint16 op0_ = (addr & 2) ? (uint16)(v810_unc_qdata[0] & 0xFFFFu) : 0;
   const int is_ld_in_ = (addr & 2) && (v810_unc_qaddr == wa) &&
                         ((op0_ >> 10) == 0x30 || (op0_ >> 10) == 0x31 || (op0_ >> 10) == 0x33 ||
                          (op0_ >> 10) == 0x38 || (op0_ >> 10) == 0x39 || (op0_ >> 10) == 0x3B);
   while(!is_ld_in_ && v810_unc_qlen < 4 && v810_unc_busfree <= *timestamp)
   {
    const uint32 pa = v810_unc_qaddr + (uint32)v810_unc_qlen * 4u;
    if((pa >= 0x00200000u && pa < 0xFFF00000u)) break;
    v810_timestamp_t t = v810_unc_busfree;
    v810_ifetch_flag = 3;
    const uint32 pw = V810_FILLWORD(&t, pa);
    if(v810_ifetch_flag < 0) { v810_ifetch_flag = 0; break; }
    v810_ifetch_flag = 0;
    v810_unc_qdata[v810_unc_qlen] = pw;
    t += 2;
    v810_unc_qts[v810_unc_qlen] = t;
    v810_unc_busfree = t;
    v810_unc_qlen++;
   }
   /* While the 4-word queue is full, the bus cannot prefetch ahead of *timestamp. */
   if(v810_unc_qlen == 4 && v810_unc_busfree < *timestamp)
    v810_unc_busfree = *timestamp;
  }
  else if(v810_bus_data != 0)
  {
   if(v810_unc_busfree < *timestamp) v810_unc_busfree = *timestamp;
  }
  if(v810_unc_qlen > 0 && wa >= v810_unc_qaddr && wa < v810_unc_qaddr + (uint32)v810_unc_qlen * 4u)
  {
   const int idx = (int)((wa - v810_unc_qaddr) >> 2);
   if(idx > 0)
   {
    for(int j = idx; j < v810_unc_qlen; j++)
    {
     v810_unc_qdata[j - idx] = v810_unc_qdata[j];
     v810_unc_qts[j - idx] = v810_unc_qts[j];
    }
    v810_unc_qaddr += (uint32)idx * 4u;
    v810_unc_qlen -= idx;
   }
   if(v810_unc_qts[0] > *timestamp) *timestamp = v810_unc_qts[0];
   d32 = v810_unc_qdata[0];
   /* Queue hit: the bus is free for prefetch again once *timestamp passes the last access. */
   v810_bus_data = 0;
  }
  else
  {
   const int sequential = (v810_unc_qlen > 0 && wa == v810_unc_qaddr + (uint32)v810_unc_qlen * 4u);
   v810_timestamp_t t = (*timestamp > v810_unc_busfree) ? *timestamp : v810_unc_busfree;
   if(v810_bus_data) t += V810_UNC_WORD;
   v810_ifetch_flag = 2;
   d32 = V810_FILLWORD(&t, wa);
   v810_ifetch_flag = 0;
   t += sequential ? 2 : 2;
   v810_unc_qaddr = wa;
   v810_unc_qdata[0] = d32;
   v810_unc_qts[0] = t;
   v810_unc_qlen = 1;
   v810_unc_busfree = t;
   if(t > *timestamp) *timestamp = t;
   /* necv810_fetch_stream.sv: a completed sequential fetch with room in the
    * 4-word queue immediately launches the next words while decode runs. */
   if(sequential)
   {
    v810_timestamp_t pt = t;
    while(v810_unc_qlen < 3)
    {
     const uint32 pa = wa + (uint32)v810_unc_qlen * 4u;
     if(pa >= 0x00200000u && pa < 0xFFF00000u) break;
     v810_ifetch_flag = 2;
     v810_unc_qdata[v810_unc_qlen] = V810_FILLWORD(&pt, pa);
     v810_ifetch_flag = 0;
     pt += 2;
     v810_unc_qts[v810_unc_qlen] = pt;
     v810_unc_busfree = pt;
     v810_unc_qlen++;
    }
   }
   v810_bus_data = 0;
  }
  v810_unc_word = wa;
  ret = d32 >> ((addr & 2) * 8);
#ifdef V810_PROFILE
  v810kt_unc += (uint32)(*timestamp - kt_t0);
#endif
 }
 return(ret);
}

/* every taken branch comes through here: cache on, note a 4n+2 target; cache off, the fetch buffer is lost and the
   refetch costs V810_UNC_BRANCH (K19 cache-off 'add; bne' loop 8.13 clk/iteration = 6 + 2) */
#define V810_UNC_BRANCH v810_fit_unc_branch
#define V810_IRQ_ENTRY_CACHED v810_fit_irq_pre  /* see op_INT_HANDLER */
#ifdef V810_PROFILE
#define KT_UNC_BRANCH()	{ v810kt_unc += V810_UNC_BRANCH; }
#else
#define KT_UNC_BRANCH()
#endif
/* Observe jumps to the BIOS filesystem dispatcher even on I-cache hits. */
static inline void V810_CheckBIOSJump(uint32 target)
{
 if(MDFN_UNLIKELY(target == 0xFFF5A000u))
  PCFX_CheckRootSave();
}

#define BRANCH_ALIGN_CHECK(x)	{ v810_setf_post_branch = 1; if(S_REG[CHCW] & 0x3) { S_REG[CHCW] = 0x2; v810_bt2 = ((x) & 0x2) != 0; v810_ic_brtarget = 1; } else { v810_unc_word = ~0u; ADDCLOCK(V810_UNC_BRANCH); KT_UNC_BRANCH() } }

// Reinitialize the defaults in the CPU
void V810_Reset() 
{
	PCFXEnv_Init();
	v810_irq_bits = 0;
	memset(&Cache, 0, sizeof(Cache));
	memset(P_REG, 0, sizeof(P_REG));
	memset(S_REG, 0, sizeof(S_REG));
	memset(Cache, 0, sizeof(Cache));

	P_REG[0]      =  0x00000000;
	V810_SetPC(0xFFFFFFF0);

	S_REG[ECR]    =  0x0000FFF0;
	S_REG[PSW]    =  0x00008000;

	S_REG[PIR]    =  0x00008100;

	S_REG[TKCW]   =  0x000000E0;
	/* FE_game hwtest4 Page 8 (a) (real PC-FX console capture, 2026-12-12):
	 * reserved sysreg 30 reads back 0x00000006; all other reserved sysregs read 0. */
	S_REG[30]     =  0x00000006;
	Halted = HALT_NONE;
	ilevel = -1;

	lastop = 0;
	v810_flagset = 0;
	v810_flags_ready = v810_wready_ts[0] = v810_wready_ts[1] = 0;
	v810_wready_reg[0] = v810_wready_reg[1] = v810_wreg = -1;
	for(int i = 0; i < 256; i++)
	{
	 const unsigned o = (i >> 1) & 0x3F;
	 int lat = op_writes_flags[i] ? 2 : -1;
	 if(lat >= 0 && (o == 0x04 || o == 0x05 || o == 0x07 || o == 0x14 || o == 0x15 || o == 0x17 || o == 0x08 || o == 0x0A)) lat = 3;	/* shifts, MUL, MULU */
	 if(lat >= 0 && (o == 0x3A || o == 0x1C)) lat = 0;	/* CAXI, LDSR */
	 op_flag_lat[i] = (uint8)(lat + 1);
	}
	v810_bt2 = 0;
	v810_busy = 0;
	v810_setf_post_branch = 0;
	v810_unc_word = ~0u;
	V810_ICacheTimesReset();

	in_bstr = FALSE;

	V810_RecalcIPendingCache();
}

bool V810_Init(void)
{
	V810_ColdInit();
	VBMode = false; // PC-FX/PC-FXGA V810, not Virtual Boy enhanced mode.
	in_bstr = FALSE;
	in_bstr_to = 0;

	memset(DummyRegion, 0, V810_FAST_MAP_PSIZE);

	for(uint_fast32_t i = V810_FAST_MAP_PSIZE; i < V810_FAST_MAP_PSIZE + V810_FAST_MAP_TRAMPOLINE_SIZE; i += 2)
	{
		DummyRegion[i + 0] = 0;
		DummyRegion[i + 1] = 0x36 << 2;
	}

	for(uint64 A = 0; A < (1ULL << 32); A += V810_FAST_MAP_PSIZE)
		FastMap[A / V810_FAST_MAP_PSIZE] = DummyRegion - A;

	return(TRUE);
}

const char* V810_GetCoreName(void)
{
#if defined(PCFX_V810_ACCURATE_ONLY)
	return "accurate";
#else
	return "fast";
#endif
}

void V810_Kill(void)
{
	if (FastMapAllocList != NULL)
	{
		free(FastMapAllocList);
		FastMapAllocList = NULL;
	}
}

void V810_SetInt(int level)
{
	//assert(level >= -1 && level <= 15);
	ilevel = level;
	V810_RecalcIPendingCache();
}

uint8 *V810_SetFastMap(uint32 addresses[], uint32 length, unsigned int num_addresses)
{
	uint8 *ret = NULL;

	if(!(ret = (uint8 *)malloc(length + V810_FAST_MAP_TRAMPOLINE_SIZE)))
	{
		return(NULL);
	}

	for(uint_fast32_t i = length; i < length + V810_FAST_MAP_TRAMPOLINE_SIZE; i += 2)
	{
		ret[i + 0] = 0;
		ret[i + 1] = 0x36 << 2;
	}

	for(uint_fast32_t i = 0; i < num_addresses; i++)
	{  
		for(uint64 addr = addresses[i]; addr != (uint64)addresses[i] + length; addr += V810_FAST_MAP_PSIZE)
		{
			FastMap[addr / V810_FAST_MAP_PSIZE] = ret - addresses[i];
		}
	}

	FastMapAllocList = ret;

	return(ret);
}


void V810_SetMemReadBus32(uint8 A, bool value)
{
	MemReadBus32[A] = value;
}

void V810_SetMemWriteBus32(uint8 A, bool value)
{
	MemWriteBus32[A] = value;
}

void V810_SetMemReadHandlers(uint8 MDFN_FASTCALL (*read8)(v810_timestamp_t *, uint32), uint16 MDFN_FASTCALL (*read16)(v810_timestamp_t *, uint32), uint32 MDFN_FASTCALL (*read32)(v810_timestamp_t *, uint32))
{
	MemRead8 = read8;
	MemRead16 = read16;
	MemRead32 = read32;
#ifdef V810_PROFILE
	v810kt_wrap(0, (void *)&MemRead8, (void *)&MemRead16, (void *)&MemRead32);
#endif
}

void V810_SetMemWriteHandlers(void MDFN_FASTCALL (*write8)(v810_timestamp_t *, uint32, uint8), void MDFN_FASTCALL (*write16)(v810_timestamp_t *, uint32, uint16), void MDFN_FASTCALL (*write32)(v810_timestamp_t *, uint32, uint32))
{
	MemWrite8 = write8;
	MemWrite16 = write16;
	MemWrite32 = write32;
#ifdef V810_PROFILE
	v810kt_wrap(1, (void *)&MemWrite8, (void *)&MemWrite16, (void *)&MemWrite32);
#endif
}

void V810_SetIOReadHandlers(uint8 MDFN_FASTCALL (*read8)(v810_timestamp_t *, uint32), uint16 MDFN_FASTCALL (*read16)(v810_timestamp_t *, uint32), uint32 MDFN_FASTCALL (*read32)(v810_timestamp_t *, uint32))
{
	IORead8 = read8;
	IORead16 = read16;
	IORead32 = read32;
#ifdef V810_PROFILE
	v810kt_wrap(2, (void *)&IORead8, (void *)&IORead16, (void *)&IORead32);
#endif
}

void V810_SetIOWriteHandlers(void MDFN_FASTCALL (*write8)(v810_timestamp_t *, uint32, uint8), void MDFN_FASTCALL (*write16)(v810_timestamp_t *, uint32, uint16), void MDFN_FASTCALL (*write32)(v810_timestamp_t *, uint32, uint32))
{
	IOWrite8 = write8;
	IOWrite16 = write16;
	IOWrite32 = write32;
#ifdef V810_PROFILE
	v810kt_wrap(3, (void *)&IOWrite8, (void *)&IOWrite16, (void *)&IOWrite32);
#endif
}


static inline void V810_SetFlag(uint32 n, bool condition)
{
	S_REG[PSW] &= ~n;

	if(condition)
		S_REG[PSW] |= n;
}
	
static inline void V810_SetSZ(uint32 value)
{
	V810_SetFlag(PSW_Z, !value);
	V810_SetFlag(PSW_S, value & 0x80000000);
}


#define V810_SetPREG(n, val) { P_REG[n] = val; v810_wreg = (n); }

static inline void V810_SetSREG(v810_timestamp_t *timestamp, unsigned int which, uint32 value)
{
	switch(which)
	{
	 default:	// Reserved
		//printf("LDSR to reserved system register: 0x%02x : 0x%08x\n", which, value);
		break;

         /*case ECR:      // Read-only
                break;

         case PIR:      // Read-only (obviously)
                break;

         case TKCW:     // Read-only
                break;*/

	 case EIPSW:
	 case FEPSW:
              	S_REG[which] = value & 0xFF3FF;
		break;

	 case PSW:
	      { static unsigned long n;
	        if(pcfx_env.psw_trace == 1 && (value & 0x1000) != (S_REG[PSW] & 0x1000) && n++ < 400) fprintf(stderr, "[PSW] %08x -> %08x at pc %08x\n", S_REG[PSW], value, (unsigned)V810_GetPC()); }
              	S_REG[which] = value & 0xFF3FF;
		V810_RecalcIPendingCache();
		break;

	 case EIPC:
	 case FEPC:
		S_REG[which] = value & 0xFFFFFFFE;
		break;

	 case ADDTRE:
  	        S_REG[ADDTRE] = value & 0xFFFFFFFE;
        	//printf("Address trap(unemulated): %08x\n", value);
		break;

	 case CHCW:
              	if(!(value & 0x2))
              	{
              	 if(S_REG[CHCW] & 0x2) v810_unc_word = ~0u;	/* the queue starts empty, not with words from before the cache was on */
              	 S_REG[CHCW] = 0;
              	}
              	else if(!(S_REG[CHCW] & 0x3)) S_REG[CHCW] = V810_CHCW_QUEUE(V810_GetPC());	/* on, but not for what is in the queue */

              	switch(value & 0x31)
              	{
              	 default: //printf("Undefined cache control bit combination: %08x\n", value);
                          break;

              	 case 0x00: break;

              	 case 0x01: {
                            /* a start past entry 127 clears nothing, as the manual says, also with 0xFFFF8001 (libpcfx's crt0 and
                             * loaders): C22 to C28 of pcfxengine's hardware tests (console 2026-12-27 18-17-27.mkv).  ZFighter 3D works
                             * with that because its loader is never in the cache, see V810_CHCW_QUEUE. */
                            const uint32 first = (value >> 20) & 0xFFF;
                            V810_CacheClear(first, (value >> 8) & 0xFFF);
#ifdef V810_PROFILE
                            if(v810kt_on) v810kt_cache_op(1, first, (value >> 8) & 0xFFF);
#endif
                            }
                            /* FE_game hwtest page 12 (console 2026-12-01): clearing 1 entry costs 36 clk over the LDSR, all
                             * 128 cost 295 (K2 43.1, K1 309.2 clk per LDSR; the LDSR itself 7, 13 for a clear-all) */
                            { uint32 n = (value >> 8) & 0xFFF; n = n > 128 ? 128 : n;
                              (*timestamp) += 18 + (n * 204 + 50) / 100; }	/* 34 - 16: see V810_DUMP_CLK */
                            break;

              	 case 0x10: V810_CacheDump(timestamp, value & ~0xFF);
                            break;

              	 case 0x20: V810_CacheRestore(timestamp, value & ~0xFF);
                            break;
               	}
		break;
	}
}

static inline uint32 V810_GetSREG(unsigned int which)
{
	uint32 ret;

	/*if(which != 24 && which != 25 && which >= 8)
	{
	 printf("STSR from reserved system register: 0x%02x", which);
        }*/

	/* FE_game hwtest4 Page 8 (a): reserved sysreg 30 reads 0x00000006 on real V810 silicon. */
	if(which == 30)
		return 0x00000006;

	ret = S_REG[which];
	if(which == CHCW)
		ret = (ret & 0x3) ? 0x2 : 0;	/* see V810_CHCW_QUEUE */

	return(ret);
}

/* PCFXEMU_MISALIGN=1: report every load/store whose address is not a multiple of its size (once per instruction address, the
   first 256, then a count at exit). PCFXEMU_MISALIGN=2 also stops the run at the first one (exit code 3).
   The access itself is as the V810 manual says and this core does: the low address bits are masked, loads deliver the masked word,
   stores write the masked halfword or word (FE_game hwtest2 page 1, console 2026-12-07 18-56-39.mkv); a misaligned in.h / in.w reads
   all ones (v810_oploop.inc).  But a console often raises an NMI after it: pcfxengine's hardware tests N01-N05 (console 2026-12-27
   04-15-57.mkv), 2 million loads in tight loops from misaligned addresses in RAM: 193261 NMIs for ld.w, 159870 for ld.h, 150110 and
   173698 with stores between them, 0 for the same loads from aligned addresses.  hwtest2 had 0 in 8 tries of each kind.
   A later run (18-17-27.mkv, N06-N11): one misaligned load per round of a loop has an NMI in exactly every second round.
   PCFXEMU_MISALIGN=3 raises an NMI instead of reporting (the access completes masked, then FEPC = the next instruction, FEPSW =
   PSW, FECC = FFD0, PSW NP and ID set, PC = 0xFFFFFFD0; none while NP is already set).  PCFXEMU_MISALIGN=n from 16 on does so for
   one in n of these accesses; those loops had one in 10 to 13.  Two programs were stopped by one (the zstd decoder, 2026-12-07;
   pcfxengine with Fray, 2026-12-27, FEPC = the instruction after a ld.w at 0013100D, whose register had been loaded).  What decides
   which access raises it is not known, so the default raises none. */
static int v810_misalign_mode = -1;
static unsigned long v810_misalign_count;
static uint32 v810_misalign_pcs[256];
static unsigned v810_misalign_npcs;
static void v810_misalign_report(void)
{
 if(v810_misalign_count) fprintf(stderr, "[MISALIGN] %lu misaligned accesses at %u instruction addresses\n", v810_misalign_count, v810_misalign_npcs);
}
static void v810_misalign(uint32 pc, uint32 addr, int size, const char *op)
{
 unsigned i;
 if(v810_misalign_mode < 0)
 {
  v810_misalign_mode = pcfx_env.misalign;
  if(v810_misalign_mode && v810_misalign_mode != 3 && v810_misalign_mode < 16) atexit(v810_misalign_report);
 }
 if(!v810_misalign_mode) return;
 if(v810_misalign_mode == 3 || v810_misalign_mode >= 16)
 {
  if(v810_misalign_mode >= 16 && ++v810_misalign_count % v810_misalign_mode) return;
  (void)addr; (void)size; (void)op;
  if(S_REG[PSW] & PSW_NP) return;
  S_REG[FEPC] = V810_GetPC();		/* the op has already moved PC on: the next instruction */
  S_REG[FEPSW] = S_REG[PSW];
  S_REG[ECR] = (S_REG[ECR] & 0xFFFF) | (0xFFD0u << 16);
  S_REG[PSW] |= PSW_NP | PSW_ID;
  S_REG[PSW] &= ~PSW_AE;
  V810_SetPC(0xFFFFFFD0);
  IPendingCache = 0;
  (void)pc;
  return;
 }
 v810_misalign_count++;
 for(i = 0; i < v810_misalign_npcs; i++) if(v810_misalign_pcs[i] == pc) return;
 if(v810_misalign_npcs < 256)
 {
  v810_misalign_pcs[v810_misalign_npcs++] = pc;
  fprintf(stderr, "[MISALIGN] pc %08x %s address %08x (size %d)\n", pc, op, addr, size);
 }
 if(v810_misalign_mode == 2) { fflush(stderr); exit(3); }
}
#define V810_MISALIGN_CHK(addr, size, op) do { if((addr) & ((size) - 1)) v810_misalign(RB_GETPC() - 4, (addr), (size), (op)); } while(0)

#define RB_SETPC(new_pc_raw) 										\
			  {										\
			   const uint32 new_pc = new_pc_raw;	/* So RB_SETPC(RB_GETPC()) won't mess up */	\
			   if(RB_AccurateMode)						\
			    PC = new_pc;							\
			   else									\
			   {										\
			    PC_ptr = &FastMap[(new_pc) >> V810_FAST_MAP_SHIFT][(new_pc)];		\
			    PC_base = PC_ptr - (new_pc);					\
			   }										\
			  }

#define RB_PCRELCHANGE(delta) { 				\
				if(RB_AccurateMode)		\
				 PC += (delta);			\
				else				\
				{				\
				 uint32 PC_tmp = RB_GETPC();	\
				 PC_tmp += (delta);		\
				 RB_SETPC(PC_tmp);		\
				}					\
			      }

#define RB_INCPCBY2()	{ if(RB_AccurateMode) PC += 2; else PC_ptr += 2; }
#define RB_INCPCBY4()   { if(RB_AccurateMode) PC += 4; else PC_ptr += 4; }

#define RB_DECPCBY2()   { if(RB_AccurateMode) PC -= 2; else PC_ptr -= 2; }
#define RB_DECPCBY4()   { if(RB_AccurateMode) PC -= 4; else PC_ptr -= 4; }

#if defined(PCFX_V810_ACCURATE_ONLY)
//
// Define accurate mode defines
//
#define RB_GETPC()      PC
#ifdef _MSC_VER
#define RB_RDOP(PC_offset, b) V810_RDOP(&timestamp, PC + PC_offset, b)
#else
#define RB_RDOP(PC_offset, ...) V810_RDOP(&timestamp, PC + PC_offset, ## __VA_ARGS__)
#endif

void V810_Run_Accurate(int32 MDFN_FASTCALL (*event_handler)(const v810_timestamp_t timestamp))
{
	const bool RB_AccurateMode = true;
	#define RB_ADDBT(n,o,p)
#ifdef V810_PROFILE
	#define RB_CPUHOOK(n) { v810_prof_instr((n), timestamp_rl); if(v810kt_on) v810kt_instr((n), timestamp_rl, (S_REG[CHCW] & 0x2) != 0); }
#else
	#define RB_CPUHOOK(n)
#endif

	


#define SetPREG V810_SetPREG
#define SetFlag V810_SetFlag
#define SetSZ V810_SetSZ
#define GetSREG V810_GetSREG
#define Exception V810_Exception
#include "v810_oploop.inc"
#undef SetPREG
#undef SetFlag
#undef SetSZ
#undef GetSREG
#undef Exception

	#undef RB_CPUHOOK
	#undef RB_ADDBT
}

#undef RB_GETPC
#undef RB_RDOP
#else
//
// Define fast mode defines
//
#define RB_GETPC()      	((uint32)(PC_ptr - PC_base))

#ifdef _MSC_VER
#define RB_RDOP(PC_offset, b) LoadU16_LE((uint16 *)&PC_ptr[PC_offset])
#else
#define RB_RDOP(PC_offset, ...) LoadU16_LE((uint16 *)&PC_ptr[PC_offset])
#endif

void V810_Run_Fast(int32 MDFN_FASTCALL (*event_handler)(const v810_timestamp_t timestamp))
{
	const bool RB_AccurateMode = false;
	#define RB_ADDBT(n,o,p)
	#define RB_CPUHOOK(n)

	
#define SetPREG V810_SetPREG
#define SetFlag V810_SetFlag
#define SetSZ V810_SetSZ
#define GetSREG V810_GetSREG
#define Exception V810_Exception
#include "v810_oploop.inc"
#undef SetPREG
#undef SetFlag
#undef SetSZ
#undef GetSREG
#undef Exception

	#undef RB_CPUHOOK
	#undef RB_ADDBT
}

#undef RB_GETPC
#undef RB_RDOP
#endif

v810_timestamp_t V810_Run(int32 MDFN_FASTCALL (*event_handler)(const v810_timestamp_t timestamp))
{
	Running = true;
#if defined(PCFX_V810_ACCURATE_ONLY)
	V810_Run_Accurate(event_handler);
#else
	V810_Run_Fast(event_handler);
#endif
	return(v810_timestamp);
}

void V810_Exit(void)
{
 Running = false;
}

void V810_SetEmuTrapHandler(V810_EmuTrapHandler handler)
{
 EmuTrapHandler = handler;
}

uint32 V810_GetPC(void)
{
#if defined(PCFX_V810_ACCURATE_ONLY)
  return(PC);
#else
  return(PC_ptr - PC_base);
#endif
}

void V810_SetPC(uint32 new_pc)
{
#if defined(PCFX_V810_ACCURATE_ONLY)
  PC = new_pc;
#else
  PC_ptr = &FastMap[new_pc >> V810_FAST_MAP_SHIFT][new_pc];
  PC_base = PC_ptr - new_pc;
#endif
}

uint32 V810_GetPR(const unsigned int which)
{
 //assert(which <= 0x1F);


 return(which ? P_REG[which] : 0);
}

void V810_SetPR(const unsigned int which, uint32 value)
{
 //assert(which <= 0x1F);

 if(which)
  P_REG[which] = value;
}

uint32 V810_GetSR(const unsigned int which)
{
 //assert(which <= 0x1F);

 return(V810_GetSREG(which));
}

void V810_SetSR(const unsigned int which, uint32 value)
{
 V810_SetSREG(0, which, value);
}


#define BSTR_OP_MOV dst_cache &= ~(1 << dstoff); dst_cache |= ((src_cache >> srcoff) & 1) << dstoff;
#define BSTR_OP_NOT dst_cache &= ~(1 << dstoff); dst_cache |= (((src_cache >> srcoff) & 1) ^ 1) << dstoff;

#define BSTR_OP_XOR dst_cache ^= ((src_cache >> srcoff) & 1) << dstoff;
#define BSTR_OP_OR dst_cache |= ((src_cache >> srcoff) & 1) << dstoff;
#define BSTR_OP_AND dst_cache &= ~((((src_cache >> srcoff) & 1) ^ 1) << dstoff);

#define BSTR_OP_XORN dst_cache ^= (((src_cache >> srcoff) & 1) ^ 1) << dstoff;
#define BSTR_OP_ORN dst_cache |= (((src_cache >> srcoff) & 1) ^ 1) << dstoff;
#define BSTR_OP_ANDN dst_cache &= ~(((src_cache >> srcoff) & 1) << dstoff);

static inline uint32 V810_BSTR_RWORD(v810_timestamp_t *timestamp, uint32 A)
{
 if(MemReadBus32[A >> 24])
 {
  (*timestamp) += 2;
  return(MemRead32(timestamp, A));
 }
 else
 {
  uint32 ret;

  (*timestamp) += 2;
  ret = MemRead16(timestamp, A);
 
  (*timestamp) += 2;
  ret |= MemRead16(timestamp, A | 2) << 16;
  return(ret);
 }
}

static inline void V810_BSTR_WWORD(v810_timestamp_t *timestamp, uint32 A, uint32 V)
{
 if(MemWriteBus32[A >> 24])
 {
  (*timestamp) += 2;
  MemWrite32(timestamp, A, V);
 }
 else
 {
  (*timestamp) += 2;
  MemWrite16(timestamp, A, V & 0xFFFF);

  (*timestamp) += 2;
  MemWrite16(timestamp, A | 2, V >> 16);
 }
}

/* `whole`: the operation does not use the destination's old bits (MOVBSU, NOTBSU), so a destination word that the transfer
 * fills completely is written without being read first.  NEC V810 manual table 5-13: every transfer type costs 6 clk a
 * middle word on a 32-bit bus (12 on a 16-bit one), one source read and one destination write; only the end words are read
 * back (FXGABOAD 2.9: an unaligned write reads and restores up to 3 extra bytes).  FE_game hwtest4 page 1, console capture
 * 2026-12-12: MOVBSU 1K words 12.2 clk a word aligned and 12.2 misaligned (pcfxemu with the read: 12.0 / 14.0); MOVBSU into
 * the read-only window 0xA4000000 as slow as reading it (3180..3210 vs 3180..3195 clk), not twice as slow. */
#define DO_BSTR(op, whole) { 					\
                while(len)					\
                {						\
                 if(!have_src_cache)                            \
                 {                                              \
		  have_src_cache = TRUE;			\
                  src_cache = V810_BSTR_RWORD(timestamp, src);       \
                 }                                              \
								\
		 if(!have_dst_cache)				\
		 {						\
		  have_dst_cache = TRUE;			\
		  if((whole) && !dstoff && len >= 32)		\
		   dst_cache = 0;				\
		  else						\
                   dst_cache = V810_BSTR_RWORD(timestamp, dst);      \
                 }                                              \
								\
		 op;						\
                 srcoff = (srcoff + 1) & 0x1F;			\
                 dstoff = (dstoff + 1) & 0x1F;			\
		 len--;						\
								\
		 if(!srcoff)					\
		 {                                              \
		  src += 4;					\
		  have_src_cache = FALSE;			\
		 }                                              \
								\
                 if(!dstoff)                                    \
                 {                                              \
                  V810_BSTR_WWORD(timestamp, dst, dst_cache);        \
                  dst += 4;                                     \
		  have_dst_cache = FALSE;			\
		  if((*timestamp) >= next_event_ts)		\
		   break;					\
                 }                                              \
                }						\
                if(have_dst_cache)				\
                 V810_BSTR_WWORD(timestamp, dst, dst_cache);		\
		}

static inline bool V810_Do_BSTR_Search(v810_timestamp_t *timestamp, const int inc_mul, unsigned int bit_test)
{
        uint32 srcoff = (P_REG[27] & 0x1F);
        uint32 len = P_REG[28];
        uint32 bits_skipped = P_REG[29];
        uint32 src = (P_REG[30] & 0xFFFFFFFC);
	bool found = false;

	while(len)
	{
		if(!have_src_cache)
		{
		 have_src_cache = TRUE;
		 (*timestamp)++;
		 src_cache = V810_BSTR_RWORD(timestamp, src);
		}

		/* Console (FE_game hwtest4 page 1 (b), capture 2026-12-12 hw_test/test1-6.mkv): the found bit counts as searched
		 * and r30 / r27 are left on the bit after it in the search direction.  Upward from word 0 bit 3, length 200, a 1 at
		 * bit 77: r27 14, r28 125, r29 74; downward from word 2 bit 20, length 80, the same bit: r27 12, r28 72, r29 7.
		 * The NEC V810 manual's text ("the bit address 1 bit before the 1 found") conflicts with that; its r28 ("subtracting
		 * the number of bits searched") agrees.  The word changes after bit 31 going up and after bit 0 going down. */
		const bool hit = ((src_cache >> srcoff) & 1) == bit_test;

		if(hit)
		 found = true;
		else
		 bits_skipped++;

	        srcoff = (srcoff + inc_mul * 1) & 0x1F;
	        len--;

	        if(srcoff == (inc_mul > 0 ? 0u : 0x1Fu))
		{
	         have_src_cache = FALSE;
		 src += inc_mul * 4;
		 if(!found && (*timestamp) >= next_event_ts)
		  break;
		}

		if(found)
		 break;
	}

        P_REG[27] = srcoff;
        P_REG[28] = len;
        P_REG[29] = bits_skipped;
        P_REG[30] = src;


        if(found)               // Set Z flag to 0 if the bit was found
         V810_SetFlag(PSW_Z, 0);
        else if(!len)           // ...and if the search is over, and the bit was not found, set it to 1
         V810_SetFlag(PSW_Z, 1);

        if(found)               // Bit found, so don't continue the search.
         return(false);

        return((bool)len);      // Continue the search if any bits are left to search.
}

bool V810_bstr_subop(v810_timestamp_t *timestamp, int sub_op, int arg1)
{
 (void)arg1;
 if((sub_op >= 0x10) || (!(sub_op & 0x8) && sub_op >= 0x4))
 {
  //printf("%08x\tBSR Error: %04x\n", PC,sub_op);

  V810_SetPC(V810_GetPC() - 2);
  V810_Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);

  return(false);
 }

// printf("BSTR: %02x, %02x %02x; src: %08x, dst: %08x, len: %08x\n", sub_op, P_REG[27], P_REG[26], P_REG[30], P_REG[29], P_REG[28]);

 if(sub_op & 0x08)
 {
	uint32 dstoff = (P_REG[26] & 0x1F);
	uint32 srcoff = (P_REG[27] & 0x1F);
	uint32 len =     P_REG[28];
	uint32 dst =    (P_REG[29] & 0xFFFFFFFC);
	uint32 src =    (P_REG[30] & 0xFFFFFFFC);

	switch(sub_op)
	{
	 case ORBSU: DO_BSTR(BSTR_OP_OR, 0); break;

	 case ANDBSU: DO_BSTR(BSTR_OP_AND, 0); break;

	 case XORBSU: DO_BSTR(BSTR_OP_XOR, 0); break;

	 case MOVBSU: DO_BSTR(BSTR_OP_MOV, 1); break;

	 case ORNBSU: DO_BSTR(BSTR_OP_ORN, 0); break;

	 case ANDNBSU: DO_BSTR(BSTR_OP_ANDN, 0); break;

	 case XORNBSU: DO_BSTR(BSTR_OP_XORN, 0); break;

	 case NOTBSU: DO_BSTR(BSTR_OP_NOT, 1); break;
	}

        P_REG[26] = dstoff; 
        P_REG[27] = srcoff;
        P_REG[28] = len;
        P_REG[29] = dst;
        P_REG[30] = src;

	return((bool)P_REG[28]);
 }
 /*else
 {
  printf("BSTR Search: %02x\n", sub_op);
 }*/
 return(V810_Do_BSTR_Search(timestamp, ((sub_op & 1) ? -1 : 1), (sub_op & 0x2) >> 1));
}

static inline void V810_SetFPUOPNonFPUFlags(uint32 result)
{
                 // Now, handle flag setting
                 V810_SetFlag(PSW_OV, 0);

                 if(!(result & 0x7FFFFFFF)) // Check to see if exponent and mantissa are 0
		 {
		  // If Z flag is set, S and CY should be clear, even if it's negative 0(confirmed on real thing with subf.s, at least).
                  V810_SetFlag(PSW_Z, 1);
                  V810_SetFlag(PSW_S, 0);
                  V810_SetFlag(PSW_CY, 0);
		 }
                 else
		 {
                  V810_SetFlag(PSW_Z, 0);
                  V810_SetFlag(PSW_S, result & 0x80000000);
                  V810_SetFlag(PSW_CY, result & 0x80000000);
		 }
                 //printf("MEOW: %08x\n", S_REG[PSW] & (PSW_S | PSW_CY));
}

bool V810_FPU_DoesExceptionKillResult(void)
{
 const uint32 float_exception_flags = V810_FP_get_flags();

 if(float_exception_flags & V810_FP_FLAG_RESERVED)
  return(true);

 if(float_exception_flags & V810_FP_FLAG_INVALID)
  return(false);

 // PC-FXGA software generated by FARL/GMAKER can perform harmless divide-by-zero
 // normalizations while building 3D command streams.  Hardware sets the FZD flag
 // and produces the IEEE result; it does not drop into the BIOS fatal monitor in
 // this case.
 if(float_exception_flags & V810_FP_FLAG_DIVBYZERO)
  return(false);


 // Return false here, so that the result of this calculation IS put in the output register.
 // Wrap the exponent on overflow, rather than generating an infinity.  The wrapping behavior is specified in IEE 754 AFAIK,
 // and is useful in cases where you divide a huge number
 // by another huge number, and fix the result afterwards based on the number of overflows that occurred.  Probably requires some custom assembly code,
 // though.  And it's the kind of thing you'd see in an engineering or physics program, not in a perverted video game :b).
 /*if(float_exception_flags & V810_FP_FLAG_OVERFLOW)
  return(false);*/

 return(false);
}

void V810_FPU_DoException(void)
{
 const uint32 float_exception_flags = V810_FP_get_flags();

 if(float_exception_flags & V810_FP_FLAG_RESERVED)
 {
  S_REG[PSW] |= PSW_FRO;

  V810_SetPC(V810_GetPC() - 4);
  V810_Exception(FPU_HANDLER_ADDR, ECODE_FRO);

  return;
 }

 if(float_exception_flags & V810_FP_FLAG_INVALID)
 {
  S_REG[PSW] |= PSW_FIV;
  return;
 }

 if(float_exception_flags & V810_FP_FLAG_DIVBYZERO)
 {
  S_REG[PSW] |= PSW_FZD;
  return;
 }

 if(float_exception_flags & V810_FP_FLAG_UNDERFLOW)
 {
  S_REG[PSW] |= PSW_FUD;
 }

 if(float_exception_flags & V810_FP_FLAG_INEXACT)
 {
  S_REG[PSW] |= PSW_FPR;
 }

 // FPR can be set along with overflow, so put the overflow exception handling at the end here(for V810_Exception() messes with PSW).
 //
 if(float_exception_flags & V810_FP_FLAG_OVERFLOW)
 {
  S_REG[PSW] |= PSW_FOV;

  V810_SetPC(V810_GetPC() - 4);
  V810_Exception(FPU_HANDLER_ADDR, ECODE_FOV);
 }
}

bool V810_IsSubnormal(uint32 fpval)
{
 if( ((fpval >> 23) & 0xFF) == 0 && (fpval & ((1 << 23) - 1)) )
  return(true);

 return(false);
}

static inline void V810_FPU_Math_Template(uint32 (*func)(uint32, uint32), uint32 arg1, uint32 arg2)
 {
  uint32 result;

 V810_FP_clear_flags();
 result = func(P_REG[arg1], P_REG[arg2]);

  if(!V810_FPU_DoesExceptionKillResult())
  {
   V810_SetFPUOPNonFPUFlags(result);
   V810_SetPREG(arg1, result);
  }
  V810_FPU_DoException();
}

void V810_fpu_subop(v810_timestamp_t *timestamp, int sub_op, int arg1, int arg2)
{
 const v810_timestamp_t t_op = *timestamp;
 switch(sub_op) 
 {
        // Virtual-Boy specific(probably!)
	default:
		{
		 V810_SetPC(V810_GetPC() - 4);
                 V810_Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);
		}
		break;

	case CVT_WS: 
		(*timestamp) += 5;
		{
		 uint32 result;

                 V810_FP_clear_flags();
		 result = V810_FP_itof(P_REG[arg2]);

		 if(!V810_FPU_DoesExceptionKillResult())
		 {
		  V810_SetPREG(arg1, result);
		  V810_SetFPUOPNonFPUFlags(result);
		 }
		 V810_FPU_DoException();
		}
		break;	// End CVT.WS

	case CVT_SW:
		(*timestamp) += 8;
		{
		 int32 result;

                 V810_FP_clear_flags();
		 result = V810_FP_ftoi(P_REG[arg2], false);

		 if(!V810_FPU_DoesExceptionKillResult())
		 {
		  V810_SetPREG(arg1, result);
                  V810_SetFlag(PSW_OV, 0);
                  V810_SetSZ(result);
		 }
		 V810_FPU_DoException();
		}
		break;	// End CVT.SW

	case ADDF_S: (*timestamp) += 21;	/* hwtest page 13 (console 2026-12-01): 1.5 + 1.5 = 21.1 clk */
		     V810_FPU_Math_Template(V810_FP_add, arg1, arg2);
		     break;

	case SUBF_S: (*timestamp) += 11;
		     V810_FPU_Math_Template(V810_FP_sub, arg1, arg2);
		     break;

        case CMPF_S: (*timestamp) += 6;
		     // Don't handle this like subf.s because the flags
		     // have slightly different semantics(mostly regarding underflow/subnormal results) (confirmed on real V810).
		     V810_FP_clear_flags();
                     {
		      int32 result;

		      result = V810_FP_cmp(P_REG[arg1], P_REG[arg2]);

	              if(!V810_FPU_DoesExceptionKillResult())
		      {
		       V810_SetFPUOPNonFPUFlags(result);
		      }
		      V810_FPU_DoException();
		       }
                     break;

	case MULF_S: /* hwtest page 13 (console 2026-12-01): 25 clk, 9 with a zero operand, 26 when the result underflows */
		     { const int z = !(P_REG[arg1] & 0x7FFFFFFF) || !(P_REG[arg2] & 0x7FFFFFFF);
		       V810_FPU_Math_Template(V810_FP_mul, arg1, arg2);
		       (*timestamp) += z ? 9 : 25 + !!(V810_FP_get_flags() & V810_FP_FLAG_UNDERFLOW); }
		     break;

	case DIVF_S: (*timestamp) += 43;
		     V810_FPU_Math_Template(V810_FP_div, arg1, arg2);
		     break;

	case TRNC_SW:
                (*timestamp) += 7;
                {
                 int32 result;

		 V810_FP_clear_flags();
                 result = V810_FP_ftoi(P_REG[arg2], true);

                 if(!V810_FPU_DoesExceptionKillResult())
                 {
                  V810_SetPREG(arg1, result);
		  V810_SetFlag(PSW_OV, 0);
		  V810_SetSZ(result);
                 }
		 V810_FPU_DoException();
                }
                break;	// end TRNC.SW
	}
 /* A trap (reserved operand, overflow) costs 26 clk more than V810_Exception and the handler's fetches give (hwtest page 13:
  * MULF overflow 105.5 clk = 25 + 80.5); a reserved operand traps before the operation runs (integer operands 3 x 5: 84.3 = 4 + 80.3).
  * Was 31 when fitted (81129a1); the later cache-off / ROM fetch fits made the handler's own path ~4.5 clk dearer. */
 if(sub_op == ADDF_S || sub_op == SUBF_S || sub_op == MULF_S || sub_op == DIVF_S || sub_op == CMPF_S || sub_op == CVT_SW || sub_op == TRNC_SW)
 {
  const uint32 f = V810_FP_get_flags();
  if(f & V810_FP_FLAG_RESERVED)
   (*timestamp) += 26 + 4 - (*timestamp - t_op);
  else if(f & V810_FP_FLAG_OVERFLOW)
   (*timestamp) += 26;
 }
}

// Generate exception
void V810_Exception(uint32 handler, uint16 eCode) 
{
 // V810_Exception overhead is unknown.

    //printf("V810_Exception: %08x %04x\n", handler, eCode);

    // Invalidate our bitstring state(forces the instruction to be re-read, and the r/w buffers reloaded).
    in_bstr = FALSE;
    have_src_cache = FALSE;
    have_dst_cache = FALSE;

    if(S_REG[PSW] & PSW_NP) // Fatal exception
    {
//printf("Fatal exception; Code: %08x, ECR: %08x, PSW: %08x, PC: %08x\n", eCode, S_REG[ECR], S_REG[PSW], PC);
     Halted = HALT_FATAL_EXCEPTION;
     IPendingCache = 0;
     return;
    }
    else if(S_REG[PSW] & PSW_EP)  //Double V810_Exception
    {
     S_REG[FEPC] = V810_GetPC();
     S_REG[FEPSW] = S_REG[PSW];

     S_REG[ECR] = (S_REG[ECR] & 0xFFFF) | (eCode << 16);
     S_REG[PSW] |= PSW_NP;
     S_REG[PSW] |= PSW_ID;
     S_REG[PSW] &= ~PSW_AE;

     V810_SetPC(0xFFFFFFD0);
     IPendingCache = 0;
     return;
    }
    else 	// Regular exception
    {
     S_REG[EIPC] = V810_GetPC();
     S_REG[EIPSW] = S_REG[PSW];
     v810_irq_bits <<= 1;
     memmove(v810_irq_ram_mark + 1, v810_irq_ram_mark, 31 * sizeof(uint32));
     S_REG[ECR] = (S_REG[ECR] & 0xFFFF0000) | eCode;
     S_REG[PSW] |= PSW_EP;
     S_REG[PSW] |= PSW_ID;
     S_REG[PSW] &= ~PSW_AE;

     V810_SetPC(handler);
     IPendingCache = 0;
     return;
    }
}

int V810_StateAction(StateMem *sm, int load, int data_only)
{
 uint32 *cache_tag_temp = NULL;
 uint32 *cache_data_temp = NULL;
 bool *cache_data_valid_temp = NULL;
 uint32 PC_tmp = V810_GetPC();

 int32 next_event_ts_delta = next_event_ts - v810_timestamp;

 SFORMAT StateRegs[] =
 {
  SFARRAY32(P_REG, 32),
  SFARRAY32(S_REG, 32),
  SFVARN(PC_tmp, "PC"),
  SFVAR(Halted),

  SFVAR(lastop),
  SFVARN(v810_flagset, "FlagHistoryV8"),

  SFARRAY32(cache_tag_temp, 128),
  SFARRAY32(cache_data_temp, 128 * 2),
  SFARRAYB(cache_data_valid_temp, 128 * 2),

  SFVAR(ilevel),		// Perhaps remove in future?
  SFVAR(next_event_ts_delta),

  // Bitstring stuff:
  SFVAR(src_cache),
  SFVAR(dst_cache),
  SFVAR(have_src_cache),
  SFVAR(have_dst_cache),
  SFVAR(in_bstr),
  SFVAR(in_bstr_to),

  SFEND
 };

 if(load) { v810_flagset = 0; v810_bt2 = 0; v810_busy = 0; v810_setf_post_branch = 0; v810_unc_word = ~0u; V810_ICacheTimesReset(); }  /* fallback for pre-v8 states with no flag history */
 int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, "V810", false);

 if(load)
 {
  // std::max is sanity check for a corrupted save state to not crash emulation,
  // std::min<int64>(0x7FF... is a sanity check and for the case where next_event_ts is set to an extremely large value to
  // denote that it's not happening anytime soon, which could cause an overflow if our current timestamp is larger
  // than what it was when the state was saved.
  next_event_ts = (((int64)v810_timestamp > ((int64)v810_timestamp + next_event_ts_delta > 0x7FFFFFFF ? 0x7FFFFFFF : (int64)v810_timestamp + next_event_ts_delta)) ? (int64)v810_timestamp : (((int64)v810_timestamp + next_event_ts_delta > 0x7FFFFFFF) ? 0x7FFFFFFF : (int64)v810_timestamp + next_event_ts_delta));

  V810_RecalcIPendingCache();

  V810_SetPC(PC_tmp);
 }



 return(ret);
}

#ifdef V810_PROFILE
void V810_KTUncQueue(int32_t ts, uint32_t *qaddr, int32_t *qlen, int32_t *busfree, int32_t qts[4])
{
	*qaddr = v810_unc_qaddr; *qlen = v810_unc_qlen; *busfree = (int32_t)(v810_unc_busfree - ts);
	for(int i = 0; i < 4; i++) qts[i] = (int32_t)(v810_unc_qts[i] - ts);
}
void V810_KTSnapshot(uint32_t tag[128], uint8_t valid[128][2], uint32_t *unc_word, int *bus_data, int *bt2)
{
	for(int i = 0; i < 128; i++) { tag[i] = Cache[i].tag; valid[i][0] = Cache[i].data_valid[0]; valid[i][1] = Cache[i].data_valid[1]; }
	*unc_word = v810_unc_word; *bus_data = v810_bus_data; *bt2 = v810_bt2;
}
void V810_KTBusy(int32_t par[2]) { par[0] = v810_busy; par[1] = v810_fit_busy; }
void V810_KTParams(int32_t par[8])
{
	PCFXEnv_Init();
	par[0] = v810_fit_refill; par[1] = v810_fit_unc_seq; par[2] = v810_fit_unc_data; par[3] = v810_fit_unc_io;
	par[4] = v810_fit_unc_branch; par[5] = v810_fit_irq_pre; par[6] = v810_fit_irq_post; par[7] = v810_fit_rom_wait;
}
#endif
