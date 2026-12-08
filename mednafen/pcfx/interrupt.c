/* Mednafen - Multi-system Emulator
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
#include <stdio.h>
#include <stdlib.h>
#include "pcfx.h"
#include "interrupt.h"
#include "timer.h"
#include "king.h"
#include "../state_helpers.h"

static uint16 InterruptAsserted;
static uint16 InterruptMask;
static uint16 InterruptPriority[2];

static void BuildInterruptCache(void)
{
   uint32 iwithmask = InterruptAsserted &~ InterruptMask;
   int InterruptCache = -1;
   int last_prio = -1;

   for(int level = 8; level < 16; level++)
      if(iwithmask & (1 << (15 - level)))
      {
         int tmp_prio;

         if(level >= 12)
            tmp_prio = (InterruptPriority[0] >> ((15 - level) * 3)) & 0x7;
         else
            tmp_prio = (InterruptPriority[1] >> ((11 - level) * 3)) & 0x7;

         if(tmp_prio >= last_prio)
         {
            /*if(tmp_prio == last_prio)
            {
               FXDBG("Undefined IRQ behavior: %d, %d\n", level, tmp_prio);
            }*/
            InterruptCache = 8 + tmp_prio;
            last_prio = tmp_prio;
         }
      }

   V810_SetInt(InterruptCache);
}

void PCFXIRQ_Assert(int source, bool assert)
{
   //assert(source >= 0 && source <= 7);

   { static int tr = -1; static unsigned long n; if(tr < 0) { const char *e = getenv("PCFXEMU_IRQ_TRACE"); tr = (e && *e == '1') ? 1 : ((e && *e == '2') ? 2 : 0); }
     if(tr == 1 && assert && n++ < 40) fprintf(stderr, "[IRQSRC] assert src %d mask %04x prio %04x/%04x\n", source, InterruptMask, InterruptPriority[0], InterruptPriority[1]);
     if(tr == 2 && (source == 4 || source == 5 || source == 6) && n++ >= (unsigned long)(getenv("PCFXEMU_IRQ_TRACE_FROM") ? atol(getenv("PCFXEMU_IRQ_TRACE_FROM")) : 0) && n < 100000) fprintf(stderr, "[IRQSRC] src %d %s mask %04x\n", source, assert ? "ASSERT" : "clear", InterruptMask); }
   InterruptAsserted &= ~(1 << (7 - source));

   if(assert)
      InterruptAsserted |= (1 << (7 - source));

   BuildInterruptCache();
}


/* PCFXEMU_LATE_IRQ=n: the interval timer's interrupts taken n ticks (15 clk) or more after the counter reached zero: what
 * held them off (the interrupted PC, EIPC), counted per PC, with a histogram of every timer interrupt's delay, printed at
 * exit. PCFXEMU_LATE_IRQ_LOG=k also prints the first k late ones as they come (raster line, the line position the timer
 * fired at and the one it was taken at: clk since the active picture began, 0..1364). For programs that run a per-line
 * timer (FE_game's floors): a late one writes its row's registers after KING latched them, a stray line on the screen. */
