#include "../../mednafen/pcfx/pcfx_env.h"
#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <stdbool.h>
#include <strings.h>
#include <ctype.h>
#include <limits.h>
#if !defined(_WIN32) || !defined(PCFX_EXTERNAL_FRONTEND)
#include <libgen.h>
#if !defined(_WIN32) && !defined(PCFX_WASM)
#include <dirent.h>
#include <sys/stat.h>
#endif
#endif
#define _BSD_SOURCE
#include <sys/time.h>

#ifdef _MSC_VER

#endif


#include "mednafen/mednafen.h"
#include "mednafen/git.h"
#include "mednafen/md5.h"


#include "mednafen/pcfx/pcfx.h"
#include "mednafen/pcfx/soundbox.h"
#include "mednafen/pcfx/input.h"
#include "mednafen/pcfx/king.h"
#include "mednafen/pcfx/timer.h"
#include "mednafen/pcfx/interrupt.h"
#include "mednafen/hw_cpu/v810/v810_cpu.h"
#include "mednafen/hw_cpu/v810/v810_ktrace.h"
#include "mednafen/pcfx/rainbow.h"
#ifdef HAVE_HUC6273
#include "mednafen/pcfx/huc6273.h"
#endif
#include "mednafen/cdrom/scsicd.h"
#include "mednafen/cdrom/cdromif.h"
#include "pcfx_game_patches.h"
#include "pcfx_hle_bios.h"
#include "mednafen/md5.h"
#include "mednafen/clamp.h"
#include "mednafen/state_helpers.h"



#include "video_blit.h"
#include "sound_output.h"
#include "input_emu.h"
#include "main.h"
#include "shared.h"
#include "menu.h"
#include "config.h"

char GameName_emu[256];
uint8_t exit_vb = 0;
extern uint32_t emulator_state;

static char pcfx_base_directory[2048];
static char pcfx_save_directory[2048];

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

/* FIXME:  soundbox, vce, vdc, rainbow, and king store wait states should be 4, not 2, but V810 has write buffers which can mask wait state penalties.
  This is a hack to somewhat address the issue, but to really fix it, we need to handle write buffer emulation in the V810 emulation core itself.
*/

typedef struct CDIFList
{
   CDIF* items[16];
   unsigned count;
} CDIFList;

static void CDIFList_Clear(CDIFList* list)
{
   if(!list) return;
   for(unsigned i = 0; i < list->count; i++)
   {
      if(list->items[i])
         CDIF_Close_C(list->items[i]);
      list->items[i] = NULL;
   }
   list->count = 0;
}

static int CDIFList_Push(CDIFList* list, CDIF* cdif)
{
   if(!list || !cdif || list->count >= 16) return 0;
   list->items[list->count++] = cdif;
   return 1;
}

static CDIFList *cdifs = NULL;
static bool CD_TrayOpen;
static int CD_SelectedDisc;	// -1 for no disc


static uint8 *BIOSROM = NULL; 	// 1MB
static uint8 *RAM = NULL; 	// 2MB
static void PCFX_PIOCloseAll(void);
static bool PCFX_PIOTrap(uint32 trap_id);

static uint32 RAM_LPA;		// Last page access (instruction fetch, loads and stores share the one open page)
static v810_timestamp_t RAM_WrDone;	// when the posted DRAM write in flight completes
extern int v810_ifetch_flag, v810_bus_data, v810_fit_rom_wait;
extern uint32 v810_ram_data_n;
/* DRAM timing, measured on a real console (DIAG12 K16/K17, 2026-11-13, StarSoldier3D hwtests/16..19.png):
 *  - page = 2 KB (loads 256 B..1 KB apart: no cost, 2 KB and more: +6.1 clk per pair = two page changes),
 *  - a page change costs 3 clk (K17 load pairs 3.05, K16 refill after a load from another page 3.05, cache-off fetch 2.85),
 *  - instruction fetch shares the open page with data (K17 cache OFF: ld.w from another page +5.7 clk = 2 changes),
 *  - stores are posted: the CPU goes on while the write occupies the DRAM for 2 clk (+3 with a page change, and the
 *    store moves the open page: K17 'st X; ld Y' = 14.0 vs 'st X; ld X' = 8.0).  A second store waits for the first
 *    (K17 st;k nop;st 8K apart: 10.1 at k=0, 10.4 at k=2, hidden from k=4), and a read that finds a write in flight
 *    waits for it plus a 2-clk turnaround (K17 'st X; ld X' 8.0 vs 'ld X; ld X' 5.0). */
/* The once-a-line bus hold (docs/BUS_HOLD_MODEL.md).  FE_game hwtest page 11 (console 2026-12-01 12-14-46.mkv,
 * tests/fe_hwt_p11_test.py) times single accesses in a stopwatch loop: the console holds the bus once a line, in the display
 * as in the vertical blank, for ~22 clk at KING line position ~1115 (inside the horizontal blank: the picture is 0..1023 of
 * 1365).  Read as the main-RAM DRAM refresh, timed off KING's HSYNC like KING's own KRAM refresh (C6272_2 3.2.3: 5 refreshes
 * every horizontal blank): ~4 CAS-before-RAS rows a line, 263 x 4 >= the 1024 rows a 4 Mbit DRAM needs every 16 ms.  This is
 * an inference from the timing, not a documented fact.  It holds RAM stores on the DRAM side, cache-off fetches, the 0xFC0
 * timer and the data return of KING-bus reads; not RAM loads, not posted KING-bus writes (mask below).  It replaces
 * KING_IOHold's window at position 330 (king.c, now off by default), which page 11 shows the console does not have.
 * A loop that touches the bus every pass phase-locks to the hold: each line is j passes plus one wait of 1365 - j*P, so
 * page 11's held counts, T1 / page 12 'gap' torn counts and T5 irq counts follow each loop's exact period to the clock.
 * PCFX_BUSHOLD_W (22; 0 turns it off), PCFX_BUSHOLD_R (1115), PCFX_BUSHOLD_MASK:
 *   1 RAM loads  2 RAM stores (CPU)  4 RAM stores (DRAM side)  8 cache-off / refill fetches  16 KING-bus reads (before)
 *   32 KING-bus writes  64 system board reads (timer)  128 system board writes  0x100 KING-bus reads (the data's return)
 * 0x14C fits page 11 best and keeps T4.  Base costs fitted with it (page 11), each with a knob:
 *   PCFX_TIMER_EXTRA=1   a 0xFC0 timer read right behind another bus access costs 4 clk, not 3 (see TIMER_NEAR; page 11 'tmr' 21.3)
 *   PCFX_KSWITCH_R=3     a KING-bus read right after a RAM / system board access costs 3 more (page 11 tets/ksta/vdc 29.5)
 *   PCFX_IODRAIN         an I/O read waits until the posted I/O writes have drained (default 3) */
extern v810_timestamp_t KING_LineZeroTS;
static int BusHoldR = -1, BusHoldW = 0, BusHoldClose = 1, BusHoldMask = 0x14C;
static int IODrain = 0, TimerExtra = 0, KingSwitchR = 0, BusLastKING = 0;
/* A KING-bus read that starts after the I/O bus has been idle KReadIdle clk or more hands its data to the CPU KReadFirst clk
 * after it samples; one close behind another KING-bus access does not.  FE_game hwtest6 page 1 (console 2026-12-12
 * 22-01-42.mkv): 'in.h 0x300; d nops; in.h 0x300' tears and takes clk a pair exactly as this emulator did with d+1 nops, for
 * every d 0..10 (d=2: 33.30 clk, 0 torn; d=7: 38.46 clk, 115 torn / emulator d=8: 38.46, 116): one clk more between the two
 * samples and one more a pass, so it is the first read's (~19 clk after the last one), not the second's (3..13 clk).
 * PCFX_KREAD_FIRST=1 turns it on.  Off since the CPU's loops have the clock a pass that this stood for (v810_fit_busy).  With the bus hold it fits hwtest6's TORN table (clk/pair within 0.35 clk over d=0..10). */
static int IOWQ = 1;
static int KReadFirst = 0, KReadIdle = 16, KReadPend = 0;
static v810_timestamp_t KBusLastEnd = -0x20000000, TimerLast = -0x20000000;
static v810_timestamp_t RAM_LastTS;	/* the last DRAM cycle, to see whether a hold (refresh) came between */
static v810_timestamp_t BH_LineZero, BH_FreeLo = 1, BH_FreeHi = 0, BH_Start;
static void BusHoldInit(void)
{
 BH_FreeLo = 1; BH_FreeHi = 0;
 BusHoldR = pcfx_env.bushold_r; BusHoldW = pcfx_env.bushold_w; BusHoldMask = pcfx_env.bushold_mask; BusHoldClose = pcfx_env.bushold_close;
 IODrain = pcfx_env.iodrain;	/* an I/O read waits for the queued writes, then 2 clk: FE_game hwtest3 (2026-12-08) */
 TimerExtra = pcfx_env.timer_extra; KingSwitchR = pcfx_env.kswitch_r;
 KReadFirst = pcfx_env.kread_first; KReadIdle = pcfx_env.kread_idle; IOWQ = pcfx_env.io_wq;
}
/* `ts` moved past the hold if a bus cycle starting then would fall in it; *start = when the last hold began */
/* The free stretch of the line found by the last call, [BH_FreeLo, BH_FreeHi), valid while KING_LineZeroTS is BH_LineZero:
   a cycle starting in it is not held and its hold began at BH_Start (= BH_FreeLo - BusHoldW).  Saves the modulo on most of
   the ~100 RAM / bus accesses a line; same result as the full computation. */
static inline v810_timestamp_t PCFX_BusHoldAt(v810_timestamp_t ts, v810_timestamp_t *start)
{
 if(MDFN_LIKELY(ts >= BH_FreeLo && ts < BH_FreeHi && KING_LineZeroTS == BH_LineZero))
 {
  if(start) *start = BH_Start;
  return ts;
 }
 int32 into = (int32)(ts - KING_LineZeroTS - BusHoldR) % 1365;
 if(into < 0) into += 1365;
 if(into < BusHoldW) { ts += BusHoldW - into; into = BusHoldW; }
 BH_LineZero = KING_LineZeroTS;
 BH_Start = ts - into;
 BH_FreeLo = BH_Start + BusHoldW;
 BH_FreeHi = BH_Start + 1365;
 if(start) *start = BH_Start;
 return ts;
}
#define BUSHOLDC(c)	{ if(BusHoldR < 0) BusHoldInit(); if(BusHoldW > 0 && (BusHoldMask & (c))) (*timestamp) = PCFX_BusHoldAt(*timestamp, NULL); }
#define KPOSTHOLD	{ if(BusHoldW > 0 && (BusHoldMask & 0x100)) (*timestamp) = PCFX_BusHoldAt(*timestamp, NULL); }
#define KBUSA(A)	((A) >= 0x300 && (A) <= 0x6FF)
#define KBUS_R		{ if(!BusLastKING) (*timestamp) += KingSwitchR; BusLastKING = 1; \
		  KReadPend = ((*timestamp) - KBusLastEnd >= KReadIdle) ? KReadFirst : 0; }
#define KBUS_RDONE	{ KBusLastEnd = (*timestamp); (*timestamp) += KReadPend; KReadPend = 0; }
#define KBUS_W		{ BusLastKING = 1; KBusLastEnd = (*timestamp); }
#define OBUS		{ BusLastKING = 0; }
/* TimerExtra only for a timer read right behind another bus access (a store, an I/O write that it waited for, a KING-bus or timer read): page 11's
 * 'tmr' and 'wsk'.  The stopwatch read at the top of its loops ('-' 12.1 clk) has none: its extra clk was the loop's (v810_fit_busy). */
#define TIMER_NEAR	{ if((*timestamp) - RAM_WrDone <= 3 || (*timestamp) - 3 - TimerLast <= 1 || (*timestamp) - 3 - KBusLastEnd <= 1 || KING_IOBusDrain((*timestamp) - 3)) (*timestamp) += TimerExtra; \
			  TimerLast = (*timestamp); }
/* The board's write buffer sits in front of the whole bus: an I/O cycle (KING bus or system board) waits until the posted DRAM
 * writes have finished, then IOWQ - 1 clk (PCFX_IO_WQ, 0: off).  Hwtest page 11 'tsel' (stopwatch, st.h, out.h 0x300):
 * 13.0 -> 14.2 clk a pass (console 14.2); 'wsk' 35.0 -> 36.3 (37.6).  See docs/BUS_HOLD_MODEL.md. */
#define IO_WQWAIT	{ if(IOWQ > 0 && (*timestamp) < RAM_WrDone) (*timestamp) = RAM_WrDone + (IOWQ - 1); }
/* IN_B / IN_H add 3 clk before calling the port read handler (whereas OUT_B / OUT_H add 1).  For glue reads (0xFC0 timer,
 * etc.), check posted DRAM writes 2 clk earlier at T1 (matching PC-FX_MiSTer's necv810_bus_engine.sv + ga_bus.sv: every
 * non-store cycle drains the posted write buffer at T1).  Fixes hwtest p11 'tmr' (st.h; in.h 0xFC0) 20.3 -> 21.3 clk (HW 21.3)
 * while preserving the fitted kswitch_r=3 cost on HuC I/O bus reads (tets/ksta/vdc 29.4..29.5) and fe_lab P2 raster IRQ (0.0). */
#define IO_WQWAIT_R	{ if(IOWQ > 0 && (*timestamp) - 2 < RAM_WrDone) (*timestamp) = RAM_WrDone + 2 + (IOWQ - 1); }
#define BUSHOLD_R	{ if(KBUSA(A & 0xFFF) || (A) >= 0xA0000000) { IO_WQWAIT } else { IO_WQWAIT_R } \
		  v810_bus_data = 2; KT_SIDE(flags, KT_F_PORT) BUSHOLDC(KBUSA(A & 0xFFF) || (A) >= 0xA0000000 ? 16 : 64) \
		  if(IODrain) { const uint32 dw_ = KING_IOBusDrain((*timestamp) - (IODrain - 1)); (*timestamp) += dw_; KT_SIDE(flags, KT_F_DRAIN) KT_SIDE(drainw, dw_) } }
#define BUSHOLD_W	{ IO_WQWAIT v810_bus_data = 2; KT_SIDE(flags, KT_F_PORT) BUSHOLDC(KBUSA(A & 0xFFF) || (A) >= 0xA0000000 ? 32 : 128) }
/* a DRAM cycle: held like any bus cycle, and a hold since the last DRAM cycle closed the open page */
#define RAMHOLD	\
{					\
  if(BusHoldR < 0) BusHoldInit();	\
  if(BusHoldW > 0)			\
  {					\
   v810_timestamp_t hs;			\
   const v810_timestamp_t h_ = PCFX_BusHoldAt(*timestamp, &hs); \
   if(BusHoldMask & (v810_ifetch_flag ? 8 : 1)) (*timestamp) = h_; \
   if(BusHoldClose && RAM_LastTS < hs) RAM_LPA = 1; \
   RAM_LastTS = (*timestamp);		\
  }					\
}
#define RAM_PAGE_PEN	3
#define RAM_WRITE_CLK	2
#define RAM_TURN_CLK	2

static const int RAM_PageSize = 2048;
static const int RAM_PageNOTMask = ~(RAM_PageSize - 1);

static uint16 Last_VDC_AR[2];

#ifdef HAVE_HUC6273
static bool WantHuC6273 = false;
static bool AllowHuC6273 = true;

void PCFX_SetHuC6273Enabled(bool enabled)
{
 AllowHuC6273 = enabled;
 WantHuC6273 = enabled;
}

bool PCFX_GetHuC6273Enabled(void)
{
 return AllowHuC6273;
}

bool PCFX_HuC6273Active(void)
{
 return WantHuC6273 && AllowHuC6273;
}

static void PCFX_ApplyHuC6273Presence(void)
{
 /* The HuC6273/Aurora is an optional 3D device, not a BIOS-mode side effect.
  * Frontends expose it as a separate 3D-chip toggle, so explicit PC-FX and
  * explicit PC-FXGA modes must not implicitly force it off or on.  BIOS mode
  * selection only chooses the boot ROM and related startup path; this flag
  * controls whether the I/O/memory mapped 3D chip is visible to software. */
 WantHuC6273 = AllowHuC6273;
}
#endif

typedef enum PCFXBIOSKind
{
 PCFX_BIOS_UNKNOWN = 0,
 PCFX_BIOS_CONSOLE_100,
 PCFX_BIOS_CONSOLE_101,
 PCFX_BIOS_FXGA,
 PCFX_BIOS_HLE
} PCFXBIOSKind;

static PCFXBIOSKind CurrentBIOSKind = PCFX_BIOS_UNKNOWN;
static char CurrentBIOSPath[512];
static char CurrentBIOSMD5[33];

/* Optional in-memory patches for the original PC-FX console BIOS.
 * Patch data is derived from PC-FX_Bios_Patches by pcfx-devel, MIT licensed.
 * They are applied only to known 1MB PC-FX console BIOS dumps after loading
 * the BIOS into emulator memory; the file on disk is never modified. */
static uint32 PCFXBIOSPatchFlags = 0;

#ifdef PCFX_ADPCM_COMPAT_OPTIONS
static int PCFXADPCMBuggyCodecMode = PCFX_ADPCM_BUGGY_AUTO;
static bool PCFXADPCMSuppressResetClicks = true;
static bool PCFXADPCMGameNeedsBuggyCodec = false;
#endif

void PCFX_SetBIOSPatches(uint32_t flags)
{
 PCFXBIOSPatchFlags = flags & (PCFX_BIOS_PATCH_SHORTINTRO | PCFX_BIOS_PATCH_ENGLISH | PCFX_BIOS_PATCH_AUTOLAUNCH);
}

uint32_t PCFX_GetBIOSPatches(void)
{
 return PCFXBIOSPatchFlags;
}

#ifdef PCFX_ADPCM_COMPAT_OPTIONS
static void PCFX_ApplyADPCMCompatOptions(void)
{
 bool emulate_buggy_codec = false;
 if(PCFXADPCMBuggyCodecMode == PCFX_ADPCM_BUGGY_ON)
  emulate_buggy_codec = true;
 else if(PCFXADPCMBuggyCodecMode == PCFX_ADPCM_BUGGY_AUTO)
  emulate_buggy_codec = PCFXADPCMGameNeedsBuggyCodec;
 SoundBox_SetADPCMOptions(emulate_buggy_codec, PCFXADPCMSuppressResetClicks);
}

void PCFX_SetADPCMOptions(bool emulate_buggy_codec, bool suppress_channel_reset_clicks)
{
 PCFXADPCMBuggyCodecMode = emulate_buggy_codec ? PCFX_ADPCM_BUGGY_ON : PCFX_ADPCM_BUGGY_OFF;
 PCFXADPCMSuppressResetClicks = suppress_channel_reset_clicks;
 PCFX_ApplyADPCMCompatOptions();
}

void PCFX_SetADPCMCompatOptions(int buggy_codec_mode, bool suppress_channel_reset_clicks)
{
 if(buggy_codec_mode < PCFX_ADPCM_BUGGY_AUTO || buggy_codec_mode > PCFX_ADPCM_BUGGY_ON)
  buggy_codec_mode = PCFX_ADPCM_BUGGY_AUTO;
 PCFXADPCMBuggyCodecMode = buggy_codec_mode;
 PCFXADPCMSuppressResetClicks = suppress_channel_reset_clicks;
 PCFX_ApplyADPCMCompatOptions();
}

int PCFX_GetADPCMBuggyCodecMode(void)
{
 return PCFXADPCMBuggyCodecMode;
}

bool PCFX_GetADPCMEmulateBuggyCodec(void)
{
 return SoundBox_GetADPCMEmulateBuggyCodec();
}

bool PCFX_GetADPCMSuppressChannelResetClicks(void)
{
 return SoundBox_GetADPCMSuppressChannelResetClicks();
}
#endif

void PCFX_SetCDSpeed(uint_fast32_t speed)
{
 MDFN_SetPCFXCDSpeed(speed);
 SCSICD_SetTransferRate(153600 * setting_cd_speed);
}

uint_fast32_t PCFX_GetCDSpeed(void)
{
 return MDFN_GetPCFXCDSpeed();
}

extern int KING_PaletteDotsOverride;
void PCFX_SetPaletteDots(bool enabled)
{
 KING_PaletteDotsOverride = enabled ? 1 : 0;
}

void PCFX_SetSeekAudioDelay(bool enabled)
{
 MDFN_SetPCFXSeekAudioDelay(enabled ? 1 : 0);
}

bool PCFX_GetSeekAudioDelay(void)
{
 return MDFN_GetPCFXSeekAudioDelay() != 0;
}


static const uint8 PCFX_BIOS_PATCH_ENGLISH_DATA[499] =
{
 0x18, 0x14, 0x4D, 0x75, 0x73, 0x69, 0x63, 0x20, 0x20, 0x43, 0x44, 0x20, 0x20, 0x4C, 0x6F, 0x61,
 0x64, 0x65, 0x64, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x18, 0x20, 0x20, 0x50, 0x43, 0x2D, 0x46,
 0x58, 0x20, 0x20, 0x43, 0x44, 0x2D, 0x52, 0x4F, 0x4D, 0x20, 0x20, 0x4C, 0x6F, 0x61, 0x64, 0x65,
 0x64, 0x20, 0x20, 0x20, 0x20, 0x00, 0x1C, 0x50, 0x68, 0x6F, 0x74, 0x6F, 0x20, 0x20, 0x43, 0x44,
 0x20, 0x20, 0x4C, 0x6F, 0x61, 0x64, 0x65, 0x64, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00,
 0x20, 0x20, 0x50, 0x43, 0x20, 0x20, 0x45, 0x6E, 0x67, 0x69, 0x6E, 0x65, 0x20, 0x20, 0x43, 0x44,
 0x2D, 0x52, 0x4F, 0x4D, 0x20, 0x20, 0x4C, 0x6F, 0x61, 0x64, 0x65, 0x64, 0x00, 0x07, 0x18, 0x20,
 0x20, 0x4E, 0x6F, 0x74, 0x20, 0x20, 0x61, 0x20, 0x20, 0x50, 0x43, 0x2D, 0x46, 0x58, 0x20, 0x20,
 0x43, 0x44, 0x2D, 0x52, 0x4F, 0x4D, 0x20, 0x20, 0x20, 0x00, 0x18, 0x50, 0x6C, 0x65, 0x61, 0x73,
 0x65, 0x20, 0x20, 0x49, 0x6E, 0x73, 0x65, 0x72, 0x74, 0x20, 0x20, 0x44, 0x69, 0x73, 0x63, 0x20,
 0x20, 0x31, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x18, 0x20, 0x50, 0x6C, 0x65, 0x61,
 0x73, 0x65, 0x20, 0x20, 0x49, 0x6E, 0x73, 0x65, 0x72, 0x74, 0x20, 0x20, 0x44, 0x69, 0x73, 0x63,
 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x10, 0x13, 0x50, 0x6C, 0x65, 0x61, 0x73, 0x65,
 0x20, 0x20, 0x43, 0x6C, 0x6F, 0x73, 0x65, 0x20, 0x20, 0x4C, 0x69, 0x64, 0x20, 0x20, 0x20, 0x20,
 0x00, 0x1C, 0x1C, 0x4C, 0x6F, 0x61, 0x64, 0x69, 0x6E, 0x67, 0x20, 0x2E, 0x2E, 0x2E, 0x20, 0x20,
 0x20, 0x20, 0x20, 0x00, 0x0E, 0x43, 0x68, 0x65, 0x63, 0x6B, 0x69, 0x6E, 0x67, 0x20, 0x20, 0x44,
 0x69, 0x73, 0x63, 0x20, 0x20, 0x46, 0x6F, 0x72, 0x6D, 0x61, 0x74, 0x20, 0x20, 0x20, 0x20, 0x20,
 0x20, 0x00, 0x18, 0x20, 0x20, 0x4E, 0x6F, 0x74, 0x20, 0x20, 0x61, 0x20, 0x20, 0x50, 0x43, 0x2D,
 0x46, 0x58, 0x20, 0x20, 0x43, 0x44, 0x2D, 0x52, 0x4F, 0x4D, 0x20, 0x20, 0x20, 0x20, 0x00, 0x10,
 0x13, 0x55, 0x6E, 0x61, 0x62, 0x6C, 0x65, 0x20, 0x20, 0x54, 0x6F, 0x20, 0x20, 0x4C, 0x6F, 0x61,
 0x64, 0x20, 0x20, 0x44, 0x69, 0x73, 0x63, 0x00, 0x18, 0x18, 0x20, 0x20, 0x50, 0x6C, 0x65, 0x61,
 0x73, 0x65, 0x20, 0x20, 0x53, 0x65, 0x6C, 0x65, 0x63, 0x74, 0x00, 0x18, 0x18, 0x43, 0x44, 0x2F,
 0x43, 0x44, 0x2D, 0x47, 0x20, 0x20, 0x50, 0x6C, 0x61, 0x79, 0x65, 0x72, 0x20, 0x20, 0x20, 0x20,
 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x1C, 0x10, 0x50, 0x68, 0x6F, 0x74, 0x6F, 0x20, 0x20,
 0x43, 0x44, 0x20, 0x20, 0x50, 0x6C, 0x61, 0x79, 0x65, 0x72, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
 0x00, 0x18, 0x18, 0x4C, 0x6F, 0x61, 0x64, 0x20, 0x20, 0x50, 0x43, 0x2D, 0x46, 0x58, 0x20, 0x20,
 0x44, 0x69, 0x73, 0x63, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x18, 0x10,
 0x46, 0x69, 0x6C, 0x65, 0x20, 0x20, 0x4D, 0x61, 0x69, 0x6E, 0x74, 0x65, 0x6E, 0x61, 0x6E, 0x63,
 0x65, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x18, 0x18, 0x10, 0x43, 0x68, 0x61, 0x6E, 0x67,
 0x65, 0x20, 0x20, 0x44, 0x69, 0x73, 0x63, 0x00, 0x10, 0x10, 0x50, 0x6C, 0x65, 0x61, 0x73, 0x65,
 0x20, 0x20, 0x43, 0x68, 0x61, 0x6E, 0x67, 0x65, 0x20, 0x20, 0x44, 0x69, 0x73, 0x63, 0x20, 0x20,
 0x20, 0x20, 0x20
};

static void PCFX_BIOSPatchCopy(uint32 offset, const uint8* data, uint32 size)
{
 if(!BIOSROM || !data || !size)
  return;
 if(offset >= 1024 * 1024 || size > (1024 * 1024) - offset)
  return;
 memcpy(BIOSROM + offset, data, size);
}

static void PCFX_BIOSPatchByte(uint32 offset, uint8 value)
{
 PCFX_BIOSPatchCopy(offset, &value, 1);
}

static void PCFX_ApplyBIOSPatchesToLoadedROM(void)
{
 if(!BIOSROM)
  return;

 /* These offsets are valid for the known original console BIOS revisions.
  * Do not apply them to the PC-FXGA BIOS or to unknown 1MB images. */
 if(CurrentBIOSKind != PCFX_BIOS_CONSOLE_100 && CurrentBIOSKind != PCFX_BIOS_CONSOLE_101)
  return;

 if(PCFXBIOSPatchFlags & PCFX_BIOS_PATCH_SHORTINTRO)
 {
  static const uint8 p0[4] = { 0x00, 0xAC, 0x0E, 0x02 };
  static const uint8 p1[4] = { 0xE3, 0x40, 0xE3, 0x40 };
  PCFX_BIOSPatchCopy(0x003C98, p0, sizeof(p0));
  PCFX_BIOSPatchCopy(0x003EDA, p1, sizeof(p1));
  PCFX_BIOSPatchByte(0x003F26, 0x02);
 }

 if(PCFXBIOSPatchFlags & PCFX_BIOS_PATCH_ENGLISH)
  PCFX_BIOSPatchCopy(0x009438, PCFX_BIOS_PATCH_ENGLISH_DATA, sizeof(PCFX_BIOS_PATCH_ENGLISH_DATA));

 if(PCFXBIOSPatchFlags & PCFX_BIOS_PATCH_AUTOLAUNCH)
  PCFX_BIOSPatchByte(0x004171, 0x00);
}

enum
{
 PCFX_SYSTEM_MODE_PCFX = 0,
 PCFX_SYSTEM_MODE_FXGA = 1,
 PCFX_SYSTEM_MODE_AUTO = 2
};

/* HLE BIOS mode: 0 = auto (real BIOS, fallback to HLE if missing), 1 = force HLE, 2 = real BIOS only */
static int PCFXHLEBIOSMode = 0;
static int PCFX_EffectiveHLEBIOSMode(void)
{
 if(PCFXHLEBIOSMode == 1 || PCFXHLEBIOSMode == 2)
  return PCFXHLEBIOSMode;
 if(pcfx_env.hle_bios == 1 || pcfx_env.hle_bios == 2)
  return pcfx_env.hle_bios;
 return 0;
}
void PCFX_SetHLEBIOSMode(int mode)
{
 if(mode < 0 || mode > 2)
  mode = 0;
 PCFXHLEBIOSMode = mode;
}
int PCFX_GetHLEBIOSMode(void) { return PCFXHLEBIOSMode; }
bool PCFX_IsUsingHLEBIOS(void) { return CurrentBIOSKind == PCFX_BIOS_HLE; }

static CDIF *PCFX_HLE_GetCD(void)
{
 if(cdifs && CD_SelectedDisc >= 0 && !CD_TrayOpen)
  return cdifs->items[CD_SelectedDisc];
 return NULL;
}

static int PCFXSystemMode = PCFX_SYSTEM_MODE_PCFX;
static int PCFX_NormalizeSystemMode(int mode)
{
 if(mode == PCFX_SYSTEM_MODE_FXGA || mode == PCFX_SYSTEM_MODE_AUTO)
  return mode;
 return PCFX_SYSTEM_MODE_PCFX;
}
void PCFX_SetSystemMode(int mode) { PCFXSystemMode = PCFX_NormalizeSystemMode(mode); }
void PCFX_SetPreferFXGABIOS(bool enabled) { PCFX_SetSystemMode(enabled ? PCFX_SYSTEM_MODE_FXGA : PCFX_SYSTEM_MODE_PCFX); }
static bool PCFX_SystemModeForcesFXGA(void) { return PCFXSystemMode == PCFX_SYSTEM_MODE_FXGA; }
static bool PCFX_SystemModeIsAuto(void) { return PCFXSystemMode == PCFX_SYSTEM_MODE_AUTO; }

static bool LoadingHuEXE = false;
static bool PendingHuEXEUpload = false;
static unsigned PendingHuEXEUploadFrames = 0;
static uint32 PendingHuEXEStartPC = 0;
static uint8* PendingHuEXEImage = NULL;
static size_t PendingHuEXEImageSize = 0;
/* Companion HuEXEs the program's START.BAT loads before it (see
 * HuEXE_ReadStartBatch), in load order. */
enum { PCFX_HUEXE_MAX_PRELOADS = 8 };
static uint8* PendingHuEXEPreload[PCFX_HUEXE_MAX_PRELOADS];
static size_t PendingHuEXEPreloadSize[PCFX_HUEXE_MAX_PRELOADS];
static unsigned PendingHuEXEPreloadCount = 0;

#ifndef PCFXGA_HUEXE_UPLOAD_DELAY_FRAMES
#define PCFXGA_HUEXE_UPLOAD_DELAY_FRAMES 120
#endif

//static 
VDC *fx_vdc_chips[2];

static uint16 BackupControl;
static uint8 SaveRAM[2 * 0x8000]; // BackupRAM + ExBackupRAM
static uint8* BackupRAM = (uint8*)(SaveRAM + (0x8000 * 0));
static uint8* ExBackupRAM = (uint8*)(SaveRAM + (0x8000 * 1));
static int ExBackupPlugged = 1;      // 0: no FX-BMP in the slot (headless --no-fxbmp)
#define EXBRAM_PLUGGED ExBackupPlugged
static uint8 ExBusReset; // I/O Register at 0x0700

static bool PCFX_HLE_FXBMPPlugged(void)
{
 return ExBackupPlugged != 0;
}