static int late_thr = -2, late_log;
static unsigned long late_hist[97], late_n, late_total, late_max;
static struct { uint32 pc; unsigned long n, maxt; } late_pc[64];
static void late_report(void)
{
   unsigned i, j;
   fprintf(stderr, "[LATE_IRQ] timer interrupts %lu, %lu taken >= %d ticks late, most %lu ticks\n", late_total, late_n, late_thr, late_max);
   { extern unsigned long KING_SALateWrites; fprintf(stderr, "[LATE_IRQ] scroll/affine writes from interrupt handlers after their line's latch (stray rows): %lu\n", KING_SALateWrites); }
   fprintf(stderr, "[LATE_IRQ] ticks: count");
   for(i = 0; i < 97; i++) if(late_hist[i]) fprintf(stderr, " %u%s:%lu", i, i == 96 ? "+" : "", late_hist[i]);
   fprintf(stderr, "\n");
   for(i = 0; i < 64; i++)
   {
      unsigned best = 64;
      for(j = 0; j < 64; j++) if(late_pc[j].n && (best == 64 || late_pc[j].n > late_pc[best].n)) best = j;
      if(best == 64) break;
      fprintf(stderr, "[LATE_IRQ] pc %08x  %lu late, most %lu ticks\n", late_pc[best].pc, late_pc[best].n, late_pc[best].maxt);
      late_pc[best].n = 0;
   }
}
void PCFXIRQ_Accepted(int level, uint32 pc, int32 timestamp)
{
   if(late_thr == -2)
   {
      const char *e = getenv("PCFXEMU_LATE_IRQ");
      late_thr = (e && *e) ? atoi(e) : -1;
      e = getenv("PCFXEMU_LATE_IRQ_LOG"); late_log = (e && *e) ? atoi(e) : 0;
      if(late_thr >= 0) atexit(late_report);
   }
   if(late_thr < 0) return;
   if(!(InterruptAsserted & ~InterruptMask & (1 << (7 - PCFXIRQ_SOURCE_TIMER)))) return;
   if(8 + (int)((InterruptPriority[1] >> ((11 - 9) * 3)) & 7) != level) return;
   {
      const int32 clk = timestamp - FXTIMER_LastFire();
      const unsigned long t = clk > 0 ? (unsigned long)clk / 15u : 0;
      unsigned i;
      late_total++;
      late_hist[t > 96 ? 96 : t]++;
      if(t > late_max) late_max = t;
      if((long)t < late_thr) return;
      late_n++;
      for(i = 0; i < 64 && late_pc[i].n && late_pc[i].pc != pc; i++) { }
      if(i < 64) { late_pc[i].pc = pc; late_pc[i].n++; if(t > late_pc[i].maxt) late_pc[i].maxt = t; }
      if(late_log > 0)
      {
         uint32 pos, line = KING_RasterAt(timestamp, &pos);
         late_log--;
         fprintf(stderr, "[LATE_IRQ] %lu ticks at pc %08x, raster %u, fired at line pos %ld, taken at %u\n", t, pc, line,
                 ((long)pos - clk % 1365 + 1365 * 2) % 1365, pos);
      }
   }
}

uint16 PCFXIRQ_Read16(uint32 A)
{
   switch(A & 0xC0)
   {
      case 0x00:
         return InterruptAsserted;
      case 0x40:
         return InterruptMask;
      case 0x80:
         return InterruptPriority[0];
      case 0xC0:
         return InterruptPriority[1];
   }

   return 0;
}

uint8 PCFXIRQ_Read8(uint32 A)
{
   return(PCFXIRQ_Read16(A&~1) >> ((A & 1) * 8));
}

void PCFXIRQ_Write16(uint32 A, uint16 V)
{
   // printf("IRQ Controller Write: %08x %04x\n", A, V);
   //
   switch(A & 0xC0)
   {
      case 0x00:
//         puts("Address error clear");
         break;
      case 0x40:
         InterruptMask = V & 0x7F;
         BuildInterruptCache();
         break;

      case 0x80:
         if(InterruptMask == 0x7F)
         {
            InterruptPriority[0] = V & 0xFFF;
            BuildInterruptCache();
         }
         break;

      case 0xC0:
         if(InterruptMask == 0x7F)
         {
            InterruptPriority[1] = V & 0x1FF;
            BuildInterruptCache();
         }
         break;
   }
}

int PCFXIRQ_StateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFVAR(InterruptAsserted),
      SFVAR(InterruptMask),
      SFARRAY16(InterruptPriority, 2),
      SFEND
   };

   int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, "IRQ", false);

   if(load)
      BuildInterruptCache();

   return(ret);
}


void PCFXIRQ_Reset(void)
{
   InterruptAsserted = 0;
   InterruptMask = 0xFFFF;

   InterruptPriority[0] = 0;
   InterruptPriority[1] = 0;

   BuildInterruptCache();
}