static void PCFX_HLE_InitHardware(void)
{
 /* Match sys_init() / irq_init() / boot_exec() state so games start cleanly. */
 static const uint16 vdc_init_regs[12] = {
  0x0000, 0x0000, 0x0000, 0x0000, /* CR, RCR, BXR, BYR */
  0x0050, 0x0202, 0x041F, 0x1102, /* MWR, HSR, HDR, VPR */
  0x00EF, 0x0002, 0x0000, 0x0000  /* VDW, VCR, DCR, SOUR */
 };
 ExBusReset = 0;
 BackupControl = 0;

 /* vdc_init(DEV70A) / vdc_init(DEV70B) */
 for(int chip = 0; chip < 2; chip++)
 {
  for(int r = 0; r < 12; r++)
  {
   VDC_Write16(fx_vdc_chips[chip], false, (uint16)(5 + r));
   VDC_Write16(fx_vdc_chips[chip], true, vdc_init_regs[r]);
  }
 }

 /* king_init() / king_reset() */
 static const uint16 king_zero_regs[] = { 0x08, 0x15, 0x10, 0x40, 0x50, 0x0F };
 for(unsigned i = 0; i < sizeof(king_zero_regs) / sizeof(king_zero_regs[0]); i++)
 {
  KING_Write16(0, 0x0600, king_zero_regs[i]);
  KING_Write16(0, 0x0604, 0);
 }
 KING_Write16(0, 0x0600, 0x08); (void)KING_Read16(0, 0x0604);

 /* init_scsi() */
 KING_Write16(0, 0x0600, 0x0B); KING_Write16(0, 0x0604, 0); (void)KING_Read16(0, 0x0604);
 KING_Write16(0, 0x0600, 0x07); (void)KING_Read16(0, 0x0604);
 KING_Write16(0, 0x0600, 0x00); KING_Write16(0, 0x0604, 0);
 KING_Write16(0, 0x0600, 0x01); KING_Write16(0, 0x0604, 0);
 KING_Write16(0, 0x0600, 0x02); KING_Write16(0, 0x0604, 0);
 KING_Write16(0, 0x0600, 0x03); KING_Write16(0, 0x0604, 0);
 KING_Write16(0, 0x0600, 0x07); (void)KING_Read16(0, 0x0604);

 /* irq_init() + sys_stop_timer() */
 PCFXIRQ_Write16(0x0E40, 0x007F); /* mask all before setting priorities */
 PCFXIRQ_Write16(0x0E80, 0x0977);
 PCFXIRQ_Write16(0x0EC0, 0x0053);
 PCFXIRQ_Write16(0x0E40, 0x0031); /* open 7up A/B, KING, timer */
 FXTIMER_Write16(0x0F00, 0x0000, v810_timestamp);

 /* Acknowledge any pending VDC/KING interrupts just as boot_exec does. */
 (void)VDC_Read(fx_vdc_chips[0], 0, false);
 (void)VDC_Read(fx_vdc_chips[1], 0, false);
 (void)KING_Read16(0, 0x0600);
}

//static bool BRAMDisabled;	// Cached at game load, don't remove this caching behavior or save game loss may result(if we ever get a GUI).

#ifdef V810_PROFILE
extern int v810p_ram_ifetch, v810p_last_ifetch;
extern unsigned long long v810p_dram_acc_code, v810p_dram_acc_data;
extern unsigned long long v810p_dram_pen_code, v810p_dram_pen_data;
extern unsigned long long v810p_dram_code_after_data, v810p_dram_code_after_code;
extern void v810_prof_report(unsigned long long frames);
#include "hw_cpu/v810/v810_profile.h"
#define RAMLP_PROFILE	\
  { if(v810p_ram_ifetch) v810p_dram_acc_code++; else v810p_dram_acc_data++; v810p_page_log(v810p_ram_ifetch ? 1 : 0, A); }
#define RAMLP_PROFILE_PEN	\
   if(v810p_ram_ifetch) {						\
     v810p_dram_pen_code++;						\
     if(v810p_last_ifetch) v810p_dram_code_after_code++; else v810p_dram_code_after_data++;	\
   } else v810p_dram_pen_data++;					\
   v810_prof_dram_pen(v810p_ram_ifetch, 0, A, RAM_PAGE_PEN);
#define RAMLP_PROFILE_TAIL	v810p_last_ifetch = v810p_ram_ifetch;
#else
#define RAMLP_PROFILE
#define RAMLP_PROFILE_PEN
#define RAMLP_PROFILE_TAIL
#endif

/* A RAM load right behind an I/O-bus write (within LdWin clk of the CPU letting go of the write) waits for the queued writes,
 * less LdAdj clk.  FE_game hwtest3 page 7 (console 2026-12-08, 4 KING register writes then one thing, clk a pass over the writes
 * alone): a load right after +8.3, the same load before the writes (after add; bne) 0, 12 nops +6.1 then a load +4.1 more, two
 * loads +10.2, a store 0; the BG address registers the same as the affine ones (+8.2).  A load 4 clk later does not wait at
 * all, so it is not a queue state the load waits for; DIAG12 K19's loads come later in its handler and keep the console's 153.
 * Fit: LdWin 3, LdAdj -3 (Q1 7.9, Q7 10.0, Q9 7.9, Q4 0.8; hwtest3 page 3 error 28.8 -> 21.5).  PCFXEMU_FIT_LDWIN=-1 turns it
 * off; PCFXEMU_FIT_LDADJ sets the offset.
 * PCFXEMU_FIT_LDDRAIN = 1 + n (off): every RAM load waits until the queue is empty, then n clk (breaks K19). */
static int FitLdDrain = -1, FitLdAdj = -3, FitLdWin = 3;
static void FitDrainInit(void)
{
 FitLdDrain = pcfx_env.fit_lddrain; FitLdAdj = pcfx_env.fit_ldadj; FitLdWin = pcfx_env.fit_ldwin;
}
// Checks to see if this main-RAM-area access
// is in the same DRAM page as the last access.
#define RAMLPCHECK	\
{					\
  RAMLP_PROFILE				\
  if((*timestamp) < RAM_WrDone)	\
  { if(!v810_ifetch_flag) { KT_SIDE(turn, RAM_WrDone + RAM_TURN_CLK - (*timestamp)) (*timestamp) = RAM_WrDone + RAM_TURN_CLK; } \
    else if(v810_ifetch_flag == 1 || v810_ifetch_flag == 2) { (*timestamp) = RAM_WrDone; } \
    else if(v810_ifetch_flag == 3) { v810_ifetch_flag = -1; return 0; } } \
  RAMHOLD				\
  if(!v810_ifetch_flag) { BusLastKING = 0; v810_bus_data = 1; v810_ram_data_n++; if(FitLdDrain < 0) FitDrainInit(); \
   if(FitLdDrain) { const uint32 dr_ = KING_IOBusDrain(*timestamp); if(dr_) { (*timestamp) += dr_ + FitLdDrain - 1; KT_SIDE(ldw, dr_ + FitLdDrain - 1) } } \
   else if(FitLdWin >= 0 && (int32)((*timestamp) - KING_IOWriteIssued) <= FitLdWin) { const int32 dr_ = (int32)KING_IOBusDrain(*timestamp) + FitLdAdj; \
    if(dr_ > 0) { (*timestamp) += (uint32)dr_; KT_SIDE(ldw, dr_) } } } \
  if((A & RAM_PageNOTMask) != RAM_LPA)	\
  {					\
   (*timestamp) += RAM_PAGE_PEN;	\
   if(!v810_ifetch_flag) { KT_SIDE(pen, RAM_PAGE_PEN) } \
   RAM_LPA = A & RAM_PageNOTMask;	\
   RAMLP_PROFILE_PEN			\
  }					\
  RAMLP_PROFILE_TAIL			\
}

#ifdef V810_PROFILE
#define RAMLP_PROFILE_WPEN(c)	{ v810p_dram_pen_wr_ev++; v810_prof_dram_pen(0, 1, A, (uint32_t)(c)); }
#define RAMLP_LOG_W		v810p_page_log(2, A);
#else
#define RAMLP_PROFILE_WPEN(c)
#define RAMLP_LOG_W
#endif

/* RAM writes are posted into a two-deep queue (see RAM_WRITE_CLK): a store waits only for the write before the last one.
 * FE_game hwtest page 11 (console 2026-12-01): 'stopwatch read, st.h, st.w, st.w' 19.3 clk a pass, 22.0 with a one-deep
 * queue, 18.0 with two; DIAG12 K17 and the KRAM lab (P3 IRQ warm, the handler's pushes) fit it too. */
#define RAM_WR_QUEUE	2
static v810_timestamp_t RAM_WrPrev;	/* when the write queued before the last one completes */
static uint8 RAM_WrPrevWord, RAM_WrDoneWord;	/* necv810_bus_engine.sv full_word_handoff_w */
static inline void RAM_Store(v810_timestamp_t *timestamp, uint32 A, uint8 is_word)
{
 v810_timestamp_t ws, hs = 0;
 if(BusHoldR < 0) BusHoldInit();
 if((*timestamp) < (RAM_WR_QUEUE > 1 ? RAM_WrPrev : RAM_WrDone))
  { const v810_timestamp_t extra_ = (RAM_WR_QUEUE > 1 && !(RAM_WrPrevWord && is_word)) ? 1 : 0;
    const v810_timestamp_t q_ = (RAM_WR_QUEUE > 1 ? RAM_WrPrev + extra_ : RAM_WrDone);
    KT_SIDE(stq, q_ - (*timestamp)) (*timestamp) = q_; }
 if(BusHoldW > 0 && (BusHoldMask & 2)) (*timestamp) = PCFX_BusHoldAt(*timestamp, NULL);
 ws = (*timestamp) > RAM_WrDone ? (*timestamp) : RAM_WrDone;
 if(BusHoldW > 0)
 {
  const v810_timestamp_t h_ = PCFX_BusHoldAt(ws, &hs);
  if(BusHoldMask & 4) ws = h_;
  if(BusHoldClose && RAM_LastTS < hs) RAM_LPA = 1;
  RAM_LastTS = ws;
 }
 BusLastKING = 0;
 v810_bus_data = 1;
 v810_ram_data_n++;
 RAM_WrPrev = RAM_WrDone;
 RAM_WrPrevWord = RAM_WrDoneWord;
 RAM_WrDone = ws + RAM_WRITE_CLK;
 RAM_WrDoneWord = is_word;
 if((A & RAM_PageNOTMask) != RAM_LPA)
 {
  RAM_WrDone += RAM_PAGE_PEN; RAMLP_PROFILE_WPEN(RAM_PAGE_PEN) KT_SIDE(pen, RAM_PAGE_PEN)
  RAM_LPA = A & RAM_PageNOTMask;
 }
}
/* PCFXEMU_WATCH=lo-hi (hex, hi exclusive; PCFXEMU_WATCH_MAX=n hits, default 64): every CPU store into that RAM range printed
 * with the storing PC, LP and SP, to find what writes over a program's code or a variable (FE_game 2026-12-09: a halfword of
 * the game program's text zeroed, a jr inside it then jumped 64 KB off). Only the CPU writes main RAM; DMA goes to KRAM. */
static uint32 WatchLo, WatchHi;
static long WatchLeft = -1;
static void RAM_WatchInit(void)
{
 const char *e = pcfx_env.watch;
 WatchLeft = 0;
 if(e && *e)
 {
  char *end;
  WatchLo = (uint32)strtoul(e, &end, 16);
  WatchHi = (*end == '-') ? (uint32)strtoul(end + 1, NULL, 16) : WatchLo + 1;
  WatchLeft = pcfx_env.watch_max;
 }
}
static void RAM_WatchHit(uint32 A)
{
 WatchLeft--;
 fprintf(stderr, "PCFXEMU_WATCH: store %08x pc=%08x lp=%08x sp=%08x\n", A, V810_GetPC(), V810_GetPR(31), V810_GetPR(3));
}
#define RAM_WATCH(A)	{ if(WatchLeft != 0) { if(WatchLeft < 0) RAM_WatchInit(); if(WatchLeft > 0 && (A) >= WatchLo && (A) < WatchHi) RAM_WatchHit(A); } }
#define RAMLPCHECK_W_SZ(sz)	{ RAMLP_LOG_W RAM_WATCH(A) RAM_Store(timestamp, A, (sz)); }
#define RAMLPCHECK_W		RAMLPCHECK_W_SZ(0)

static v810_timestamp_t next_pad_ts, next_timer_ts, next_adpcm_ts, next_king_ts;

void PCFX_FixNonEvents(void)
{
	if(next_pad_ts & 0x40000000)
		next_pad_ts = PCFX_EVENT_NONONO;

	if(next_timer_ts & 0x40000000)
		next_timer_ts = PCFX_EVENT_NONONO;

	if(next_adpcm_ts & 0x40000000)
		next_adpcm_ts = PCFX_EVENT_NONONO;

	if(next_king_ts & 0x40000000)
		next_king_ts = PCFX_EVENT_NONONO;
}

void PCFX_Event_Reset(void)
{
	next_pad_ts = PCFX_EVENT_NONONO;
	next_timer_ts = PCFX_EVENT_NONONO;
	next_adpcm_ts = PCFX_EVENT_NONONO;
	next_king_ts = PCFX_EVENT_NONONO;
}

static inline uint32 CalcNextTS(void)
{
	v810_timestamp_t next_timestamp = next_king_ts;
	if(next_timestamp > next_pad_ts)
		next_timestamp  = next_pad_ts;

	if(next_timestamp > next_timer_ts)
		next_timestamp = next_timer_ts;

	if(next_timestamp > next_adpcm_ts)
		next_timestamp = next_adpcm_ts;

	return(next_timestamp);
}

static void RebaseTS(const v810_timestamp_t timestamp, const v810_timestamp_t new_base_timestamp)
{
	/*
	assert(next_pad_ts > timestamp);
	assert(next_timer_ts > timestamp);
	assert(next_adpcm_ts > timestamp);
	assert(next_king_ts > timestamp);
	*/
	next_pad_ts -= (timestamp - new_base_timestamp);
	next_timer_ts -= (timestamp - new_base_timestamp);
	next_adpcm_ts -= (timestamp - new_base_timestamp);
	next_king_ts -= (timestamp - new_base_timestamp);
	RAM_WrDone = (RAM_WrDone > timestamp) ? new_base_timestamp + (RAM_WrDone - timestamp) : 0;
	RAM_LastTS = new_base_timestamp - (timestamp - RAM_LastTS);
	/* (these only matter within a few clk, so they stop at a time long past) */
	KBusLastEnd = (timestamp - KBusLastEnd > 1000) ? new_base_timestamp - 1000 : new_base_timestamp - (timestamp - KBusLastEnd);
	TimerLast = (timestamp - TimerLast > 1000) ? new_base_timestamp - 1000 : new_base_timestamp - (timestamp - TimerLast);
	RAM_WrPrev = (RAM_WrPrev > timestamp) ? new_base_timestamp + (RAM_WrPrev - timestamp) : 0;
	//printf("RTS: %d %d %d %d\n", next_pad_ts, next_timer_ts, next_adpcm_ts, next_king_ts);
}


void PCFX_SetEvent(const int type, const v810_timestamp_t next_timestamp)
{
	//assert(next_timestamp > v810_timestamp);
	switch(type)
	{
		case PCFX_EVENT_PAD:
			next_pad_ts = next_timestamp;
		break;
		case PCFX_EVENT_TIMER:
			next_timer_ts = next_timestamp;
		break;
		case PCFX_EVENT_ADPCM:
			next_adpcm_ts = next_timestamp;
		break;
		case PCFX_EVENT_KING:
			next_king_ts = next_timestamp;
		break;
	}
	if(next_timestamp < V810_GetEventNT())
		V810_SetEventNT(next_timestamp);
}

int32 MDFN_FASTCALL pcfx_event_handler(const v810_timestamp_t timestamp)
{
     if(timestamp >= next_king_ts)
      next_king_ts = KING_Update(timestamp);

     if(timestamp >= next_pad_ts)
      next_pad_ts = FXINPUT_Update(timestamp);

     if(timestamp >= next_timer_ts)
      next_timer_ts = FXTIMER_Update(timestamp);

     if(timestamp >= next_adpcm_ts)
      next_adpcm_ts = SoundBox_ADPCMUpdate(timestamp);

#if 0
     assert(next_king_ts > timestamp);
     assert(next_pad_ts > timestamp);
     assert(next_timer_ts > timestamp);
     assert(next_adpcm_ts > timestamp);
#endif
     return(CalcNextTS());
}

// Called externally from debug.cpp
void ForceEventUpdates(const uint32 timestamp)
{
	next_king_ts = KING_Update(timestamp);
	next_pad_ts = FXINPUT_Update(timestamp);
	next_timer_ts = FXTIMER_Update(timestamp);
	next_adpcm_ts = SoundBox_ADPCMUpdate(timestamp);
	//printf("Meow: %d\n", CalcNextTS());
	V810_SetEventNT(CalcNextTS());
	//printf("FEU: %d %d %d %d\n", next_pad_ts, next_timer_ts, next_adpcm_ts, next_king_ts);
}

#include "mednafen/pcfx/io-handler.inc"
#include "mednafen/pcfx/mem-handler.inc"

typedef struct
{
	int8 tracknum;
	int8 format;
	uint32 lba;
} CDGameEntryTrack;

typedef struct
{
	const char *name;
	const char *name_original;     // Original non-Romanized text.
	const uint32 flags;            // Emulation flags.
	const unsigned int discs;      // Number of discs for this game.
	CDGameEntryTrack tracks[2][100]; // 99 tracks and 1 leadout track
} CDGameEntry;

#define CDGE_FORMAT_AUDIO		0
#define CDGE_FORMAT_DATA		1

#define CDGE_FLAG_ACCURATE_V810         0x01
#define CDGE_FLAG_FXGA			0x02

static uint32 EmuFlags;

static CDGameEntry GameList[] =
{
	#include "mednafen/pcfx/gamedb.inc"
};


static void Emulate(EmulateSpecStruct *espec)
{
 //printf("%d\n", v810_timestamp);

 FXINPUT_Frame();

 KING_StartFrame(fx_vdc_chips, espec);	//espec->surface, &espec->DisplayRect, espec->LineWidths, espec->skip);

 v810_timestamp_t v810_timestamp;
 v810_timestamp = V810_Run(pcfx_event_handler);


 PCFX_FixNonEvents();

 // Call before resetting v810_timestamp
 ForceEventUpdates(v810_timestamp);

 //
 // Call KING_EndFrame() before SoundBox_Flush(), otherwise CD-DA audio distortion will occur due to sound data being updated
 // after it was needed instead of before.
 //
 KING_EndFrame(v810_timestamp);

 //
 // new_base_ts is guaranteed to be <= v810_timestamp
 //
 v810_timestamp_t new_base_ts = 0;
 espec->SoundBufSize = SoundBox_Flush(v810_timestamp, espec->SoundBuf, espec->SoundBufMaxSize);

#ifdef HAVE_HUC6273
 if(WantHuC6273)
  HuC6273_EndFrame(v810_timestamp);
#endif
 KING_ResetTS(new_base_ts);
 next_timer_ts = FXTIMER_Update(v810_timestamp);    /* (its counter and last firing up to the frame's end before the rebase) */
 FXTIMER_ResetTS(new_base_ts);
 FXINPUT_ResetTS(new_base_ts);
 SoundBox_ResetTS(new_base_ts);

 // Call this AFTER all the EndFrame/Flush/ResetTS stuff
 RebaseTS(v810_timestamp, new_base_ts);

 espec->MasterCycles = v810_timestamp - new_base_ts;

#ifdef V810_PROFILE
 v810kt_rebase(v810_timestamp - new_base_ts);
 v810kt_field_end();
#endif
 V810_ResetTS(new_base_ts);
}

static void PCFX_Reset(void)
{
 const uint32 timestamp = v810_timestamp;

 //printf("Reset: %d\n", timestamp);

 // Make sure all devices are synched to current timestamp before calling their Reset()/Power()(though devices should already do this sort of thing on their
 // own, but it's not implemented for all of them yet, and even if it was all implemented this is also INSURANCE).
 ForceEventUpdates(timestamp);

 PCFX_Event_Reset();
 if(PCFX_HLEBIOS_IsActive())
  PCFX_HLEBIOS_Reset();

 RAM_LPA = 0;
 RAM_WrDone = 0;
 RAM_LastTS = 0;
 KBusLastEnd = TimerLast = -1000;
 RAM_WrPrev = 0;
 RAM_WrPrevWord = 0;
 RAM_WrDoneWord = 0;

 ExBusReset = 0;
 BackupControl = 0;

 Last_VDC_AR[0] = 0;
 Last_VDC_AR[1] = 0;

 memset(RAM, 0x00, 2048 * 1024);

 for(uint_fast8_t i = 0; i < 2; i++)
 {
  int32 dummy_ne MDFN_NOWARN_UNUSED;

  dummy_ne = VDC_Reset(fx_vdc_chips[i]);
 }

 KING_Reset(timestamp);	// SCSICD_Power() is called from KING_Reset()
 SoundBox_Reset(timestamp);
 RAINBOW_Reset();
#ifdef HAVE_HUC6273
 if(WantHuC6273)
  HuC6273_Reset();
#endif
 PCFXIRQ_Reset();
 FXTIMER_Reset();
 V810_Reset();

 // Force device updates so we can get new next event timestamp values.
 ForceEventUpdates(timestamp);
}

#ifdef V810_PROFILE
static void v810_prof_atexit(void);
#endif

static void PCFX_Power(void)
{
#ifdef V810_PROFILE
 static int prof_reg = 0;
 if(!prof_reg) { prof_reg = 1; atexit(v810_prof_atexit); }
#endif
 PCFX_Reset();
}

static void VDCA_IRQHook(bool asserted)
{
 PCFXIRQ_Assert(PCFXIRQ_SOURCE_VDCA, asserted);
}

static void VDCB_IRQHook(bool asserted)
{
 PCFXIRQ_Assert(PCFXIRQ_SOURCE_VDCB, asserted);
}

static void PCFX_ClearPendingHuEXEUpload(void)
{
 PendingHuEXEUpload = false;
 PendingHuEXEUploadFrames = 0;
 PendingHuEXEStartPC = 0;
 free(PendingHuEXEImage);
 PendingHuEXEImage = NULL;
 PendingHuEXEImageSize = 0;
 for(unsigned i = 0; i < PendingHuEXEPreloadCount; i++)
 {
  free(PendingHuEXEPreload[i]);
  PendingHuEXEPreload[i] = NULL;
  PendingHuEXEPreloadSize[i] = 0;
 }
 PendingHuEXEPreloadCount = 0;
}

static void PCFX_MD5Hex(const uint8* data, size_t size, char out[33])
{
 uint8 digest[16];
 struct md5_context ctx;
 mednafen_md5_starts(&ctx);
 mednafen_md5_update(&ctx, (uint8*)data, (uint32_t)size);
 mednafen_md5_finish(&ctx, digest);
 for(int i = 0; i < 16; i++)
  sprintf(out + i * 2, "%02x", digest[i]);
 out[32] = 0;
}

static PCFXBIOSKind PCFX_ClassifyBIOS(const char* md5hex)
{
 if(!md5hex)
  return PCFX_BIOS_UNKNOWN;
 if(!strcasecmp(md5hex, "08e36edbea28a017f79f8d4f7ff9b6d7"))
  return PCFX_BIOS_CONSOLE_100;
 if(!strcasecmp(md5hex, "e2fb7c7220e3a7838c2dd7e401a7f3d8"))
  return PCFX_BIOS_CONSOLE_101;
 if(!strcasecmp(md5hex, "5885bc9a64bf80d4530b9b9b978ff587"))
  return PCFX_BIOS_FXGA;
 return PCFX_BIOS_UNKNOWN;
}



static bool PCFX_BIOSKindUsableForMode(PCFXBIOSKind kind, bool use_fxga)
{
 if(kind == PCFX_BIOS_UNKNOWN)
  return true;
 if(use_fxga)
  return kind == PCFX_BIOS_FXGA;
 return kind == PCFX_BIOS_CONSOLE_100 || kind == PCFX_BIOS_CONSOLE_101;
}

static struct MDFNFILE* PCFX_TryOpenBIOS(const char* path, PCFXBIOSKind* kind_out)
{
 struct MDFNFILE* fp = file_open(path);
 if(!fp)
  return NULL;
 if(fp->size != 1024 * 1024)
 {
  file_close(fp);
  return NULL;
 }

 char md5hex[33];
 PCFX_MD5Hex(fp->data, fp->size, md5hex);
 const PCFXBIOSKind kind = PCFX_ClassifyBIOS(md5hex);

 snprintf(CurrentBIOSPath, sizeof(CurrentBIOSPath), "%s", path);
 snprintf(CurrentBIOSMD5, sizeof(CurrentBIOSMD5), "%s", md5hex);
 CurrentBIOSKind = kind;
 if(kind_out)
  *kind_out = kind;
 return fp;
}


static bool PCFX_ReloadCurrentBIOSROM(void)
{
 if(CurrentBIOSKind == PCFX_BIOS_HLE)
  return true;
 if(!BIOSROM || !CurrentBIOSPath[0])
  return false;

 struct MDFNFILE* fp = file_open(CurrentBIOSPath);
 if(!fp)
  return false;

 if(fp->size != 1024 * 1024)
 {
  file_close(fp);
  return false;
 }

 PCFX_MD5Hex(fp->data, fp->size, CurrentBIOSMD5);
 CurrentBIOSKind = PCFX_ClassifyBIOS(CurrentBIOSMD5);
 memcpy(BIOSROM, fp->data, 1024 * 1024);
 file_close(fp);
 PCFX_ApplyBIOSPatchesToLoadedROM();
 return true;
}

static struct MDFNFILE* PCFX_TryOpenBIOSList(const char* base, const char* const* names, size_t count)
{
 for(size_t i = 0; i < count; i++)
 {
  char path[2048];
  snprintf(path, sizeof(path), "%s/%s", (base && base[0]) ? base : ".", names[i]);
  struct MDFNFILE* fp = PCFX_TryOpenBIOS(path, NULL);
  if(fp)
   return fp;
 }
 return NULL;
}

static struct MDFNFILE* PCFX_OpenBIOS(bool media_wants_fxga)
{
 static const char* console_names[] = {
  "pcfx.rom", "pcfxbios.bin", "pcfxv101.bin", "pcfx_bios.bin", "PCFX.ROM", "PCFXBIOS.BIN", "PCFXV101.BIN"
 };
 static const char* fxga_names[] = {
  "pcfxga.rom", "pcfxga.bin", "PCFXGA.ROM", "PCFXGA.BIN"
 };

 CurrentBIOSKind = PCFX_BIOS_UNKNOWN;
 CurrentBIOSPath[0] = 0;
 CurrentBIOSMD5[0] = 0;

 const bool force_fxga = PCFX_SystemModeForcesFXGA();
 const bool auto_mode = PCFX_SystemModeIsAuto();
 const bool media_prefers_fxga = ((EmuFlags & CDGE_FLAG_FXGA) || media_wants_fxga);
 const char* base = pcfx_base_directory[0] ? pcfx_base_directory : ".";
 struct MDFNFILE* fp = NULL;
 PCFXBIOSKind direct_kind = PCFX_BIOS_UNKNOWN;

 /* Accept --bios-dir as either a directory or a direct BIOS file path.
  * Older frontend help said DIR|BIOS, but the core only searched
  * <base>/<known-name>, so --bios-dir /path/pcfx.rom silently failed.
  */
 fp = PCFX_TryOpenBIOS(base, &direct_kind);
 if(fp)
 {
  if(!auto_mode && !PCFX_BIOSKindUsableForMode(direct_kind, force_fxga))
  {
   file_close(fp);
   CurrentBIOSKind = PCFX_BIOS_UNKNOWN;
   CurrentBIOSPath[0] = 0;
   CurrentBIOSMD5[0] = 0;
   return NULL;
  }
  return fp;
 }

 if(force_fxga)
 {
  fp = PCFX_TryOpenBIOSList(base, fxga_names, sizeof(fxga_names) / sizeof(fxga_names[0]));
  if(fp)
   return fp;
 }
 else if(auto_mode && media_prefers_fxga)
 {
  /* HuEXE and FXGA-flagged software often prefer the PC-FXGA BIOS, but they
   * should still boot with the standard PC-FX BIOS when no PC-FXGA dump is
   * available.  Only explicit PC-FXGA mode requires the PC-FXGA ROM. */
  fp = PCFX_TryOpenBIOSList(base, fxga_names, sizeof(fxga_names) / sizeof(fxga_names[0]));
  if(fp)
   return fp;
  fp = PCFX_TryOpenBIOSList(base, console_names, sizeof(console_names) / sizeof(console_names[0]));
  if(fp)
   return fp;
 }
 else
 {
  fp = PCFX_TryOpenBIOSList(base, console_names, sizeof(console_names) / sizeof(console_names[0]));
  if(fp)
   return fp;
  if(auto_mode)
  {
   fp = PCFX_TryOpenBIOSList(base, fxga_names, sizeof(fxga_names) / sizeof(fxga_names[0]));
   if(fp)
    return fp;
  }
 }

 PCFXBIOSKind base_kind = PCFX_BIOS_UNKNOWN;
 fp = PCFX_TryOpenBIOS(base, &base_kind);
 if(fp && !auto_mode && !PCFX_BIOSKindUsableForMode(base_kind, force_fxga))
 {
  file_close(fp);
  CurrentBIOSKind = PCFX_BIOS_UNKNOWN;
  CurrentBIOSPath[0] = 0;
  CurrentBIOSMD5[0] = 0;
  return NULL;
 }
 return fp;
}

static bool LoadCommon(CDIFList *CDInterfaces)
{
 PCFXEnv_Init();	/* every environment knob, read once here (mednafen/pcfx/pcfx_env.c) */
 const int hle_mode = PCFX_EffectiveHLEBIOSMode();
 struct MDFNFILE *BIOSFile = NULL;
 bool use_hle = (hle_mode == 1);
 if(!use_hle)
 {
  BIOSFile = PCFX_OpenBIOS(LoadingHuEXE);
  if(!BIOSFile)
  {
   if(hle_mode == 0)
   {
    fprintf(stderr, "[HLE BIOS] WARNING: No PC-FX BIOS image found; forcing native HLE BIOS. Do not rely on HLE BIOS for accuracy unless a real BIOS is provided.\n");
    use_hle = true;
   }
   else
    return(0);
  }
 }

   #ifdef HAVE_HUC6273
   PCFX_ApplyHuC6273Presence();
   #endif

   V810_Init();
   V810_SetEmuTrapHandler(PCFX_PIOTrap);
   PCFX_PIOCloseAll();

   uint32 RAM_Map_Addresses[1] = { 0x00000000 };
   uint32 BIOSROM_Map_Addresses[1] = { 0xFFF00000 };

   RAM = V810_SetFastMap(RAM_Map_Addresses, 0x00200000, 1);

   // todo: cleanup on error
   if(!RAM)
   {
      if(BIOSFile) file_close(BIOSFile);
      return(0);
   }

   BIOSROM = V810_SetFastMap(BIOSROM_Map_Addresses, 0x00100000, 1);
   if(!BIOSROM)
   {
      if(BIOSFile) file_close(BIOSFile);
      return(0);
   }
   if(use_hle)
   {
      PCFX_HLEBIOSCallbacks hle_cb;
      memset(&hle_cb, 0, sizeof(hle_cb));
      hle_cb.ram = RAM;
      hle_cb.ram_size = 0x00200000;
      hle_cb.bios_rom = BIOSROM;
      hle_cb.backup_ram = BackupRAM;
      hle_cb.backup_ram_size = 0x8000;
      hle_cb.ex_backup_ram = ExBackupRAM;
      hle_cb.ex_backup_ram_size = 0x8000;
      hle_cb.fxbmp_plugged = PCFX_HLE_FXBMPPlugged;
      hle_cb.get_cd = PCFX_HLE_GetCD;
      hle_cb.init_hardware = PCFX_HLE_InitHardware;
      PCFX_HLEBIOS_BuildROM(BIOSROM);
      PCFX_HLEBIOS_Init(&hle_cb);
      CurrentBIOSKind = PCFX_BIOS_HLE;
      snprintf(CurrentBIOSPath, sizeof(CurrentBIOSPath), "%s", "<HLE BIOS>");
      CurrentBIOSMD5[0] = 0;
      fprintf(stderr, "[HLE BIOS] Native HLE BIOS active.\n");
   }
   else
   {
      PCFX_HLEBIOS_Shutdown();
      memcpy(BIOSROM, BIOSFile->data, 1024 * 1024);
      PCFX_ApplyBIOSPatchesToLoadedROM();
      file_close(BIOSFile);
      BIOSFile = NULL;
   }

   for(uint_fast8_t i = 0; i < 2; i++)
   {
      fx_vdc_chips[i] = VDC_New(setting_nospritelimit, 65536);
      VDC_SetWSHook(fx_vdc_chips[i], NULL);
      VDC_SetIRQHook(fx_vdc_chips[i], i ? VDCB_IRQHook : VDCA_IRQHook);

      //fx_vdc_chips[0] = FXVDC_Init(PCFXIRQ_SOURCE_VDCA, MDFN_GetSettingB("pcfx.nospritelimit"));
      //fx_vdc_chips[1] = FXVDC_Init(PCFXIRQ_SOURCE_VDCB, MDFN_GetSettingB("pcfx.nospritelimit"));
   }

   SoundBox_Init();
   RAINBOW_Init(setting_rainbow_chromaip);
   FXINPUT_Init();
   FXTIMER_Init();

   #ifdef HAVE_HUC6273
   if(WantHuC6273)
      HuC6273_Init();
   #endif

   if(!KING_Init())
   {
      free(BIOSROM);
      free(RAM);
      BIOSROM = NULL;
      RAM = NULL;
      return(0);
   }

   CD_TrayOpen = false;
   CD_SelectedDisc = (CDInterfaces && CDInterfaces->count) ? 0 : -1;

   SCSICD_SetDisc(true, NULL, true);
   SCSICD_SetDisc(false, (CDInterfaces && CDInterfaces->count) ? CDInterfaces->items[0] : NULL, true);

   /*BRAMDisabled = 0;

   if(BRAMDisabled)
      MDFN_printf("Warning: BRAM is disabled per pcfx.disable_bram setting.  This is simulating a malfunction.\n");*/

   //if(!BRAMDisabled)
   {
      // Initialize Save RAM
      memset(SaveRAM, 0, sizeof(SaveRAM));

      static const uint8 BRInit00[] = { 0x24, 0x8A, 0xDF, 0x50, 0x43, 0x46, 0x58, 0x53, 0x72, 0x61, 0x6D, 0x80,
         0x00, 0x01, 0x01, 0x00, 0x01, 0x40, 0x00, 0x00, 0x01, 0xF9, 0x03, 0x00,
         0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00
      };
      static const uint8 BRInit80[] = { 0xF9, 0xFF, 0xFF };

      memcpy(BackupRAM + 0x00, BRInit00, sizeof(BRInit00));
      memcpy(BackupRAM + 0x80, BRInit80, sizeof(BRInit80));


      static const uint8 ExBRInit00[] = { 0x24, 0x8A, 0xDF, 0x50, 0x43, 0x46, 0x58, 0x43, 0x61, 0x72, 0x64, 0x80,
         0x00, 0x01, 0x01, 0x00, 0x01, 0x40, 0x00, 0x00, 0x01, 0xF9, 0x03, 0x00,
         0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00
      };
      static const uint8 ExBRInit80[] = { 0xF9, 0xFF, 0xFF };

      memcpy(ExBackupRAM + 0x00, ExBRInit00, sizeof(ExBRInit00));
      memcpy(ExBackupRAM + 0x80, ExBRInit80, sizeof(ExBRInit80));
   }

   // Default to 16-bit bus.
   for(uint_fast16_t i = 0; i < 256; i++)
   {
      V810_SetMemReadBus32(i, FALSE);
      V810_SetMemWriteBus32(i, FALSE);
   }

   // 16MiB RAM area.
   V810_SetMemReadBus32(0, TRUE);
   V810_SetMemWriteBus32(0, TRUE);

   // Bitstring read range
   for(uint_fast8_t i = 0xA0; i <= 0xAF; i++)
   {
      V810_SetMemReadBus32(i, FALSE);       // Reads to the read range are 16-bit, and
      V810_SetMemWriteBus32(i, TRUE);       // writes are 32-bit.
   }

   // Bitstring write range
   for(uint_fast8_t i = 0xB0; i <= 0xBF; i++)
   {
      V810_SetMemReadBus32(i, TRUE);	// Reads to the write range are 32-bit,
      V810_SetMemWriteBus32(i, FALSE);	// but writes are 16-bit!
   }

   // BIOS area
   for(uint_fast16_t i = 0xF0; i <= 0xFF; i++)
   {
      V810_SetMemReadBus32(i, FALSE);
      V810_SetMemWriteBus32(i, FALSE);
   }

   V810_SetMemReadHandlers(mem_rbyte, mem_rhword, mem_rword);
   V810_SetMemWriteHandlers(mem_wbyte, mem_whword, mem_wword);

   V810_SetIOReadHandlers(port_rbyte, port_rhword, NULL);
   V810_SetIOWriteHandlers(port_wbyte, port_whword, NULL);



   return(1);
}

static void DoMD5CDVoodoo(CDIFList *CDInterfaces)
{
 const CDGameEntry *found_entry = NULL;
 TOC toc;

 for(unsigned if_disc = 0; if_disc < CDInterfaces->count; if_disc++)
 {
  CDIF_ReadTOC_C(CDInterfaces->items[if_disc], &toc);

  if(toc.first_track == 1)
  {
   for(unsigned int g = 0; g < sizeof(GameList) / sizeof(CDGameEntry); g++)
   {
    const CDGameEntry *entry = &GameList[g];

    //assert(entry->discs == 1 || entry->discs == 2);

    for(unsigned int disc = 0; disc < entry->discs; disc++)
    {
     const CDGameEntryTrack *et = entry->tracks[disc];
     bool GameFound = TRUE;

     while(et->tracknum != -1 && GameFound)
     {
     // assert(et->tracknum > 0 && et->tracknum < 100);

      if(toc.tracks[et->tracknum].lba != et->lba)
       GameFound = FALSE;

      if( ((et->format == CDGE_FORMAT_DATA) ? 0x4 : 0x0) != (toc.tracks[et->tracknum].control & 0x4))
       GameFound = FALSE;

      et++;
     }

     if(et->tracknum == -1)
     {
      if((et - 1)->tracknum != toc.last_track)
       GameFound = FALSE;
 
      if(et->lba != toc.tracks[100].lba)
       GameFound = FALSE;
     }

     if(GameFound)
     {
      found_entry = entry;
      goto FoundIt;
     }
    } // End disc count loop
   }
  }

  FoundIt: ;

  if(found_entry)
  {
   EmuFlags = found_entry->flags;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
   PCFXADPCMGameNeedsBuggyCodec = (found_entry->name && !strcmp(found_entry->name, "Miraculum: The Last Revelation"));
   PCFX_ApplyADPCMCompatOptions();
#endif

   if(found_entry->discs > 1)
   {
    const char *hash_prefix = "Mednafen PC-FX Multi-Game Set";
    struct md5_context md5_gameset;

    mednafen_md5_starts(&md5_gameset);

    mednafen_md5_update(&md5_gameset, (uint8_t*)hash_prefix, strlen(hash_prefix));

    for(unsigned int disc = 0; disc < found_entry->discs; disc++)
    {
     const CDGameEntryTrack *et = found_entry->tracks[disc];

     while(et->tracknum)
     {
      mednafen_md5_update_u32_as_lsb(&md5_gameset, et->tracknum);
      mednafen_md5_update_u32_as_lsb(&md5_gameset, (uint32)et->format);
      mednafen_md5_update_u32_as_lsb(&md5_gameset, et->lba);

      if(et->tracknum == -1)
       break;
      et++;
     }
    }
   }
   break;
  }
 } // end: for(unsigned if_disc = 0; if_disc < CDInterfaces->count; if_disc++)
}

static int LoadCD(CDIFList *CDInterfaces)
{
 EmuFlags = 0;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
 PCFXADPCMGameNeedsBuggyCodec = false;
 PCFX_ApplyADPCMCompatOptions();
#endif

 cdifs = CDInterfaces;

 DoMD5CDVoodoo(CDInterfaces);
 PCFX_GamePatchIdentifyDiscs(CDInterfaces->items, CDInterfaces->count);

 if(!LoadCommon(CDInterfaces))
  return(0);

 //printf("Emulated CD-ROM drive speed: %ux\n", (unsigned int)MDFN_GetSettingUI("pcfx.cdspeed"));

 PCFX_Power();

 return(1);
}

/*
static void PCFX_CDInsertEject(void)
{
 CD_TrayOpen = !CD_TrayOpen;

 if(CD_TrayOpen)
  MDFN_DispMessage("Virtual CD Drive Tray Open");
 else
  MDFN_DispMessage("Virtual CD Drive Tray Closed");

 SCSICD_SetDisc(CD_TrayOpen, (CD_SelectedDisc >= 0 && !CD_TrayOpen) ? cdifs->items[CD_SelectedDisc] : NULL);
}


static void PCFX_CDEject(void)
{
 if(!CD_TrayOpen)
  PCFX_CDInsertEject();
}

static void PCFX_CDSelect(void)
{
 if(cdifs && CD_TrayOpen)
 {
  CD_SelectedDisc = (CD_SelectedDisc + 1) % (cdifs->size() + 1);

  if((unsigned)CD_SelectedDisc == cdifs->size())
   CD_SelectedDisc = -1;

  if(CD_SelectedDisc == -1)
   MDFN_DispMessage("Disc absence selected.");
  else
   MDFN_DispMessage("Disc %d of %d selected.", CD_SelectedDisc + 1, (int)cdifs->size());
 }
}
*/

/*static void DoSimpleCommand(int cmd)
{
 switch(cmd)
 {
   case MDFN_MSC_INSERT_DISK:
		PCFX_CDInsertEject();
                break;

   case MDFN_MSC_SELECT_DISK:
		PCFX_CDSelect();
                break;

   case MDFN_MSC_EJECT_DISK:
		PCFX_CDEject();
                break;

  case MDFN_MSC_RESET: PCFX_Reset(); break;
  case MDFN_MSC_POWER: PCFX_Power(); break;
 }
}*/

int StateAction(StateMem *sm, int load, int data_only)
{
   const v810_timestamp_t timestamp = v810_timestamp;

   SFORMAT StateRegs[] =
   {
      SFARRAY(RAM, 0x200000),
      SFARRAY16(Last_VDC_AR, 2),
      SFVAR(BackupControl),
      SFVAR(ExBusReset),
      SFARRAY(BackupRAM, 0x8000),
      SFARRAY(ExBackupRAM, 0x8000),

      SFVAR(CD_TrayOpen),
      SFVAR(CD_SelectedDisc),

      SFEND
   };

   int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, "MAIN", false);

   for(uint_fast8_t i = 0; i < 2; i++)
      ret &= VDC_StateAction(fx_vdc_chips[i], sm, load, data_only, i ? "VDC1" : "VDC0");

   ret &= FXINPUT_StateAction(sm, load, data_only);
   ret &= PCFXIRQ_StateAction(sm, load, data_only);
   ret &= KING_StateAction(sm, load, data_only);
   ret &= V810_StateAction(sm, load, data_only);
   ret &= FXTIMER_StateAction(sm, load, data_only);
   ret &= SoundBox_StateAction(sm, load, data_only);
   ret &= SCSICD_StateAction(sm, load, data_only, "CDRM");
   ret &= RAINBOW_StateAction(sm, load, data_only);
   if(WantHuC6273)
      ret &= HuC6273_StateAction(sm, load, data_only);

   if(load)
   {
      //
      // Rather than bothering to store next event timestamp deltas in save states, we'll just recalculate next event times on save state load as a side effect
      // of this call.
      //
      ForceEventUpdates(timestamp);

      if(cdifs)
      {
         // Sanity check.
         if(CD_SelectedDisc >= (int)cdifs->count)
            CD_SelectedDisc = (int)cdifs->count - 1;

         SCSICD_SetDisc(CD_TrayOpen, (CD_SelectedDisc >= 0 && !CD_TrayOpen) ? cdifs->items[CD_SelectedDisc] : NULL, true);
      }

      // A loaded state already contains the RAM the PC-FXGA HuEXE upload
      // produced.  Cancel the boot-time upload armed by LoadHuEXE(), or it
      // will fire PCFXGA_HUEXE_UPLOAD_DELAY_FRAMES frames after the state is
      // loaded, clobber the state with a freshly loaded game image (zeroing
      // the HuEXE BSS/stack segments) and restart the game from its entry PC.
      if(ret)
         PCFX_ClearPendingHuEXEUpload();
   }

   //printf("0x%08x, %d %d %d %d\n", load, next_pad_ts, next_timer_ts, next_adpcm_ts, next_king_ts);

   return(ret);
}

#define MEDNAFEN_CORE_NAME_MODULE "pcfx"
#define MEDNAFEN_CORE_NAME "Beetle PC-FX"
#define MEDNAFEN_CORE_VERSION "v0.9.36.5"
#define MEDNAFEN_CORE_EXTENSIONS "cue|ccd|toc|chd|m3u|bin|iso|img|ex|exe"
#define MEDNAFEN_CORE_TIMING_FPS 59.94
#define MEDNAFEN_CORE_GEOMETRY_MAX_W 256
#define MEDNAFEN_CORE_GEOMETRY_MAX_H 240
#define MEDNAFEN_CORE_GEOMETRY_ASPECT_RATIO (4.0 / 3.0)
#define FB_WIDTH 256
#define FB_HEIGHT 240

#define FB_MAX_HEIGHT FB_HEIGHT

const char *mednafen_core_str = MEDNAFEN_CORE_NAME;

void Emu_Init(void)
{
   CDUtility_Init();
   snprintf(pcfx_base_directory, sizeof(pcfx_base_directory), "%s", home_path[0] ? home_path : ".");
   snprintf(pcfx_save_directory, sizeof(pcfx_save_directory), "%s", sram_path[0] ? sram_path : pcfx_base_directory);
}

/*void PCFX_Reset(void)
{
   DoSimpleCommand(MDFN_MSC_RESET);
}*/


static float mouse_sensitivity = 1.25f;

#define MAX_PLAYERS 2
#define MAX_BUTTONS 15
static uint16_t input_buf[MAX_PLAYERS] = {0};
static int32_t  mousedata[MAX_PLAYERS][3] = {{0}, {0}};

/* Controller type per PC-FX port: 0 = gamepad, 1 = PC-FX mouse. Port 0 mirrors
   the legacy option.type_controller so existing single-port callers keep
   working; port 1 is independently selectable (previously hardwired to pad). */
static uint8_t port_ctype[MAX_PLAYERS] = { 0, 0 };

static void PCFX_ApplyPortInputs(void)
{
 input_buf[0] = input_buf[1] = 0;
 memset(mousedata, 0, sizeof(mousedata));
 for(int p = 0; p < MAX_PLAYERS; p++)
 {
  if(port_ctype[p] == 1)
   FXINPUT_SetInput(p, 1, &mousedata[p]);
  else
   FXINPUT_SetInput(p, 0, &input_buf[p]);
 }
}

void PCFX_SetControllerTypePort(unsigned port, uint8_t type)
{
 if(port >= MAX_PLAYERS)
  return;
 port_ctype[port] = (type == 1) ? 1 : 0;
 if(port == 0)
  option.type_controller = port_ctype[0];
 PCFX_ApplyPortInputs();
}

uint8_t PCFX_GetControllerTypePort(unsigned port)
{
 return port < MAX_PLAYERS ? port_ctype[port] : 0;
}

void PCFX_SetControllerType(uint8_t type)
{
 PCFX_SetControllerTypePort(0, type);
}

uint8_t PCFX_GetControllerType(void)
{
 return port_ctype[0];
}

typedef struct PathList
{
   char items[16][2048];
   unsigned count;
} PathList;

static void path_dirname_c(const char* path, char* out, size_t out_size)
{
   const char* slash = strrchr(path, '/');
#ifdef _WIN32
   const char* bslash = strrchr(path, '\\');
   if(!slash || (bslash && bslash > slash)) slash = bslash;
#endif
   if(!slash) snprintf(out, out_size, ".");
   else
   {
      size_t n = (size_t)(slash - path);
      if(n >= out_size) n = out_size - 1;
      memcpy(out, path, n);
      out[n] = 0;
   }
}

static void trim_whitespace_right_c(char* s)
{
   size_t n = strlen(s);
   while(n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static void eval_fip_c(const char* dir, const char* rel, char* out, size_t out_size)
{
   if(!rel || !rel[0]) { snprintf(out, out_size, "%s", dir ? dir : "."); return; }
   if(rel[0] == '/' || (strlen(rel) > 2 && rel[1] == ':')) snprintf(out, out_size, "%s", rel);
   else snprintf(out, out_size, "%s/%s", (dir && dir[0]) ? dir : ".", rel);
}

static bool ReadM3U(PathList* file_list, const char* path, unsigned depth)
{
   if(!file_list || !path || depth > 99) return false;
   FILE* fp = fopen(path, "rb");
   if(!fp) return false;
   char dir_path[2048];
   path_dirname_c(path, dir_path, sizeof(dir_path));
   char linebuf[2048];
   while(fgets(linebuf, sizeof(linebuf), fp))
   {
      trim_whitespace_right_c(linebuf);
      char* line = linebuf;
      while(*line && isspace((unsigned char)*line)) line++;
      if(line[0] == '#' || line[0] == 0) continue;
      char efp[2048];
      eval_fip_c(dir_path, line, efp, sizeof(efp));
      size_t len = strlen(efp);
      if(len >= 4 && !strcasecmp(efp + len - 4, ".m3u"))
      {
         if(!strcmp(efp, path)) { fclose(fp); return false; }
         if(!ReadM3U(file_list, efp, depth + 1)) { fclose(fp); return false; }
      }
      else if(file_list->count < 16)
      {
         snprintf(file_list->items[file_list->count++], sizeof(file_list->items[0]), "%s", efp);
      }
   }
   fclose(fp);
   return true;
}

static CDIFList CDInterfaces; /* FIXME: Cleanup on error out. */
// TODO: LoadCommon()



static char HuEXEBaseDir[1024];

typedef struct PCFXPIOFile
{
 FILE* fp;
} PCFXPIOFile;

enum { PCFX_PIO_MAX_FILES = 32 };
static PCFXPIOFile PCFXPIOFiles[PCFX_PIO_MAX_FILES];
static long PCFXPIOError;

enum
{
 PCFX_PIO_TRAP_SENDCHK  = 0x10,
 PCFX_PIO_TRAP_RECVCHK  = 0x11,
 PCFX_PIO_TRAP_FWRITE   = 0x12,
 PCFX_PIO_TRAP_FREAD    = 0x13,
 PCFX_PIO_TRAP_FSEEK    = 0x14,
 PCFX_PIO_TRAP_FOPEN    = 0x15,
 PCFX_PIO_TRAP_FCLOSE   = 0x16,
 PCFX_PIO_TRAP_PUTCHAR  = 0x17,
 PCFX_PIO_TRAP_PUTSTR   = 0x18,
 PCFX_PIO_TRAP_GETCHAR  = 0x19,
 PCFX_PIO_TRAP_GETERROR = 0x1A,
 PCFX_PIO_TRAP_ENTRY    = 0x1B
};

static bool PCFX_RAMPointerValid(uint32 addr, uint32 size)
{
 if(!RAM)
  return false;
 if(addr >= 0x200000)
  return false;
 return size <= 0x200000 - addr;
}

static uint8* PCFX_RAMPtr(uint32 addr, uint32 size)
{
 return PCFX_RAMPointerValid(addr, size) ? (RAM + addr) : NULL;
}

static void PCFX_ReadRAMString(uint32 addr, char* out, size_t out_size)
{
 if(!out_size)
  return;
 out[0] = 0;
 if(!PCFX_RAMPointerValid(addr, 1))
  return;
 size_t i = 0;
 while(i + 1 < out_size && PCFX_RAMPointerValid(addr + (uint32)i, 1))
 {
  const uint8 c = RAM[addr + (uint32)i];
  if(!c)
   break;
  out[i++] = (char)c;
 }
 out[i] = 0;
}

/* Both retail BIOSes dispatch filesystem calls at FFF5A000 (also via
 * the JR at FFF00008). HLE handles that vector directly with a trap.
 * Check open attempts before the BIOS runs, including failed creates. */
void PCFX_CheckRootSave(void)
{
 char path[256];
 /* r10 = fsys_open, r7 = WRITE, APPEND, CREATE or TRUNCATE. */
 if(!pcfx_env.warn_root_save || V810_GetPR(10) != 7 ||
    !(V810_GetPR(7) & (0x02 | 0x08 | 0x200 | 0x400)))
  return;

 PCFX_ReadRAMString(V810_GetPR(6), path, sizeof(path));
 const char *volume = path;
 if(!strncasecmp(volume, "/DOS/", 5))
  volume += 4;
 if(strncasecmp(volume, "/SRAM/", 6) && strncasecmp(volume, "/CARD/", 6))
  return;

 const char *name = volume + 6;
 while(*name == '/')
  name++;
 if(*name && !strchr(name, '/') && strcmp(name, ".") && strcmp(name, ".."))
  fprintf(stderr, "WARNING : FILE SAVED AT ROOT, BIOS CANNOT DELETE SUCH A FILE\n");
}

static void PCFX_PathDirname(const char* path, char* out, size_t out_size)
{
 if(!out_size)
  return;
 out[0] = 0;
 if(!path || !path[0])
  return;
 snprintf(out, out_size, "%s", path);
 char* slash1 = strrchr(out, '/');
 char* slash2 = strrchr(out, '\\');
 char* slash = slash1 > slash2 ? slash1 : slash2;
 if(slash)
 {
  if(slash == out)
   slash[1] = 0;
  else
   *slash = 0;
 }
 else
  snprintf(out, out_size, ".");
}

static void PCFX_PIOCloseAll(void)
{
 for(unsigned i = 0; i < PCFX_PIO_MAX_FILES; i++)
 {
  if(PCFXPIOFiles[i].fp)
  {
   fclose(PCFXPIOFiles[i].fp);
   PCFXPIOFiles[i].fp = NULL;
  }
 }
 PCFXPIOError = 0;
}

static int PCFX_PIOAllocHandle(FILE* fp)
{
 if(!fp)
  return -1;
 for(unsigned i = 1; i < PCFX_PIO_MAX_FILES; i++)
 {
  if(!PCFXPIOFiles[i].fp)
  {
   PCFXPIOFiles[i].fp = fp;
   return (int)i;
  }
 }
 fclose(fp);
 PCFXPIOError = -EMFILE;
 return -1;
}

static FILE* PCFX_PIOFileFromHandle(uint32 handle)
{
 if(handle >= PCFX_PIO_MAX_FILES || !PCFXPIOFiles[handle].fp)
 {
  PCFXPIOError = -EBADF;
  return NULL;
 }
 return PCFXPIOFiles[handle].fp;
}

#if !defined(_WIN32) && !defined(PCFX_WASM)
/* GMAKER programs are DOS programs: PIOLIB hands the host the path the game
 * spelled, and the host's file system ignores case and takes '\\' for '/'.
 * Bully Off asks for "dat/back/bg1.bin" while its disk (and the zip it ships
 * in) holds DAT/BACK/BG1.BIN.  Resolve each component of a relative path
 * against the directory case-insensitively, as the DOS host would, when the
 * exact spelling isn't there. */
static FILE* PCFX_PIOOpenCaseless(const char* base, const char* rel, const char* mode)
{
 char path[2048];
 size_t n = 0;

 if(base && base[0])
 {
  n = strlen(base);
  if(n >= sizeof(path) - 1)
   return NULL;
  memcpy(path, base, n);
 }
 else
  path[n++] = '.';
 path[n] = 0;

 const char* p = rel;
 while(*p)
 {
  while(*p == '/' || *p == '\\')
   p++;
  if(!*p)
   break;
  const char* q = p;
  while(*q && *q != '/' && *q != '\\')
   q++;
  const size_t clen = (size_t)(q - p);
  if(n + 1 + clen >= sizeof(path))
   return NULL;

  char comp[256];
  if(clen >= sizeof(comp))
   return NULL;
  memcpy(comp, p, clen);
  comp[clen] = 0;

  /* Prefer the exact spelling, then the first case-insensitive match. */
  char cand[2048];
  snprintf(cand, sizeof(cand), "%s/%s", path, comp);
  struct stat st;
  if(stat(cand, &st) != 0)
  {
   DIR* dp = opendir(path);
   bool found = false;
   if(dp)
   {
    struct dirent* de;
    while((de = readdir(dp)))
    {
     if(!strcasecmp(de->d_name, comp))
     {
      snprintf(comp, sizeof(comp), "%s", de->d_name);
      found = true;
      break;
     }
    }
    closedir(dp);
   }
   /* A file opened for writing may not exist yet: keep the game's spelling
    * for the last component. */
   if(!found && *q)
    return NULL;
  }
  path[n++] = '/';
  memcpy(path + n, comp, strlen(comp) + 1);
  n += strlen(comp);
  p = q;
 }
 return fopen(path, mode);
}
#endif

static FILE* PCFX_PIOOpenHostFile(const char* file, const char* mode)
{
 if(!file || !file[0])
  return NULL;
 if(!mode || !mode[0])
  mode = "rb";

 const bool absolute = file[0] == '/' || file[0] == '\\' || (isalpha((unsigned char)file[0]) && file[1] == ':');

 /* The game's directory first: a GMAKER program runs with its own directory
  * as the DOS current directory, and the frontend's working directory is
  * unrelated to it. */
 if(HuEXEBaseDir[0] && !absolute)
 {
  char joined[2048];
  snprintf(joined, sizeof(joined), "%s/%s", HuEXEBaseDir, file);
  FILE* fp = fopen(joined, mode);
  if(fp)
   return fp;
#if !defined(_WIN32) && !defined(PCFX_WASM)
  fp = PCFX_PIOOpenCaseless(HuEXEBaseDir, file, mode);
  if(fp)
   return fp;
#endif
 }

 FILE* fp = fopen(file, mode);
#if !defined(_WIN32) && !defined(PCFX_WASM)
 if(!fp && !absolute)
  fp = PCFX_PIOOpenCaseless(NULL, file, mode);
#endif
 return fp;
}

static void PCFX_PIOTrapReturn(uint32 value)
{
 V810_SetPR(10, value);
 V810_SetPC(V810_GetPR(31) & ~1U);
}

static bool PCFX_PIOTrap(uint32 trap_id)
{
 if(trap_id == PCFX_HLE_TRAP_SYSFUNC && PCFX_HLEBIOS_IsActive())
  PCFX_CheckRootSave();
 if(PCFX_HLEBIOS_HandleTrap(trap_id))
  return true;
 if(trap_id < PCFX_PIO_TRAP_SENDCHK || trap_id > PCFX_PIO_TRAP_ENTRY)
  return false;

 uint32 ret = 0;
 switch(trap_id)
 {
  case PCFX_PIO_TRAP_SENDCHK:
   ret = 1;
   break;
  case PCFX_PIO_TRAP_RECVCHK:
   ret = 0;
   break;
  case PCFX_PIO_TRAP_FOPEN:
  {
   char file[1024], mode[32];
   PCFX_ReadRAMString(V810_GetPR(6), file, sizeof(file));
   PCFX_ReadRAMString(V810_GetPR(7), mode, sizeof(mode));
   FILE* fp = PCFX_PIOOpenHostFile(file, mode[0] ? mode : "rb");
   if(!fp)
   {
    PCFXPIOError = -ENOENT;
    ret = (uint32)-1;
   }
   else
    ret = (uint32)PCFX_PIOAllocHandle(fp);
   break;
  }
  case PCFX_PIO_TRAP_FREAD:
  {
   FILE* fp = PCFX_PIOFileFromHandle(V810_GetPR(6));
   const uint32 len = V810_GetPR(7);
   uint8* dst = PCFX_RAMPtr(V810_GetPR(8), len ? len : 1);
   if(!fp || !dst || !len)
   {
    ret = (uint32)-1;
    if(!dst) PCFXPIOError = -EFAULT;
   }
   else
   {
    size_t got = fread(dst, 1, len, fp);
    if(!got && ferror(fp)) { PCFXPIOError = -EIO; ret = (uint32)-1; }
    else ret = (uint32)got;
   }
   break;
  }
  case PCFX_PIO_TRAP_FWRITE:
  {
   FILE* fp = PCFX_PIOFileFromHandle(V810_GetPR(6));
   const uint32 len = V810_GetPR(7);
   uint8* src = PCFX_RAMPtr(V810_GetPR(8), len ? len : 1);
   if(!fp || !src || !len)
   {
    ret = (uint32)-1;
    if(!src) PCFXPIOError = -EFAULT;
   }
   else
   {
    size_t put = fwrite(src, 1, len, fp);
    if(!put && ferror(fp)) { PCFXPIOError = -EIO; ret = (uint32)-1; }
    else ret = (uint32)put;
   }
   break;
  }
  case PCFX_PIO_TRAP_FSEEK:
  {
   FILE* fp = PCFX_PIOFileFromHandle(V810_GetPR(6));
   const long pos = (long)(int32)V810_GetPR(7);
   const int whence = (int)V810_GetPR(8);
   int host_whence = SEEK_SET;
   if(whence == 1) host_whence = SEEK_CUR;
   else if(whence == 2) host_whence = SEEK_END;
   if(!fp || fseek(fp, pos, host_whence) != 0)
   {
    PCFXPIOError = -EIO;
    ret = (uint32)-1;
   }
   else
   {
    long p = ftell(fp);
    ret = (p < 0) ? 0 : (uint32)p;
   }
   break;
  }
  case PCFX_PIO_TRAP_FCLOSE:
  {
   const uint32 handle = V810_GetPR(6);
   if(handle < PCFX_PIO_MAX_FILES && PCFXPIOFiles[handle].fp)
   {
    fclose(PCFXPIOFiles[handle].fp);
    PCFXPIOFiles[handle].fp = NULL;
   }
   ret = 0;
   break;
  }
  case PCFX_PIO_TRAP_PUTCHAR:
   ret = 0;
   break;
  case PCFX_PIO_TRAP_PUTSTR:
   // Keep PIO debug output quiet in normal frontends.  File I/O side effects
   // are what GMAKER samples require; text output is optional.
   ret = 0;
   break;
  case PCFX_PIO_TRAP_GETCHAR:
   ret = (uint32)-1;
   break;
  case PCFX_PIO_TRAP_GETERROR:
   ret = (uint32)PCFXPIOError;
   break;
  case PCFX_PIO_TRAP_ENTRY:
   ret = 0;
   break;
 }

 PCFX_PIOTrapReturn(ret);
 return true;
}

static uint32 HuEXE_ReadBE32(const uint8* p)
{
 return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) | ((uint32)p[2] << 8) | (uint32)p[3];
}

/* HuEXE public symbol table: the records at sym_off and the NUL-terminated
 * names at sym_off+sym_size are parallel lists, the n-th record naming the
 * n-th string.  Records are not fixed-size: the type byte's bit 1 selects the
 * long form.
 *   short (A0h/A1h): type, 24-bit big-endian address           -- 4 bytes
 *   long  (A2h/A3h): type, one flag byte, 32-bit BE address    -- 6 bytes
 * (bit 0 is the segment class, text/data; it does not change the size.)
 * GMAKER links the first symbols short and the rest long once addresses pass
 * what the linker keeps short, so indexing the records as 4-byte words drifts
 * after the first long one: Bully Off's __start then resolves into the middle
 * of another routine and its pio_* stubs into random RAM.  SOUND.EX is all
 * long A2h/A3h records.  Walk the records and names together; stop at the first
 * unknown type rather than guess at what follows it. */
typedef bool (*HuEXE_SymbolVisitor)(const char* name, uint32 address, void* ctx);

static void HuEXE_ForEachSymbol(const uint8* data, size_t size, HuEXE_SymbolVisitor visit, void* ctx)
{
 if(!data || size < 0x40 || !visit)
  return;

 const uint32 sym_off = HuEXE_ReadBE32(data + 0x14);
 const uint32 sym_size = HuEXE_ReadBE32(data + 0x18);
 const uint32 str_size = HuEXE_ReadBE32(data + 0x1C);

 if(sym_off >= size || sym_size > size - sym_off)
  return;
 const uint32 str_off = sym_off + sym_size;
 if(str_off >= size || str_size > size - str_off)
  return;

 const uint8* rec = data + sym_off;
 const uint8* const rec_end = rec + sym_size;
 uint32 pos = str_off;
 const uint32 str_end = str_off + str_size;

 while(pos < str_end && rec < rec_end)
 {
  const uint8 type = rec[0];
  uint32 address;

  if((type & 0xFC) != 0xA0)
   return;
  if(type & 0x02)
  {
   if(rec_end - rec < 6)
    return;
   address = HuEXE_ReadBE32(rec + 2);
   rec += 6;
  }
  else
  {
   if(rec_end - rec < 4)
    return;
   address = ((uint32)rec[1] << 16) | ((uint32)rec[2] << 8) | (uint32)rec[3];
   rec += 4;
  }

  const char* name = (const char*)&data[pos];
  uint32 len = 0;
  while(pos + len < str_end && data[pos + len])
   len++;
  if(pos + len >= str_end)   /* unterminated last name */
   return;

  if(len && !visit(name, address, ctx))
   return;

  pos += len + 1;
 }
}

typedef struct
{
 const char* name;
 uint32 address;
 bool found;
} HuEXE_SymbolQuery;

static bool HuEXE_FindVisitor(const char* name, uint32 address, void* ctx)
{
 HuEXE_SymbolQuery* q = (HuEXE_SymbolQuery*)ctx;
 if(strcmp(name, q->name))
  return true;
 q->address = address;
 q->found = true;
 return false;
}

static bool HuEXE_FindPublicSymbol(const uint8* data, size_t size, const char* name, uint32* address)
{
 if(!name || !address)
  return false;
 HuEXE_SymbolQuery q = { name, 0, false };
 HuEXE_ForEachSymbol(data, size, HuEXE_FindVisitor, &q);
 if(q.found)
  *address = q.address;
 return q.found;
}

static bool HuEXE_IsPIOStubSymbol(const char* name)
{
 if(!name)
  return false;
 return !strcmp(name, "pio_sendchk") || !strcmp(name, "pio_recvchk") ||
        !strcmp(name, "pio_fwrite")  || !strcmp(name, "pio_fread") ||
        !strcmp(name, "pio_fseek")   || !strcmp(name, "pio_fopen") ||
        !strcmp(name, "pio_fclose")  || !strcmp(name, "pio_putchar") ||
        !strcmp(name, "pio_putstr")  || !strcmp(name, "pio_getchar") ||
        !strcmp(name, "pio_geterror") || !strcmp(name, "___pio_entry") ||
        !strcmp(name, "__pio_entry");
}

static uint8 HuEXE_PIOTrapIDForSymbol(const char* name)
{
 if(!name) return 0;
 if(!strcmp(name, "pio_sendchk"))  return PCFX_PIO_TRAP_SENDCHK;
 if(!strcmp(name, "pio_recvchk"))  return PCFX_PIO_TRAP_RECVCHK;
 if(!strcmp(name, "pio_fwrite"))   return PCFX_PIO_TRAP_FWRITE;
 if(!strcmp(name, "pio_fread"))    return PCFX_PIO_TRAP_FREAD;
 if(!strcmp(name, "pio_fseek"))    return PCFX_PIO_TRAP_FSEEK;
 if(!strcmp(name, "pio_fopen"))    return PCFX_PIO_TRAP_FOPEN;
 if(!strcmp(name, "pio_fclose"))   return PCFX_PIO_TRAP_FCLOSE;
 if(!strcmp(name, "pio_putchar"))  return PCFX_PIO_TRAP_PUTCHAR;
 if(!strcmp(name, "pio_putstr"))   return PCFX_PIO_TRAP_PUTSTR;
 if(!strcmp(name, "pio_getchar"))  return PCFX_PIO_TRAP_GETCHAR;
 if(!strcmp(name, "pio_geterror")) return PCFX_PIO_TRAP_GETERROR;
 if(!strcmp(name, "___pio_entry") || !strcmp(name, "__pio_entry")) return PCFX_PIO_TRAP_ENTRY;
 return 0;
}

static void HuEXE_WriteLE16ToRAM(uint32 address, uint16 value)
{
 if(address + 1 >= 0x200000)
  return;
 RAM[address + 0] = (uint8)(value & 0xFF);
 RAM[address + 1] = (uint8)(value >> 8);
}

static void HuEXE_WritePIOTrapStub(uint32 address, uint8 trap_id)
{
 if(address + 3 >= 0x200000)
  return;
 // V810 TRAP immediate encoding is 0x6000 | imm5.  The emulator trap handler
 // services GMAKER/PIOLIB calls and returns through r31 after placing the
 // scalar result in r10.  The jmp [r31] fallback is left in place for safety if
 // a debugger advances past the trap manually.
 HuEXE_WriteLE16ToRAM(address + 0, (uint16)(0x6000 | (trap_id & 0x1F)));
 HuEXE_WriteLE16ToRAM(address + 2, 0x181F);
}

static bool HuEXE_PatchVisitor(const char* name, uint32 address, void* ctx)
{
 (void)ctx;
 if(HuEXE_IsPIOStubSymbol(name) && address < 0x200000)
 {
  const uint8 trap_id = HuEXE_PIOTrapIDForSymbol(name);
  if(trap_id)
   HuEXE_WritePIOTrapStub(address, trap_id);
 }
 return true;
}

static void HuEXE_PatchPIOStubs(const uint8* data, size_t size)
{
 HuEXE_ForEachSymbol(data, size, HuEXE_PatchVisitor, NULL);
}

static bool HuEXE_LoadSegments(const uint8* data, size_t size, uint32* start_pc)
{
 if(!data || size < 0x40 || memcmp(data, "HuEXE001", 8))
  return false;

 const uint32 segment_count = HuEXE_ReadBE32(data + 0x0C);
 const uint32 segment_table = 0x40;

 if(segment_count > 256 || segment_table + (uint64)segment_count * 0x30 > size)
  return false;

 for(uint32 i = 0; i < segment_count; i++)
 {
  const uint8* sh = data + segment_table + i * 0x30;
  const uint32 file_off = HuEXE_ReadBE32(sh + 0x10);
  const uint32 mem_size = HuEXE_ReadBE32(sh + 0x14);
  const uint32 load_addr = HuEXE_ReadBE32(sh + 0x24);

  if(!mem_size)
   continue;
  if(load_addr >= 0x200000 || mem_size > 0x200000 - load_addr)
   return false;

  if(file_off && file_off < size)
  {
   const uint32 copy_size = (mem_size <= size - file_off) ? mem_size : (uint32)(size - file_off);
   memcpy(RAM + load_addr, data + file_off, copy_size);
   if(copy_size < mem_size)
    memset(RAM + load_addr + copy_size, 0, mem_size - copy_size);
  }
  else
  {
   memset(RAM + load_addr, 0, mem_size);
  }
 }

 HuEXE_PatchPIOStubs(data, size);

 uint32 pc = 0;
 if(HuEXE_FindPublicSymbol(data, size, "__start", &pc) || HuEXE_FindPublicSymbol(data, size, "main", &pc))
 {
  if(pc < 0x200000)
  {
   *start_pc = pc;
   return true;
  }
 }

 // GMAKER's documented default link address is 0x8000 when -P8000 is used.
 *start_pc = 0x8000;
 return true;
}

/* A GMAKER program is started from the PC by its START.BAT, a debugger
 * command line such as Bully Off's
 *     fxdb ysound;ybullyoff;rg
 * "y<name>" loads the HuEXE <name>[.EX] into console RAM, "rg" runs the last
 * one loaded.  Bully Off's SOUND.EX is only data: one segment, sound_dseg, at
 * 30000h, holding the PSG driver's song and effect tables.  Loaded without
 * it, the driver reads NULL table pointers when it starts a tune (the game
 * over jingle, the next round), follows them into the BIOS ROM and jumps off
 * the end of its command switch, and the game hangs.
 * Read START.BAT next to the program and queue every other HuEXE it loads,
 * in order, to be loaded before the program itself. */
static FILE* HuEXE_OpenInBaseDir(const char* name)
{
 if(!HuEXEBaseDir[0] || !name || !name[0])
  return NULL;
 char joined[2048];
 snprintf(joined, sizeof(joined), "%s/%s", HuEXEBaseDir, name);
 FILE* fp = fopen(joined, "rb");
#if !defined(_WIN32) && !defined(PCFX_WASM)
 if(!fp)
  fp = PCFX_PIOOpenCaseless(HuEXEBaseDir, name, "rb");
#endif
 return fp;
}

static uint8* HuEXE_ReadWholeFile(FILE* fp, size_t* size_out)
{
 *size_out = 0;
 if(fseek(fp, 0, SEEK_END) != 0)
  return NULL;
 const long len = ftell(fp);
 if(len <= 0 || len > 0x400000 || fseek(fp, 0, SEEK_SET) != 0)
  return NULL;
 uint8* buf = (uint8*)malloc((size_t)len);
 if(!buf)
  return NULL;
 if(fread(buf, 1, (size_t)len, fp) != (size_t)len)
 {
  free(buf);
  return NULL;
 }
 *size_out = (size_t)len;
 return buf;
}

/* The file name of path without directory or extension. */
static void HuEXE_BaseStem(const char* path, char* out, size_t out_size)
{
 const char* b = path;
 for(const char* p = path; *p; p++)
  if(*p == '/' || *p == '\\' || *p == ':')
   b = p + 1;
 snprintf(out, out_size, "%s", b);
 char* dot = strrchr(out, '.');
 if(dot)
  *dot = 0;
}

static void HuEXE_ReadStartBatch(const char* main_path)
{
 FILE* bat = HuEXE_OpenInBaseDir("START.BAT");
 if(!bat)
  return;

 char main_stem[256];
 HuEXE_BaseStem(main_path, main_stem, sizeof(main_stem));

 char line[1024];
 while(fgets(line, sizeof(line), bat))
 {
  char* p = line;
  while(*p == ' ' || *p == '\t')
   p++;
  if(strncasecmp(p, "fxdb", 4) || (p[4] != ' ' && p[4] != '\t'))
   continue;
  p += 4;

  /* Commands are separated by ';'. */
  char* next = p;
  while(next && *next)
  {
   char* cmd = next;
   next = strpbrk(cmd, ";\r\n");
   if(next)
    *next++ = 0;
   while(*cmd == ' ' || *cmd == '\t')
    cmd++;
   if(*cmd != 'y' && *cmd != 'Y')
    continue;
   cmd++;
   while(*cmd == ' ' || *cmd == '\t')
    cmd++;
   size_t n = strlen(cmd);
   while(n && (cmd[n - 1] == ' ' || cmd[n - 1] == '\t'))
    cmd[--n] = 0;
   if(!n)
    continue;

   char stem[256];
   HuEXE_BaseStem(cmd, stem, sizeof(stem));
   if(!strcasecmp(stem, main_stem))
    continue;   /* the program itself */
   if(PendingHuEXEPreloadCount >= PCFX_HUEXE_MAX_PRELOADS)
    break;

   char file[300];
   snprintf(file, sizeof(file), "%s%s", cmd, strchr(cmd, '.') ? "" : ".EX");
   FILE* fp = HuEXE_OpenInBaseDir(file);
   if(!fp)
   {
    fprintf(stderr, "PC-FX: START.BAT loads %s, which is not next to the program.\n", file);
    continue;
   }
   size_t size = 0;
   uint8* data = HuEXE_ReadWholeFile(fp, &size);
   fclose(fp);
   if(!data || size < 0x40 || memcmp(data, "HuEXE001", 8))
   {
    free(data);
    continue;
   }
   PendingHuEXEPreload[PendingHuEXEPreloadCount] = data;
   PendingHuEXEPreloadSize[PendingHuEXEPreloadCount] = size;
   PendingHuEXEPreloadCount++;
  }
 }
 fclose(bat);
}

static void HuEXE_LoadPreloads(void)
{
 for(unsigned i = 0; i < PendingHuEXEPreloadCount; i++)
 {
  uint32 ignored_pc = 0;
  HuEXE_LoadSegments(PendingHuEXEPreload[i], PendingHuEXEPreloadSize[i], &ignored_pc);
 }
}

static int LoadHuEXE(const char* name)
{
 PCFX_GamePatchForget();
 PCFX_PathDirname(name, HuEXEBaseDir, sizeof(HuEXEBaseDir));
 EmuFlags = CDGE_FLAG_FXGA;
#ifdef HAVE_HUC6273
 PCFX_ApplyHuC6273Presence();
#endif
 cdifs = NULL;
 CD_TrayOpen = false;
 CD_SelectedDisc = -1;
 PCFX_ClearPendingHuEXEUpload();

 LoadingHuEXE = true;
 const bool common_loaded = LoadCommon(NULL);
 LoadingHuEXE = false;
 if(!common_loaded)
  return 0;

 struct MDFNFILE* EXEFile = file_open(name);
 if(!EXEFile)
  return 0;

 HuEXE_ReadStartBatch(name);
 PCFX_Power();

 uint32 start_pc = 0;
 if(CurrentBIOSKind == PCFX_BIOS_FXGA)
 {
  const uint8* exe_data = EXEFile->data;
  const size_t exe_size = EXEFile->size;
  if(!HuEXE_LoadSegments(exe_data, exe_size, &start_pc))
  {
   file_close(EXEFile);
   return 0;
  }
  memset(RAM, 0x00, 2048 * 1024);
  PendingHuEXEImage = (uint8*)malloc(exe_size);
  if(!PendingHuEXEImage) { file_close(EXEFile); return 0; }
  memcpy(PendingHuEXEImage, exe_data, exe_size);
  PendingHuEXEImageSize = exe_size;
  PendingHuEXEStartPC = start_pc;
  PendingHuEXEUploadFrames = PCFXGA_HUEXE_UPLOAD_DELAY_FRAMES;
  PendingHuEXEUpload = true;
  file_close(EXEFile);
  ForceEventUpdates(v810_timestamp);
  return 1;
 }

 HuEXE_LoadPreloads();
 const bool loaded = HuEXE_LoadSegments(EXEFile->data, EXEFile->size, &start_pc);
 file_close(EXEFile);
 PCFX_ClearPendingHuEXEUpload();
 if(!loaded)
  return 0;

 V810_SetPC(start_pc & ~1U);
 V810_SetPR(3, 0x00000E00);
 ForceEventUpdates(v810_timestamp);
 return 1;
}

/* PCFXBoot raw cartridge images are V810 code copied to main RAM at $8000;
 * they have no HuEXE header or CD boot sectors.  The real boot cartridge
 * hands control to the program with KING in 4 MiB mode, so establish that
 * state before entering the image. */
static int LoadPCFXBoot(const char* name)
{
 PCFX_GamePatchForget();
 struct MDFNFILE *BootFile = file_open(name);
 if(!BootFile)
  return 0;
 if(!BootFile->size || BootFile->size > 0x200000 - 0x8000)
 {
  file_close(BootFile);
  return 0;
 }

 HuEXEBaseDir[0] = 0;
 EmuFlags = PCFX_SystemModeForcesFXGA() ? CDGE_FLAG_FXGA : 0;
#ifdef HAVE_HUC6273
 PCFX_ApplyHuC6273Presence();
#endif
 cdifs = NULL;
 CD_TrayOpen = false;
 CD_SelectedDisc = -1;
 PCFX_ClearPendingHuEXEUpload();
 LoadingHuEXE = false;

 if(!LoadCommon(NULL))
 {
  file_close(BootFile);
  return 0;
 }

 PCFX_Power();
 memset(RAM, 0x00, 2048 * 1024);
 memcpy(RAM + 0x8000, BootFile->data, BootFile->size);
 file_close(BootFile);

 KING_Write16(v810_timestamp, 0x600, 0x61);
 KING_Write16(v810_timestamp, 0x604, 1);
 V810_SetPC(0x8000);
 V810_SetPR(3, 0x00000E00);
 ForceEventUpdates(v810_timestamp);
 return 1;
}

static int OpenCDList(const char *devicename, CDIFList *out)
{
 if(!devicename || !out)
  return 0;

 memset(out, 0, sizeof(*out));

 if(strlen(devicename) > 4 && !strcasecmp(devicename + strlen(devicename) - 4, ".m3u"))
 {
  PathList file_list;
  memset(&file_list, 0, sizeof(file_list));
  if(!ReadM3U(&file_list, devicename, 0))
   return 0;
  for(unsigned i = 0; i < file_list.count; i++)
  {
   CDIF* cdif = CDIF_Open_C(file_list.items[i], false);
   if(!cdif || !CDIFList_Push(out, cdif))
   {
    if(cdif) CDIF_Close_C(cdif);
    CDIFList_Clear(out);
    return 0;
   }
  }
 }
 else
 {
  CDIF* cdif = CDIF_Open_C(devicename, false);
  if(!cdif || !CDIFList_Push(out, cdif))
  {
   if(cdif) CDIF_Close_C(cdif);
   return 0;
  }
 }
 return out->count ? 1 : 0;
}

uint8_t MDFNI_LoadCD(const char *devicename)
{
 HuEXEBaseDir[0] = 0;
 uint8 LayoutMD5[16];
 (void)LayoutMD5;
 CDIFList_Clear(&CDInterfaces);

 if(!OpenCDList(devicename, &CDInterfaces))
  return 0;

 struct md5_context layout_md5;
 mednafen_md5_starts(&layout_md5);
 for(unsigned i = 0; i < CDInterfaces.count; i++)
 {
  TOC toc;
  CDIF_ReadTOC_C(CDInterfaces.items[i], &toc);
  mednafen_md5_update_u32_as_lsb(&layout_md5, toc.first_track);
  mednafen_md5_update_u32_as_lsb(&layout_md5, toc.last_track);
  mednafen_md5_update_u32_as_lsb(&layout_md5, toc.tracks[100].lba);
  for(uint32 track = toc.first_track; track <= toc.last_track; track++)
  {
   mednafen_md5_update_u32_as_lsb(&layout_md5, toc.tracks[track].lba);
   mednafen_md5_update_u32_as_lsb(&layout_md5, toc.tracks[track].control & 0x4);
  }
 }
 mednafen_md5_finish(&layout_md5, LayoutMD5);

 if(!(LoadCD(&CDInterfaces)))
 {
  CDIFList_Clear(&CDInterfaces);
  return 0;
 }
 return 1;
}

int PCFX_SwapCD(const char *path)
{
 if(!path || !path[0] || !cdifs)
  return 0;

 CDIFList new_list;
 if(!OpenCDList(path, &new_list))
  return 0;

 /* Open the new image before disturbing the current drive state.  Once the
  * image is known-good, emulate an eject, close the old image(s), install the
  * new list, and close the tray.  SCSICD_SetDisc(..., false) on tray close
  * raises UNIT ATTENTION / disc-changed state for software that polls the
  * drive after a multi-disc prompt. */
 SCSICD_SetDisc(true, NULL, false);
 CDIFList_Clear(cdifs);
 *cdifs = new_list;
 CD_SelectedDisc = cdifs->count ? 0 : -1;
 CD_TrayOpen = false;
 SCSICD_SetDisc(false, CD_SelectedDisc >= 0 ? cdifs->items[CD_SelectedDisc] : NULL, false);
 return CD_SelectedDisc >= 0;
}

static uint8_t MDFNI_LoadBIOSOnly(void)
{
 PCFX_GamePatchForget();
 HuEXEBaseDir[0] = 0;
 EmuFlags = PCFX_SystemModeForcesFXGA() ? CDGE_FLAG_FXGA : 0;
#ifdef HAVE_HUC6273
 PCFX_ApplyHuC6273Presence();
#endif
 cdifs = NULL;
 CD_TrayOpen = false;
 CD_SelectedDisc = -1;
 PCFX_ClearPendingHuEXEUpload();
 LoadingHuEXE = false;

 if(!LoadCommon(NULL))
  return 0;

 PCFX_Power();
 return 1;
}

static uint8_t MDFNI_LoadGame(const char *name)
{
   if(!name || !name[0])
      return MDFNI_LoadBIOSOnly();
   const size_t len = strlen(name);
   if(CDIF_IsPhysicalPath_C(name))
      return (MDFNI_LoadCD(name));
   if(len > 4 && (!strcasecmp(name + len - 4, ".cue") || !strcasecmp(name + len - 4, ".ccd") ||
#ifdef HAVE_CHD
   !strcasecmp(name + len - 4, ".chd") ||
#endif
   !strcasecmp(name + len - 4, ".toc") || !strcasecmp(name + len - 4, ".m3u") ||
   !strcasecmp(name + len - 4, ".bin") || !strcasecmp(name + len - 4, ".iso") || !strcasecmp(name + len - 4, ".img")))
   {
      return (MDFNI_LoadCD(name));
   }
   if((len > 3 && !strcasecmp(name + len - 3, ".ex")) || (len > 4 && !strcasecmp(name + len - 4, ".exe")))
      return LoadHuEXE(name);
   if(len > 9 && !strcasecmp(name + len - 9, ".pcfxboot"))
      return LoadPCFXBoot(name);
   return 0;
}

static int FinishLoadMemory(void)
{
	PCFX_SetControllerType(option.type_controller);
	input_buf[1] = 0;
	KING_SetPixelFormat();
	SoundBox_SetSoundRate(SOUND_OUTPUT_FREQUENCY);
	return 1;
}

int Load_Game_Memory(char* path)
{
	const int loaded = MDFNI_LoadGame(path);
	if(!loaded)
		return 0;
	return FinishLoadMemory();
}

int Load_PCfxBoot_Memory(char* path)
{
	if(!LoadPCFXBoot(path))
		return 0;
	return FinishLoadMemory();
}

int Load_BIOS_Memory(void)
{
	if(!MDFNI_LoadBIOSOnly())
		return 0;
	return FinishLoadMemory();
}

void PCFX_SoftReset(void)
{
	/* Reload the original BIOS image before reset so changed in-memory BIOS
	 * patch options are applied and previously applied patches are removed
	 * cleanly when their option is disabled. */
	PCFX_ReloadCurrentBIOSROM();
	PCFX_Reset();
}

static void update_input(void)
{
	Read_General_Input();
	for(int p = 0; p < MAX_PLAYERS; p++)
	{
		if(port_ctype[p] == 1)
		{
			/* PC-FX mouse. There is a single host mouse, so the first mouse
			   port consumes the pointer delta; a second mouse port (rare) sees
			   the already-drained delta and only shares the buttons. */
			input_buf[p] = 0;
			mousedata[p][0] = (int)roundf( (float)Read_Mouse_X() * mouse_sensitivity);
			mousedata[p][1] = (int)roundf( (float)Read_Mouse_Y() * mouse_sensitivity);
			mousedata[p][2] = Read_Mouse_buttons();
		}
		else
		{
			input_buf[p] = Read_Pad_Input_Player((unsigned)p);
			mousedata[p][0] = 0;
			mousedata[p][1] = 0;
			mousedata[p][2] = 0;
		}
	}
}

static uint64_t video_frames, audio_frames;

#ifdef V810_PROFILE
extern void king_prof_report(unsigned long long frames);
extern void king_prof_newfield(void);
static void v810_prof_atexit(void) { v810_prof_report(video_frames); king_prof_report(video_frames); }
#endif

#if defined(FRAMESKIP) || defined(FORCE_FRAMESKIP)

#ifndef FORCE_FRAMESKIP
static uint32_t Timer_Read(void) 
{
	/* Timing. */
	struct timeval tval;
  	gettimeofday(&tval, 0);
	return (((tval.tv_sec*1000000) + (tval.tv_usec)));
}
static long lastTick = 0, newTick;
static uint32_t FPS = MEDNAFEN_CORE_TIMING_FPS;
#endif
static uint32_t SkipCnt = 0;
static uint32_t FrameSkip;
static const uint32_t TblSkip[5][5] = {
    {0, 0, 0, 0, 0},
    {0, 0, 0, 0, 1},
    {0, 0, 0, 1, 1},
    {0, 0, 1, 1, 1},
    {0, 1, 1, 1, 1},
};
#endif


static void PCFX_ServicePendingHuEXEUpload(void)
{
 if(!PendingHuEXEUpload)
  return;
 if(PendingHuEXEUploadFrames)
 {
  PendingHuEXEUploadFrames--;
  return;
 }

 uint32 start_pc = PendingHuEXEStartPC;
 HuEXE_LoadPreloads();
 if(PendingHuEXEImage && PendingHuEXEImageSize && HuEXE_LoadSegments(PendingHuEXEImage, PendingHuEXEImageSize, &start_pc))
 {
  V810_SetPC(start_pc & ~1U);
  V810_SetPR(3, 0x00000E00);
  ForceEventUpdates(v810_timestamp);
 }
 PCFX_ClearPendingHuEXEUpload();
}

void Emulation_Run()
{
#ifdef PCFX_HEADLESS
   pcfx_headless_video_set_full_width(WantHuC6273 ? 1 : 0);
#endif
#ifdef PCFX_WIN32
   PCFX_Win32_SetFullWidth(WantHuC6273 ? 1 : 0);
#endif
   PCFX_ServicePendingHuEXEUpload();
   /* Game patches: code/data fixes in console RAM, applied once their
      original bytes are present (see pcfx_game_patches.c). */
   PCFX_GamePatchService(RAM, RAM ? 0x200000 : 0);
	EmulateSpecStruct spec = {0};
	static int16_t sound_buf[0x10000];
	static int32 rects[FB_MAX_HEIGHT];
	rects[0] = ~0;

	update_input();

	spec.SoundRate = SOUND_OUTPUT_FREQUENCY;
	spec.SoundBuf = sound_buf;
	spec.LineWidths = rects;
	spec.SoundBufMaxSize = sizeof(sound_buf) / 2;
	spec.SoundVolume = 1.0;
	spec.soundmultiplier = 1.0;
	spec.SoundBufSize = 0;
#if defined(FRAMESKIP) || defined(FORCE_FRAMESKIP)
#ifdef FORCE_FRAMESKIP
	FrameSkip = 4;
#endif
	SkipCnt++;
	if (SkipCnt > 4) SkipCnt = 0;
	spec.skip = TblSkip[FrameSkip][SkipCnt];
#else
	spec.skip = 0;
#endif
	Emulate(&spec);
#ifdef PCFX_HEADLESS
   pcfx_headless_video_set_display_width(spec.DisplayRect.w);
#endif
#ifdef PCFX_WIN32
   PCFX_Win32_SetDisplayWidth(spec.DisplayRect.w);
   /* One 480i field (or one 240p frame) was just drawn into the framebuffer.
      Filter it now; window repaints must only redraw the filtered result. */
   PCFX_Win32_ApplyField();
#endif

   //int16 *const SoundBuf = spec.SoundBuf + spec.SoundBufSizeALMS * curgame->soundchan;
   int32 SoundBufSize = spec.SoundBufSize - spec.SoundBufSizeALMS;
   //const int32 SoundBufMaxSize = spec.SoundBufMaxSize - spec.SoundBufSizeALMS;

   spec.SoundBufSize = spec.SoundBufSizeALMS + SoundBufSize;
   Update_Video_Ingame();

   audio_frames += spec.SoundBufSize;
   
#ifdef FRAMESKIP
	newTick = Timer_Read();
	if ( (newTick) - (lastTick) > 1000000) 
	{
		FPS = video_frames;
		video_frames = 0;
		lastTick = newTick;
		if (FPS >= 60)
		{
			FrameSkip = 0;
		}
		else
		{
			if (FPS > 55) FrameSkip = 2;
			else if (FPS > 45) FrameSkip = 3;
			else FrameSkip = 4;
		}
	}
	if (spec.skip == false) video_frames++;
#elif !defined(FORCE_FRAMESKIP)
	video_frames++;
#endif
#ifdef V810_PROFILE
	king_prof_newfield();
#endif
	Audio_Write((int16_t*) spec.SoundBuf, spec.SoundBufSize);
}

static size_t serialize_size;

size_t PCFX_StateSerializeSize(void)
{
   StateMem st;

   st.data           = NULL;
   st.loc            = 0;
   st.len            = 0;
   st.malloced       = 0;
   st.initial_malloc = 0;

   if (!MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL))
   {
      free(st.data);
      serialize_size = 0;
      return 0;
   }

   serialize_size = st.len;
   free(st.data);
   return serialize_size;
}

bool PCFX_StateSerialize(void *data, size_t size)
{
   if(!data || !size)
      return false;

   StateMem st;
   st.data           = NULL;
   st.loc            = 0;
   st.len            = 0;
   st.malloced       = 0;
   st.initial_malloc = (uint32_t)(size > 0xFFFFFFFFu ? 0xFFFFFFFFu : size);

   const bool ret = MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL) ? true : false;
   if(!ret || st.len > size)
   {
      free(st.data);
      return false;
   }

   memcpy(data, st.data, st.len);
   if(st.len < size)
      memset((uint8_t*)data + st.len, 0, size - st.len);
   serialize_size = st.len;
   free(st.data);
   return true;
}

size_t PCFX_StateLastSerializeSize(void)
{
   return serialize_size;
}

bool PCFX_StateSerializeMalloc(uint8_t **out_data, size_t *out_size)
{
   if(!out_data || !out_size)
      return false;
   *out_data = NULL;
   *out_size = 0;

   StateMem st;
   st.data           = NULL;
   st.loc            = 0;
   st.len            = 0;
   st.malloced       = 0;
   st.initial_malloc = (uint32_t)(serialize_size ? serialize_size : 32768);

   if(!MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL) || !st.data || !st.len)
   {
      free(st.data);
      return false;
   }

   *out_data = st.data;
   *out_size = st.len;
   serialize_size = st.len;
   return true;
}

bool PCFX_StateUnserialize(const void *data, size_t size)
{
   if(!data || size < 32)
      return false;

   StateMem st;

   st.data           = (uint8_t*)data;
   st.loc            = 0;
   st.len            = size;
   st.malloced       = 0;
   st.initial_malloc = 0;

   return MDFNSS_LoadSM(&st, 0, 0) ? true : false;
}

/* MDFN_MakeFName C++ string helper removed in C11 core path. */

bool SaveState(char* path, uint_fast8_t state)
{
   FILE* savefp;
   long file_size;
   char* buffer = NULL;
   bool ok = false;

   if(!path || !path[0])
      return false;

   if(state == 1)
   {
      savefp = fopen(path, "rb");
      if(!savefp)
         return false;
      if(fseek(savefp, 0, SEEK_END) || (file_size = ftell(savefp)) <= 0 || fseek(savefp, 0, SEEK_SET))
      {
         fclose(savefp);
         return false;
      }
      buffer = (char*)malloc((size_t)file_size);
      if(buffer && fread(buffer, 1, (size_t)file_size, savefp) == (size_t)file_size)
         ok = PCFX_StateUnserialize(buffer, (size_t)file_size);
      fclose(savefp);
   }
   else
   {
      uint8_t* state_data = NULL;
      size_t actual = 0;
      if(!PCFX_StateSerializeMalloc(&state_data, &actual))
         return false;
      buffer = (char*)state_data;
      savefp = fopen(path, "wb");
      if(!savefp)
         goto out;
      ok = fwrite(buffer, 1, actual, savefp) == actual;
      if(fclose(savefp))
         ok = false;
   }

out:
   free(buffer);
   return ok;
}


void SRAM_Save(char* path, uint_fast8_t state)
{	
	FILE* savefp;
	size_t file_size;
	if (state == 1)
	{
		savefp = fopen(path, "rb");
		if (savefp)
		{
			fseek(savefp, 0, SEEK_END);
			file_size = ftell(savefp);
			fseek(savefp, 0, SEEK_SET);
			fread((uint8_t*)SaveRAM, sizeof(uint8_t), file_size, savefp);
			fclose(savefp);
		}
	}
	else
	{
		file_size = sizeof(SaveRAM);
		if (file_size > 0)
		{
			savefp = fopen(path, "wb");
			if (savefp)
			{
				fwrite((uint8_t*)SaveRAM, sizeof(uint8_t), file_size, savefp);
				fclose(savefp);
			}
		}
	}
}

static void Clean_Emu(void)
{
   uint_fast8_t i;

   for(i = 0; i < 2; i++)
   {
      if(fx_vdc_chips[i])
      {
         VDC_Delete(fx_vdc_chips[i]);
         fx_vdc_chips[i] = NULL;
      }
   }

   FXINPUT_Kill();
#ifdef HAVE_HUC6273
   WantHuC6273 = false;
#endif
   SCSICD_SetDisc(true, NULL, true);
   CDIFList_Clear(&CDInterfaces);
   cdifs = NULL;
   CD_TrayOpen = false;
   CD_SelectedDisc = -1;
   RAINBOW_Close();
   KING_Close();
   SoundBox_Kill();
   PCFX_HLEBIOS_Shutdown();
   V810_Kill();

   // The allocated memory RAM and BIOSROM is free'd in V810_Kill()
   RAM = NULL;
   BIOSROM = NULL;
}

void PCFX_CoreClose(void)
{
   Clean_Emu();
}

#ifdef PCFX_HEADLESS
void PCFX_Headless_CoreClose(void)
{
   PCFX_CoreClose();
}

uint8_t* PCFX_Headless_CoreRAM(size_t* size)
{
   if(size) *size = 2048 * 1024;
   return RAM;
}

uint8_t* PCFX_Headless_CoreSaveRAM(size_t* size)
{
   if(size) *size = sizeof(SaveRAM);
   return SaveRAM;
}

void PCFX_Headless_CoreSetFXBMP(int plugged)
{
   ExBackupPlugged = plugged ? 1 : 0;
}
#endif

#if !defined(PCFX_HEADLESS) && !defined(PCFX_EXTERNAL_FRONTEND)
/* Main entrypoint of the emulator */
int main(int argc, char* argv[])
{
	printf("Starting PCFXEmu\n");
	if (argc < 2)
	{
		printf("Specify a ROM to load in memory\n");
		return 0;
	}
	
	snprintf(GameName_emu, sizeof(GameName_emu), "%s", basename(argv[1]));

	Init_Configuration();
	
	Emu_Init();
	Load_Game_Memory(argv[1]);
	
	Init_Video();
	Audio_Init();	
	Load_Configuration();
	
    // get the game ready
    while (!exit_vb)
    {
		switch(emulator_state)
		{
			case 0:
				Emulation_Run();
			break;
			case 1:
				Menu();
			break;
		}
    }
    
	Clean_Emu();
	Clean();
    Audio_Close();
    Video_Close();

    return 0;
}
#endif

#ifdef V810_PROFILE
uint32_t PCFX_KTRamLPA(void) { return RAM_LPA; }
/* the once-a-line bus hold at ts: hb[0] = clk into the hold period (PCFX_BusHoldAt's 'into', 0..1364), hb[1] = BusHoldW | mask << 8
 * | close << 20 | 1 << 31 (present); v810sim replays RAMHOLD for cache-off fetches from it */
void PCFX_KTBusHold(v810_timestamp_t ts, uint32_t hb[2])
{
 if(BusHoldR < 0) BusHoldInit();
 int32 into = (int32)(ts - KING_LineZeroTS - BusHoldR) % 1365; if(into < 0) into += 1365;
 hb[0] = (uint32_t)into; hb[1] = (uint32_t)(BusHoldW & 0xFF) | ((uint32_t)(BusHoldMask & 0xFFF) << 8) | ((uint32_t)(BusHoldClose & 1) << 20) | 0x80000000u;
}
void PCFX_KTRamTimes(int32_t ts, int32_t rel[2]) { rel[0] = (int32_t)(RAM_WrDone - ts); rel[1] = (int32_t)(RAM_LastTS - ts); }
void PCFX_KTParams(int32_t par[4]) { if(BusHoldR < 0) BusHoldInit(); if(FitLdDrain < 0) FitDrainInit(); par[0] = IODrain; par[1] = FitLdWin; par[2] = FitLdAdj; par[3] = FitLdDrain; }
#endif
