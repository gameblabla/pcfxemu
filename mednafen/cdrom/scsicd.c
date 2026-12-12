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

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include "scsicd.h"
#include "cdromif.h"
#include "seektime_pcfx.h"
#include "../pcfx/cd_xfer_debug.h"

#if defined(__SSE2__)
#include <xmmintrin.h>
#include <emmintrin.h>
#endif

#include "mednafen/sound/raw_audio.h"
#include "../mednafen.h"
#include "../settings.h"
#include "../mednafen-endian.h"
#include "../state_helpers.h"

static uint32 CD_DATA_TRANSFER_RATE;
static uint32 System_Clock;
static void (*CDIRQCallback)(int);
static void (*CDStuffSubchannels)(uint8, int);
static PCFX_RawAudioMixer *cdda_mixer;
static int WhichSystem;
/* ------------------------------------------------------------------------
 * PC-FX CD-ROM drive read-format model.
 *
 * Source: NEC SCSI documentation (SCSICMD_E.txt: 1-9 MODE SELECT, ch.3
 * SCSI-2 parameter list, ch.4 vendor-unique parameter list) and the NEC
 * CDR-75/77 manual (error judgement follows the sector header).
 *
 *  - MODE SELECT with PF=0 uses the 10-byte vendor-unique list: byte 4 =
 *    XA|SH|0|0|0|EC|EJ(2), byte 9 = retry count.  Parameter list length 0
 *    restores the defaults.
 *  - MODE SELECT with PF=1 uses the SCSI-2 list: 4-byte header, optional
 *    8-byte block descriptor (density at +0, block length at +5..+7), pages.
 *  - Defaults depend on the DISC ID in TOC point A0 (PSEC): ID 20h (CD-ROM
 *    XA) -> XA=1,SH=1,EJ=01, anything else -> XA=0,SH=0,EJ=00.  Retry = 15.
 *  - Defaults are restored by power-on, SCSI bus reset and disc change.
 *
 * Nothing here is derived from emulator folklore: block lengths that the
 * drive does not list (for example 2352, or 2324 under density 00h) are
 * refused with CHECK CONDITION.  Set PCFXEMU_CD_LEGACY=1 to restore the
 * earlier permissive behaviour for A/B comparisons.
 * ---------------------------------------------------------------------- */
typedef struct
{
	uint8  xa, sh, ec, ej;		/* vendor-unique list byte 4 */
	uint8  retry;			/* vendor-unique list byte 9 */
	uint8  scsi2;			/* set through PF=1 block descriptor */
	uint8  density;			/* SCSI-2 density code (00h / 81h) */
	uint16 block_len;		/* SCSI-2 block length */
} PCFXReadMode;

static PCFXReadMode PCFXMode;
/* Transfer length of the current mode.  Kept as a separate variable because
 * it is also what READ CAPACITY / MODE SENSE report (and what old savestates
 * stored). */
static uint16 PCFXSectorBytes = 2048;
static bool PCFXLegacyCD;	/* PCFXEMU_CD_LEGACY=1 */
bool SCSICD_LegacyBehaviour(void) { return PCFXLegacyCD; }
static bool PCFXCDTrace;	/* PCFXEMU_CD_TRACE=1 */

#define PCFXCDTRACE(...) do { if(PCFXCDTrace) { fprintf(stderr, "[CD] " __VA_ARGS__); fputc('\n', stderr); } } while(0)

static bool PCFXScsi2Valid(unsigned density, unsigned len)
{
	if(density == 0x00)
		return len == 2048 || len == 2336 || len == 2340;
	if(density == 0x81)
		return len == 2048 || len == 2056 || len == 2324 || len == 2332 || len == 2336 || len == 2340;
	return false;
}

/* Where in the 2352-byte raw sector the transferred window starts, and how
 * long it is, for the current mode.  False for combinations the drive does
 * not support. */
static bool PCFXModeView(const PCFXReadMode *m, unsigned *offset, unsigned *length)
{
	if(m->scsi2)
	{
		const unsigned len = m->block_len;

		if(!PCFXScsi2Valid(m->density, len))
			return false;
		*length = len;
		switch(len)
		{
			case 2048: *offset = (m->density == 0x81) ? 24 : 16; break;
			case 2324: *offset = 24; break;
			case 2340: *offset = 12; break;
			default:   *offset = 16; break;	/* 2056, 2332, 2336 */
		}
		return true;
	}

	switch(m->ej & 3)
	{
		case 0:
		case 1:
			if(!m->xa)
			{
				*offset = 16; *length = 2048;	/* Mode 1 and Mode 2 are not told apart */
			}
			else if(m->sh)
			{
				*offset = 24; *length = 2048;	/* subheader skipped: Form 1 user data */
			}
			else
			{
				*offset = 16; *length = 2056;	/* subheader + Form 1 user data */
			}
			return true;
		case 2:
			*offset = 16; *length = 2336;
			return true;
		default:
			*offset = 12; *length = 2340;
			return true;
	}
}

static bool PCFXModeIsXA(const PCFXReadMode *m)
{
	return m->scsi2 ? (m->density == 0x81) : (m->xa != 0);
}

static void PCFXModeRefresh(void)
{
	unsigned off = 0, len = 2048;

	if(PCFXModeView(&PCFXMode, &off, &len))
		PCFXSectorBytes = (uint16)len;
	else
		PCFXSectorBytes = 2048;
}

static void PCFXModeDefaults(uint8 disc_type)
{
	memset(&PCFXMode, 0, sizeof(PCFXMode));
	PCFXMode.retry = 15;
	if(disc_type == 0x20)
	{
		PCFXMode.xa = 1;
		PCFXMode.sh = 1;
		PCFXMode.ej = 1;
	}
	PCFXModeRefresh();
}

static CDIF *Cur_CDIF;
static bool TrayOpen;

static TOC toc;

// Internal operation to the SCSI CD unit.  Only pass 1 or 0 to these macros!
#define SetIOP(mask, set)	{ cd_bus.signals &= ~mask; if(set) cd_bus.signals |= mask; }

#define SetBSY(set)		SetIOP(SCSICD_BSY_mask, set)
#define SetIO(set)              SetIOP(SCSICD_IO_mask, set)
#define SetCD(set)              SetIOP(SCSICD_CD_mask, set)
#define SetMSG(set)             SetIOP(SCSICD_MSG_mask, set)

static inline void SetREQ(bool set)
{
 if(set && !REQ_signal)
  CDIRQCallback(SCSICD_IRQ_MAGICAL_REQ);

 SetIOP(SCSICD_REQ_mask, set);
}

#define SetkingACK(set)		SetIOP(SCSICD_kingACK_mask, set)
#define SetkingRST(set)         SetIOP(SCSICD_kingRST_mask, set)
#define SetkingSEL(set)         SetIOP(SCSICD_kingSEL_mask, set)
#define SetkingATN(set)         SetIOP(SCSICD_kingATN_mask, set)


enum
{
 QMode_Zero = 0,
 QMode_Time = 1,
 QMode_MCN = 2, // Media Catalog Number
 QMode_ISRC = 3 // International Standard Recording Code
};

typedef struct
{
	bool last_RST_signal;
	// The pending message to send(in the message phase)
	uint8 message_pending;

	bool status_sent, message_sent;

	// Pending error codes
	uint8 key_pending, asc_pending, ascq_pending, fru_pending;

	uint8 command_buffer[256];
	uint8 command_buffer_pos;
	uint8 command_size_left;

	// false if not all pending data is in the FIFO, true if it is.
	// Used for multiple sector CD reads.
	bool data_transfer_done;

	// To target(the cd unit), for "MODE SELECT" mainly
	uint8 data_out[8192];
	uint32 data_out_pos;
	uint32 data_out_size;

	bool DiscChanged;
	uint8 SubQBuf[4][0xC];		// One for each of the 4 most recent q-Modes.
	uint8 SubQBuf_Last[0xC];	// The most recent q subchannel data, regardless of q-mode.
	uint8 SubPWBuf[96];
} scsicd_t;


enum
{
	CDDASTATUS_PAUSED = -1,
	CDDASTATUS_STOPPED = 0,
	CDDASTATUS_PLAYING = 1,
	CDDASTATUS_SCANNING = 2,
};

enum
{
	PLAYMODE_SILENT = 0x00,
	PLAYMODE_NORMAL,
	PLAYMODE_INTERRUPT,
	PLAYMODE_LOOP,
};

typedef struct
{
 int32 CDDADivAcc;
 uint32 scan_sec_end;

 uint8 PlayMode;
 int32 CDDAVolume[2];
 int16 last_sample[2];
 int16 CDDASectorBuffer[1176];
 uint32 CDDAReadPos;

 int8 CDDAStatus;
 uint8 ScanMode;
 int32 CDDADiv;
 int CDDATimeDiv;

	int16 sr[2];

	uint8 OutPortChSelect[2];
	uint32 OutPortChSelectCache[2];
	int32 OutPortVolumeCache[2];

	float DeemphState[2][2];
} cdda_t;

void MakeSense(uint8 * target, uint8 key, uint8 asc, uint8 ascq, uint8 fru)
{
	memset(target, 0, 18);

	target[0] = 0x70;		// Current errors and sense data is not SCSI compliant
	target[2] = key;
	target[7] = 0x0A;
	target[12] = asc;		// Additional Sense Code
	target[13] = ascq;		// Additional Sense Code Qualifier
	target[14] = fru;		// Field Replaceable Unit code
}

static void InitModePages(void);

static scsicd_timestamp_t lastts;
static int64 monotonic_timestamp;

/* ---- Behaviour measured on a real PC-FX (NEC CD-ROM DRIVE:FX 1.1) with the DIAG5 lab ----------------
 *  * every command has a firmware latency before it answers (TEST UNIT READY costs ~16 fields in total,
 *    of which ~9 are the player's own polling);
 *  * after a SCSI bus reset the drive answers its next command with UNIT ATTENTION (sub-error 29h) and,
 *    for about a second, rejects address-bearing commands with END OF VOLUME (25h);
 *  * Mode 2 sectors read through a 2048/2056-byte (error correcting) window never succeed: the drive
 *    retries for ~4.5 s and then reports DATA FIELD UNCORRECT (11h); the 2324/2332/2336/2340 windows
 *    deliver them (Form 2 and formless alike) without any error judgement;
 *  * the first media access after the motor idled pays a ~1.2 s spin-up;
 *  * READ HEADER on an audio sector never completes.
 * PCFXEMU_CD_LEGACY=1 disables all of it. */
#define PCFX_FIELD_MS 16.6667f
#ifndef PCFX_CMD_LATENCY_FIELDS
#define PCFX_CMD_LATENCY_FIELDS 7.0f
#endif
static int32 PCFXCmdTimer;
static uint8 PCFXCmdCdb[16];
static void (*PCFXCmdFunc)(const uint8 *);
static uint8 PCFXCmdFlags;
static bool PCFXCmdIsRequestSense;
static int32 PCFXDeferCCTimer;
static int PCFXDeferKey, PCFXDeferAsc, PCFXDeferAscq;
static bool PCFXUnitAttention;
static int32 PCFXInitTimer;
static int32 PCFXRstHeld;		/* clocks RST has been held true (RESET HOLD TIME, see PCFXRstHoldClocks) */
static bool PCFXRstDone;		/* the current RST assertion has already reset the drive */
static int64 PCFXIdleClocks;
static int64 PCFXSpinStart;		/* monotonic time the motor last started */
static int32 PCFXReqWait;		/* DATA IN / STATUS: clocks until the drive raises REQ (-1: none due) */
static int32 PCFXStatusPhaseTimer;	/* DATA IN: clocks after last byte ACK before C/D rises to STATUS (-1: none) */
static int32 PCFXStatusReqPending;	/* clocks REQ stays low after entering STATUS before asserting (~70 us) */
static int32 PCFXBsyHoldTimer;		/* MESSAGE IN: clocks BSY stays asserted after ACK falls before BUS FREE (-1: none) */
/* Selection while CD-DA plays: the drive answers SEL (BSY, then the COMMAND phase) only at its next CD-DA sector
 * (1/75 s), so a host that selects it waits 0..13.3 ms.  Not measured on the bus: fitted to FE_game's campfire
 * footage (fe_verify.mkv 2026-12-01), where the game selects the drive with interrupts off a few lines before its floor
 * and 14 of ~38 subchannel queries left a 4..52-line black band from the horizon down (docs/cd-drive-model.md).
 * PCFX_CD_SEL_TICK=0 answers at once, as before. */
static uint8 PCFXSelWait, PCFXSelOK;
static bool PCFXSelTick(void)
{
	static int v = -1;
	if(v < 0) { const char *e = getenv("PCFX_CD_SEL_TICK"); v = !(e && e[0] == '0'); }
	return v != 0;
}
static uint32 PCFXRAStart;		/* read-ahead: the first sector after the last read, ... */
static int64 PCFXRATime;		/* ... when the drive started reading it, ... */
static bool PCFXRAValid;		/* ... and whether it is still reading ahead */
static int32 PCFXBufferedLeft;		/* sectors of the current read served from the buffer */
static bool PCFXEccStalled;

/* ---- EXPERIMENTAL (on by default): timing fitted to the FE_game KRAM lab, page 6 (2026-11-29: five photos and a video of a console reading 64 KB from
 * LBA 0 five ways, again and again; pcfxemu docs/FE_LAB_HW_FIT.md):
 *  * a warm drive: KING DMA into KRAM 20..24 fields most of the time, 29, 36, 37 now and then: the spread comes in steps of
 *    ~4 fields, one revolution at 2x on the inner tracks.  The sector under the head is a function of time here, so a read
 *    waits 0..1 revolution for its first sector after the seek (the DIAG5 seek table averaged half a revolution in: it is
 *    taken back out);
 *  * READ answers sooner than TEST UNIT READY: PCFX_READ_LATENCY_FIELDS (warm DMA 20 = latency + short seek + rotation +
 *    12.8 fields of 32 sectors; two 16-sector commands 31..33);
 *  * the first read after the motor idled: 103 fields against ~40 warm, then 89 against 43 and 45 against 22 for the next
 *    two: the motor locks PCFX_SPINUP_LOCK_FIELDS after starting and reads PCFX_SPINUP_SLOW times slower at first, back to
 *    full speed PCFX_SPINUP_RAMP_FIELDS after it started (DIAG5's first 8-sector read, 93 fields, fits too);
 *  * CPU PIO (libpcfx's REQ/ACK loop) 36..44 fields against 33 in the old model: the drive raises REQ for the next byte
 *    PCFX_REQ_DELAY_NS after ACK falls;
 *  * libpcfx's DMA bounce (two 16-sector READs back to back, a KRAM copy between) 31..33 fields: the second READ finds
 *    its sectors read ahead.  After a read the drive goes on reading up to PCFX_READAHEAD sectors at disc speed; a READ
 *    that starts inside them needs no seek, gets them at PCFX_BUFFER_SECTOR_DIV times the disc's speed and goes on from
 *    there.
 * Burned-disc retries (the console's occasional 70..156 fields) are not modelled. */
#define PCFX_READ_LATENCY_FIELDS 4.0f
#define PCFX_SPINUP_LOCK_FIELDS  26.0f
#define PCFX_SPINUP_SLOW         7.0f
#define PCFX_SPINUP_SLOW_FIELDS  370.0f
#define PCFX_REQ_DELAY_NS        2500
/* READ SUB Q (0xDD) hands its 10 bytes over far more slowly than read data: FE_game hwtest2 page 2, M1 (console 2026-12-07 18-56-39.mkv) reads
 * the answer with interrupts off from a window that ends 4 lines before the floor's first line interrupt, and that interrupt came up to 70
 * lines late (the 90-field black band); the same answer read a byte at a time with interrupts on between (M2) was clean.  ~8.8 ms for 10 bytes
 * (window start + ~139 lines): the drive raises REQ for each byte PCFX_SUBQ_BYTE_NS after ACK falls (PCFXEMU_SUBQ_BYTE_US overrides, in us). */
#define PCFX_SUBQ_BYTE_NS        880000
/* Real PC-FX hardware (50 MHz DSLogic boot capture & uPD78C10 Rev A/B firmware in
 * DOCUMENTATION/PCFX_SCSI_Research/, plus hwtest4 Page 8 (c) and FE_game hwtest2 M7):
 * After the last DATA IN byte's ACK falls, the bus stays in DATA IN (C/D=0, I/O=1, MSG=0,
 * REQ=0) until the MCU's main loop polls DMA completion ($495A -> $5F02), clears/copies
 * sense data, and writes ($900B) = $5E to enter STATUS (1100/1799/2491 us in DSLogic
 * READ(10) captures).  Then $486E loads ($A08B) and triggers ($A089), asserting REQ=1
 * ~70 us later (69.8..70.0 us across all DSLogic captures; matches FE_game hwtest2 M7's
 * ~63..70 us interrupts-off wait in eris_scsi_finish_dma after leaving DATA IN).
 * Total last-DATA-IN-ACK -> STATUS-REQ is 1110..3185 us (hwtest4 Page 8 (c), avg 2122 us;
 * DSLogic READ(10)s: 1170, 1869, 2561 us).  PCFXEMU_STATUS_REQ_US=lo,hi overrides (0,0: immediate). */
#define PCFX_STATUS_REQ_MIN_NS        1110000
#define PCFX_STATUS_REQ_MAX_NS        3185000
#define PCFX_STATUS_PHASE_TO_REQ_NS     70000
/* Measured on real PC-FX with hardware timer tnow() (FE_game hwtest4 Page 8 (c), 2026-12-12;
 * DSLogic boot capture: 140..157 us): BSY remains asserted 149..166 us (avg 151 us) after
 * MESSAGE IN ACK falls before BUS FREE.  Selecting during this window without waiting for
 * BUS FREE fails (the B08 pitfall). */
#define PCFX_BSY_FREE_MIN_NS     149000
#define PCFX_BSY_FREE_MAX_NS     166000
static uint32 PCFXStatusReqSeed = 0x2545F491u;
static int32 PCFXStatusReqClocks(void)
{
	static int64 lo = -1, hi = -1;
	if(lo < 0)
	{
		const char *e = getenv("PCFXEMU_STATUS_REQ_US");
		int a = PCFX_STATUS_REQ_MIN_NS / 1000, b = PCFX_STATUS_REQ_MAX_NS / 1000;
		if(e && e[0] && sscanf(e, "%d,%d", &a, &b) < 2) b = a;
		lo = (int64)(a < 0 ? 0 : a) * 1000; hi = (int64)(b < a ? a : b) * 1000;
	}
	PCFXStatusReqSeed = PCFXStatusReqSeed * 1664525u + 1013904223u;
	return (int32)((int64)System_Clock * (lo + (int64)((PCFXStatusReqSeed >> 8) % (uint32)(hi - lo + 1))) / 1000000000);
}
static int32 PCFXStatusPhaseToReqClocks(int32 total_clocks)
{
	const int32 setup = (int32)((int64)System_Clock * PCFX_STATUS_PHASE_TO_REQ_NS / 1000000000);
	return total_clocks < setup ? total_clocks : setup;
}
static int32 PCFXBsyFreeClocks(void)
{
	static int64 lo = -1, hi = -1;
	if(lo < 0)
	{
		const char *e = getenv("PCFXEMU_BSY_FREE_US");
		int a = PCFX_BSY_FREE_MIN_NS / 1000, b = PCFX_BSY_FREE_MAX_NS / 1000;
		if(e && e[0] && sscanf(e, "%d,%d", &a, &b) < 2) b = a;
		lo = (int64)(a < 0 ? 0 : a) * 1000; hi = (int64)(b < a ? a : b) * 1000;
	}
	if(hi <= 0) return 0;
	PCFXStatusReqSeed = PCFXStatusReqSeed * 1664525u + 1013904223u;
	return (int32)((int64)System_Clock * (lo + (int64)((PCFXStatusReqSeed >> 8) % (uint32)(hi - lo + 1))) / 1000000000);
}
static int32 PCFXReqDelayClocks(uint8 op)
{
	static int64 subq_ns = -1;
	if(subq_ns < 0) { const char *e = getenv("PCFXEMU_SUBQ_BYTE_US"); subq_ns = (e && e[0]) ? (int64)atoi(e) * 1000 : PCFX_SUBQ_BYTE_NS; }
	/* PCFX_REQ_DELAY_NS comes from CD-R runs of the FE_game lab (CPU PIO 36..44 fields, spread like a burned disc starving the
	 * drive, not like a fixed handshake).  On a pressed disc it made Queen of Queens' boot reads (CPU PIO, 531 sectors) bus-bound
	 * at 8.7 ms a sector, 1.8 s long; Mednafen's immediate REQ matched PDG's retail console capture.  READ SUB Q keeps its own
	 * measured byte time. */
	if(op != 0xDD && PCFX_GetCDMedia() == PCFX_CD_MEDIA_PRESSED)
		return 0;
	return (int32)((int64)System_Clock * (op == 0xDD ? subq_ns : PCFX_REQ_DELAY_NS) / 1000000000);
}
#define PCFX_READAHEAD           32
/* Pressed (retail) discs, PCFX_GetCDMedia(): PDG's console figures and retail fit (pcfx-pdg-mednafen docs, 2026-11):
 *  * read-ahead 120 sectors (diagnostic disc D5: a read 10 sectors on after 5..30 s idle answers in 6..8 ms);
 *  * no READ latency on top of the seek table: the table's same-spot row is 0, and a per-READ latency fitted to the
 *    Queen of Queens load gaps comes out negative (-0.12 s);
 *  * after the motor stopped, the 26-field lock only: the 7x slow sectors for 370 fields are a burned-disc effect (on
 *    PDG's D2 the first read after several idle minutes took 26 fields).
 * TEST UNIT READY and the other commands keep their firmware latency (media-independent). */
#define PCFX_READAHEAD_PRESSED   120
static inline bool PCFX_CDR(void) { return PCFX_GetCDMedia() == PCFX_CD_MEDIA_CDR; }
static inline int64 PCFX_ReadAheadSectors(void) { return PCFX_CDR() ? PCFX_READAHEAD : PCFX_READAHEAD_PRESSED; }
#define PCFX_BUFFER_SECTOR_DIV   4
/* Pressed-disc firmware command latency: FE_game hwtest4 Page 8 (c) (console 2026-12-12, pressed Blue Breaker):
 * TUR 13 ms, 1E 11 ms, 1A 11 ms, 25 13 ms, D9 9..11 ms, DA 9 ms (~11 ms = 0.66 fields).
 * CD-R keeps PCFX_CMD_LATENCY_FIELDS (7.0 fields from the DIAG5 CD-R lab). */
#define PCFX_CMD_LATENCY_PRESSED_FIELDS 0.66f
static float PCFXLatencyFields(void)
{
	const char *e = getenv("PCFXEMU_CD_LATENCY");
	if(e && e[0])
		return (float)atof(e);
	return PCFX_CDR() ? PCFX_CMD_LATENCY_FIELDS : PCFX_CMD_LATENCY_PRESSED_FIELDS;
}
static bool PCFXEnvFlag(const char *name)
{
	const char *e = getenv(name);
	return e && e[0] && e[0] != '0';
}
/* RESET condition (NEC CDR-75/77 SCSI specification 3-3.8; SCSICMD.TXT sense key 6H "RESETコンディション"):
 * a device creates it by holding RST true for more than 25 us (RESET HOLD TIME), and only then does the drive
 * execute its HARD RESET (abort commands, default MODE SELECT values, UNIT ATTENTION 29h).  The BIOS's
 * reset_scsi() holds RST 500 us and libpcfx's eris_scsi_reset() ~0.5 ms; liberis' eris_king_init() writes
 * REG 01h = 80h then 00h back to back (< 1 us), which real hardware ignores -- the tank3d demo loads its RAINBOW
 * strip from CD right after it and runs on the console, while a drive that reset would answer that READ with
 * UNIT ATTENTION and liberis' eris_cd_read_kram() never returns.  PCFXEMU_CD_RST_HOLD_US overrides (0: any edge). */
#define PCFX_RST_HOLD_US 25.0f
static int32 PCFX_MSToClocks(float ms);
static int32 PCFXRstHoldClocks(void)
{
	const char *e = getenv("PCFXEMU_CD_RST_HOLD_US");
	const float us = (e && e[0]) ? (float)atof(e) : PCFX_RST_HOLD_US;
	return PCFX_MSToClocks(us / 1000.0f);
}
/* How long the drive may sit without a READ before its motor stops.
 * Console bounds:
 *  - Pressed disc (FE_game hwtest4 Page 8 (c), 2026-12-12, Blue Breaker +160K seek bypassing read-ahead):
 *    still spinning after 6, 10, 15, 20, and 30 s idle (1252..1548 ms, no spin-up penalty); PDG's D2 saw
 *    spin-down after several idle minutes.
 *  - Burned CD-R (FE_game KRAM lab, tests/fe_lab_test.py): idles 20..38 s before cold page-6 run.
 * PCFXEMU_CD_SPINDOWN_MS overrides. */
#define PCFX_SPINDOWN_MS_CDR     15000.0f
#define PCFX_SPINDOWN_MS_PRESSED 60000.0f
static int32 PCFX_MSToClocks(float ms);
static int64 PCFXSpinDownClocks(void)
{
	const char *e = getenv("PCFXEMU_CD_SPINDOWN_MS");
	if(e && e[0])
		return PCFX_MSToClocks((float)atof(e));
	return PCFX_MSToClocks(PCFX_CDR() ? PCFX_SPINDOWN_MS_CDR : PCFX_SPINDOWN_MS_PRESSED);
}

static int64 pce_lastsapsp_timestamp;

scsicd_t cd;
scsicd_bus_t cd_bus;
static cdda_t cdda;


typedef struct SCSI_FIFO {
 uint8 *data;
 uint32 size;
 uint32 read_pos;
 uint32 write_pos;
 uint32 in_count;
} SCSI_FIFO;

static SCSI_FIFO *SCSI_FIFO_Create(uint32 size)
{
 SCSI_FIFO *f = (SCSI_FIFO*)calloc(1, sizeof(SCSI_FIFO));
 if(!f) return NULL;
 f->data = (uint8*)calloc(size, 1);
 if(!f->data) { free(f); return NULL; }
 f->size = size;
 return f;
}

static void SCSI_FIFO_Destroy(SCSI_FIFO *f)
{
 if(!f) return;
 free(f->data);
 free(f);
}

static void SCSI_FIFO_Flush(SCSI_FIFO *f)
{
 f->read_pos = f->write_pos = f->in_count = 0;
}

static uint32 SCSI_FIFO_CanWrite(const SCSI_FIFO *f)
{
 return f->size - f->in_count;
}

static void SCSI_FIFO_Write(SCSI_FIFO *f, const uint8 *src, uint32 len)
{
 while(len-- && f->in_count < f->size)
 {
  f->data[f->write_pos] = *src++;
  f->write_pos = (f->write_pos + 1) & (f->size - 1);
  f->in_count++;
 }
}

static uint8 SCSI_FIFO_ReadByte(SCSI_FIFO *f)
{
 uint8 ret = 0;
 if(f->in_count)
 {
  ret = f->data[f->read_pos];
  f->read_pos = (f->read_pos + 1) & (f->size - 1);
  f->in_count--;
 }
 return ret;
}

static SCSI_FIFO *din = NULL;

static uint32 read_sec_start;
static uint32 read_sec;
static uint32 read_sec_end;

static uint32 pcfx_head_pos;
static int32 PCFXSeekTimer;
static int32 PCFXAudioDelay;
static uint32 PCFXSeekTarget;
static uint8 PCFXDelayedStatus;
static uint8 PCFXDelayedMessage;
static bool PCFXHasDelayedStatus;
static bool PCFXHasPendingHeadPos;

static int32 CDReadTimer;
static uint32 SectorAddr;
static uint32 SectorCount;

enum
{
 PHASE_BUS_FREE = 0,
 PHASE_COMMAND,
 PHASE_DATA_IN,
 PHASE_DATA_OUT,
 PHASE_STATUS,
 PHASE_MESSAGE_IN,
 PHASE_MESSAGE_OUT
};
static unsigned int CurrentPhase;
static void ChangePhase(const unsigned int new_phase);


static void FixOPV(void)
{
	for(uint_fast8_t port = 0; port < 2; port++)
	{
		cdda.OutPortVolumeCache[port] = cdda.CDDAVolume[port];

		if(cdda.OutPortChSelect[port] & 0x01)
			cdda.OutPortChSelectCache[port] = 0;
		else if(cdda.OutPortChSelect[port] & 0x02)
			cdda.OutPortChSelectCache[port] = 1;
		else
		{
			cdda.OutPortChSelectCache[port] = 0;
			cdda.OutPortVolumeCache[port] = 0;
		}
	}
}

static int32 PCFX_MSToClocks(float ms);
static void PCFX_DeferCC(float ms, int key, int asc, int ascq);
static bool PCFXEccWindowMode2(const uint8 *raw);

static void VirtualReset(void)
{
	InitModePages();
	PCFXModeDefaults((Cur_CDIF && !TrayOpen) ? toc.disc_type : 0);
	PCFXCDTRACE("drive reset: disc id %02x -> XA=%u SH=%u EC=%u EJ=%u retry=%u (%u-byte blocks)",
	            (Cur_CDIF && !TrayOpen) ? toc.disc_type : 0, PCFXMode.xa, PCFXMode.sh, PCFXMode.ec,
	            PCFXMode.ej, PCFXMode.retry, PCFXSectorBytes);

	SCSI_FIFO_Flush(din);

	cdda.CDDADivAcc = (int64)System_Clock * 65536 / 44100;
	CDReadTimer = 0;
	PCFXCmdTimer = 0;
	PCFXCmdFlags = 0;
	PCFXDeferCCTimer = 0;
	PCFXEccStalled = false;
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		PCFXUnitAttention = !PCFXEnvFlag("PCFXEMU_CD_NO_RESET_MODEL");
		PCFXInitTimer = PCFXEnvFlag("PCFXEMU_CD_NO_RESET_MODEL") ? 0 : PCFX_MSToClocks(1000.0f);
		PCFXIdleClocks = (int64)1 << 40;	/* motor state unknown after a reset: first read pays the spin-up */
		PCFXSpinStart = 0;
		PCFXReqWait = -1;
		PCFXStatusPhaseTimer = -1;
		PCFXStatusReqPending = 0;
		PCFXBsyHoldTimer = -1;
		PCFXRAValid = false;
		PCFXBufferedLeft = 0;
	}
	PCFXSeekTimer = 0;
	PCFXAudioDelay = 0;
	PCFXSeekTarget = 0;
	PCFXDelayedStatus = 0;
	PCFXDelayedMessage = 0;
	PCFXHasDelayedStatus = false;
	PCFXHasPendingHeadPos = false;
	pcfx_head_pos = 0;

	pce_lastsapsp_timestamp = monotonic_timestamp;

	SectorAddr = SectorCount = 0;
	read_sec_start = read_sec = 0;
	read_sec_end = ~0;

	cdda.PlayMode = PLAYMODE_SILENT;
	cdda.CDDAReadPos = 0;
	cdda.CDDAStatus = CDDASTATUS_STOPPED;
	cdda.last_sample[0] = cdda.last_sample[1] = 0;
	cdda.CDDADiv = 0;

	cdda.ScanMode = 0;
	cdda.scan_sec_end = 0;

	memset(cdda.sr, 0, sizeof(cdda.sr));
	memset(cdda.DeemphState, 0, sizeof(cdda.DeemphState));

	memset(cd.data_out, 0, sizeof(cd.data_out));
	cd.data_out_pos = 0;
	cd.data_out_size = 0;

	FixOPV();

	ChangePhase(PHASE_BUS_FREE);
}

void SCSICD_Power(scsicd_timestamp_t system_timestamp)
{
	memset(&cd, 0, sizeof(scsicd_t));
	memset(&cd_bus, 0, sizeof(scsicd_bus_t));

	monotonic_timestamp = system_timestamp;

	cd.DiscChanged = false;

	if(Cur_CDIF && !TrayOpen)
		CDIF_ReadTOC_C(Cur_CDIF, &toc);

	CurrentPhase = PHASE_BUS_FREE;
	PCFXRstHeld = 0;
	PCFXRstDone = false;

	VirtualReset();
}


void SCSICD_SetDB(uint8 data)
{
	cd_bus.DB = data;
}

void SCSICD_SetACK(bool set)
{
	SetkingACK(set);
}

void SCSICD_SetSEL(bool set)
{
	SetkingSEL(set);
}

void SCSICD_SetRST(bool set)
{
	SetkingRST(set);
}

void SCSICD_SetATN(bool set)
{
	SetkingATN(set);
}

static void GenSubQFromSubPW(void)
{
	uint8 SubQBuf[0xC];
	memset(SubQBuf, 0, 0xC);

	for(uint_fast8_t i = 0; i < 96; i++)
	SubQBuf[i >> 3] |= ((cd.SubPWBuf[i] & 0x40) >> 6) << (7 - (i & 7));

	if(!subq_check_checksum_C(SubQBuf))
	{
	}
	else
	{
		memcpy(cd.SubQBuf_Last, SubQBuf, 0xC);

		uint8 adr = SubQBuf[0] & 0xF;

		if(adr <= 0x3)
			memcpy(cd.SubQBuf[adr], SubQBuf, 0xC);
	}
}


#define STATUS_GOOD		0
#define STATUS_CHECK_CONDITION	1
#define STATUS_CONDITION_MET	2
#define STATUS_BUSY		4
#define STATUS_INTERMEDIATE	8

#define SENSEKEY_NO_SENSE		0x0
#define SENSEKEY_NOT_READY		0x2
#define SENSEKEY_MEDIUM_ERROR		0x3
#define SENSEKEY_HARDWARE_ERROR		0x4
#define SENSEKEY_ILLEGAL_REQUEST	0x5
#define SENSEKEY_UNIT_ATTENTION		0x6
#define SENSEKEY_ABORTED_COMMAND	0xB

#define ASC_MEDIUM_NOT_PRESENT		0x3A


// NEC sub-errors(ASC), no ASCQ.
#define NSE_DRIVE_NOT_READY		0x04		// Used with SENSEKEY_NOT_READY - drive initialising after power-on / bus reset
#define NSE_NO_DISC			0x0B		// Used with SENSEKEY_NOT_READY	- This condition occurs when tray is closed with no disc present.
#define NSE_TRAY_OPEN			0x0D		// Used with SENSEKEY_NOT_READY 
#define NSE_SEEK_ERROR			0x15
#define NSE_HEADER_READ_ERROR		0x16		// Used with SENSEKEY_MEDIUM_ERROR
#define NSE_NOT_AUDIO_TRACK		0x1C		// Used with SENSEKEY_MEDIUM_ERROR
#define NSE_NOT_DATA_TRACK		0x1D		// Used with SENSEKEY_MEDIUM_ERROR
#define NSE_INVALID_COMMAND		0x20
#define NSE_INVALID_ADDRESS		0x21
#define NSE_INVALID_PARAMETER		0x22
#define NSE_UNIT_ATTENTION_RESET	0x29		// UNIT ATTENTION: power-on / bus reset
#define NSE_INVALID_PARAMETER_LIST	0x2A		// MODE SELECT list refused (measured on real hardware, DIAG4 T2: K5 A2A)
#define NSE_END_OF_VOLUME		0x25
#define NSE_INVALID_REQUEST_IN_CDB	0x27
#define NSE_DISC_CHANGED		0x28		// Used with SENSEKEY_UNIT_ATTENTION
#define NSE_AUDIO_NOT_PLAYING		0x2C

// ASC, ASCQ pair
#define AP_UNRECOVERED_READ_ERROR	0x11, 0x00
#define AP_LEC_UNCORRECTABLE_ERROR	0x11, 0x05
#define AP_CIRC_UNRECOVERED_ERROR	0x11, 0x06

#define AP_UNKNOWN_MEDIUM_FORMAT	0x30, 0x01
#define AP_INCOMPAT_MEDIUM_FORMAT	0x30, 0x02

static void ChangePhase(const unsigned int new_phase)
{
	switch(new_phase)
	{
	  case PHASE_BUS_FREE:
			PCFXReqWait = -1;
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			PCFXBsyHoldTimer = -1;
			SetBSY(false);
			SetMSG(false);
			SetCD(false);
			SetIO(false);
			SetREQ(false);

				CDIRQCallback(0x8000 | SCSICD_IRQ_DATA_TRANSFER_DONE);
			break;

	  case PHASE_DATA_IN:		// Us to them
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			SetBSY(true);
				SetMSG(false);
				SetCD(false);
				SetIO(true);
				//SetREQ(true);
			SetREQ(false);
			break;

	  case PHASE_STATUS:		// Us to them
			SetBSY(true);
			SetMSG(false);
			SetCD(true);
			SetIO(true);
			/* Do not pulse REQ high before a deferred status REQ (PCFXReqWait > 0):
			 * SetREQ(true) fires SCSICD_IRQ_MAGICAL_REQ -> KING Phase Mismatch IRQ
			 * immediately, waking ISR handlers while REQ is still low. */
			if(PCFXReqWait <= 0)
			 SetREQ(true);
			else
			 SetREQ(false);
			break;

	  case PHASE_MESSAGE_IN:	// Us to them
			SetBSY(true);
			SetMSG(true);
			SetCD(true);
			SetIO(true);
			SetREQ(true);
			break;


	  case PHASE_DATA_OUT:		// Them to us
			SetBSY(true);
				SetMSG(false);
				SetCD(false);
				SetIO(false);
				SetREQ(true);
			break;

	  case PHASE_COMMAND:		// Them to us
			SetBSY(true);
				SetMSG(false);
				SetCD(true);
				SetIO(false);
				SetREQ(true);
			break;

	  case PHASE_MESSAGE_OUT:	// Them to us
			PCFXReqWait = -1;
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			SetBSY(true);
			SetMSG(true);
			SetCD(true);
			SetIO(false);
			SetREQ(true);
			break;
	}
	CurrentPhase = new_phase;
}

static void SendStatusAndMessage(uint8 status, uint8 message);

static bool PCFX_ShouldEmulateSeek(void)
{
	return WhichSystem == SCSICD_PCFX &&
	       CD_DATA_TRANSFER_RATE == (153600U * 2U) &&
	       Cur_CDIF &&
	       !CDIF_IsPhysical_C(Cur_CDIF);
}

static int32 PCFX_MSToClocks(float ms)
{
	if(ms <= 0.0f)
		return 0;

	const double clocks = ((double)System_Clock * (double)ms) / 1000.0;
	if(clocks >= 2147483647.0)
		return 2147483647;
	return (int32)(clocks + 0.5);
}

static int32 PCFX_SectorClocks(void)
{
	return (int32)(((uint64)2048 * System_Clock + (CD_DATA_TRANSFER_RATE / 2)) / CD_DATA_TRANSFER_RATE);
}

/* a sector's time at the motor's current speed (slower for a while after it started) */
static int32 PCFX_SpinSectorClocks(void)
{
	const int64 slow = PCFX_MSToClocks(PCFX_SPINUP_SLOW_FIELDS * PCFX_FIELD_MS);
	return PCFX_CDR() && monotonic_timestamp - PCFXSpinStart < slow ? (int32)(PCFX_SectorClocks() * PCFX_SPINUP_SLOW) : PCFX_SectorClocks();
}

/* TODO : To RESEARCH — the measured READ latency is separate from these
 * command-status and CD-DA start delays, which still need hardware validation. */
static void PCFX_ClearSeekDelay(void)
{
	PCFXSeekTimer = 0;
	PCFXAudioDelay = 0;
	PCFXHasDelayedStatus = false;
	PCFXHasPendingHeadPos = false;
}

static void PCFX_DelayStatusAndMessage(uint8 status, uint8 message, int32 delay_clocks, uint32 target_lba)
{
	PCFXDelayedStatus = status;
	PCFXDelayedMessage = message;
	PCFXSeekTimer = delay_clocks;
	PCFXSeekTarget = target_lba;
	PCFXHasDelayedStatus = true;
	PCFXHasPendingHeadPos = true;

	if(PCFXSeekTimer <= 0)
	{
		pcfx_head_pos = PCFXSeekTarget;
		PCFXHasPendingHeadPos = false;
	}
}

static bool PCFX_ShouldDelayCommandSeek(void)
{
	return PCFX_ShouldEmulateSeek() && MDFN_GetPCFXSeekAudioDelay();
}

static void PCFX_SetAudioSeekDelay(uint32 lba, uint8 status, uint8 message)
{
	if(PCFX_ShouldDelayCommandSeek())
	{
		const int32 seek_clocks = PCFX_MSToClocks(PCFX_CDSeekMS((int)pcfx_head_pos, (int)lba));
		PCFXAudioDelay = PCFX_MSToClocks(120.0f);

		if(seek_clocks > 0)
			PCFX_DelayStatusAndMessage(status, message, seek_clocks, lba);
		else
		{
			pcfx_head_pos = lba;
			SendStatusAndMessage(status, message);
		}
	}
	else
	{
		if(PCFX_ShouldEmulateSeek())
			pcfx_head_pos = lba;
		PCFX_ClearSeekDelay();
		SendStatusAndMessage(status, message);
	}
}

static void PCFX_SetSeekStatusDelay(uint32 lba, uint8 status, uint8 message)
{
	if(PCFX_ShouldDelayCommandSeek())
	{
		const int32 seek_clocks = PCFX_MSToClocks(PCFX_CDSeekMS((int)pcfx_head_pos, (int)lba));
		PCFXAudioDelay = 0;
		if(seek_clocks > 0)
			PCFX_DelayStatusAndMessage(status, message, seek_clocks, lba);
		else
		{
			pcfx_head_pos = lba;
			SendStatusAndMessage(status, message);
		}
	}
	else
	{
		if(PCFX_ShouldEmulateSeek())
			pcfx_head_pos = lba;
		PCFX_ClearSeekDelay();
		SendStatusAndMessage(status, message);
	}
}

static void SendStatusAndMessage(uint8 status, uint8 message)
{
	PCFXHasDelayedStatus = false;
	if(PCFXCDTrace && status) fprintf(stderr, "[CD] f%lld status %02x\n", (long long)(monotonic_timestamp / 358995), status);
	// This should never ever happen, but that doesn't mean it won't. ;)
	if(din->in_count == 0)  SCSI_FIFO_Flush(din);

	cd.message_pending = message;

	cd.status_sent = false;
	cd.message_sent = false;

	cd_bus.DB = status << 1;

	ChangePhase(PHASE_STATUS);
}

static void DoSimpleDataIn(const uint8 *data_in, uint32 len)
{
	SCSI_FIFO_Write(din, data_in, len);

	cd.data_transfer_done = true;

	ChangePhase(PHASE_DATA_IN);
}

void SCSICD_SetDisc(bool new_tray_open, CDIF *cdif, bool no_emu_side_effects)
{
	Cur_CDIF = cdif;
	PCFX_ClearSeekDelay();
	pcfx_head_pos = 0;

	// Closing the tray.
	if(TrayOpen && !new_tray_open)
	{
		TrayOpen = false;
		if(cdif)
		{
			CDIF_ReadTOC_C(cdif, &toc);
			/* A new disc restores the MODE SELECT defaults, which depend on
			 * the DISC ID in the TOC (A0 PSEC). */
			PCFXModeDefaults(toc.disc_type);
			PCFXCDTRACE("disc loaded: disc id %02x -> default XA=%u SH=%u EJ=%u", toc.disc_type,
			            PCFXMode.xa, PCFXMode.sh, PCFXMode.ej);

			if(!no_emu_side_effects)
			{
				memset(cd.SubQBuf, 0, sizeof(cd.SubQBuf));
				memset(cd.SubQBuf_Last, 0, sizeof(cd.SubQBuf_Last));
				cd.DiscChanged = true;
			}
		}
	}
	else if(!TrayOpen && new_tray_open)	// Opening the tray
	{
		TrayOpen = true;
	}
}


#define SCSI_GET_4TH_ARG(_1,_2,_3,NAME,...) NAME
#define SCSI_GET_5TH_ARG(_1,_2,_3,_4,NAME,...) NAME
#define CommandCCError1(k) CommandCCError_Impl((k), 0, 0)
#define CommandCCError2(k,a) CommandCCError_Impl((k), (a), 0)
#define CommandCCError3(k,a,q) CommandCCError_Impl((k), (a), (q))
#define CommandCCError(...) SCSI_GET_4TH_ARG(__VA_ARGS__, CommandCCError3, CommandCCError2, CommandCCError1)(__VA_ARGS__)
#define DoPABase2(lba,len) DoPABase_Impl((lba), (len), CDDASTATUS_PLAYING, PLAYMODE_NORMAL)
#define DoPABase3(lba,len,status) DoPABase_Impl((lba), (len), (status), PLAYMODE_NORMAL)
#define DoPABase4(lba,len,status,mode) DoPABase_Impl((lba), (len), (status), (mode))
#define DoPABase(...) SCSI_GET_5TH_ARG(__VA_ARGS__, DoPABase4, DoPABase3, DoPABase2)(__VA_ARGS__)

static void CommandCCError_Impl(int key, int asc, int ascq)
{
	PCFX_ClearSeekDelay();
	PCFXReqWait = -1;
	PCFXStatusPhaseTimer = -1;
	PCFXStatusReqPending = 0;
	cd.key_pending = key;
	cd.asc_pending = asc;
	cd.ascq_pending = ascq;
	cd.fru_pending = 0x00;
	SendStatusAndMessage(STATUS_CHECK_CONDITION, 0x00);
}

/* KING CPU-PIO read-failure model hooks (king.c).  KING_PIOTransferShouldFail()
 * is true when the sector about to be queued next in an already-under-way
 * DATA_IN read is part of a CPU-PIO transfer (per the CPU having read the SCSI
 * data register itself -- see king.c's KING_Read16 case 0x00) under a hot timer
 * IRQ.  Checked at a SECTOR BOUNDARY (FIFO drained, REQ deasserted, driver
 * between sectors) -- never for a command's first sector, which always
 * delivers so the transfer method can be observed. KING_PIOReadResetLatch()
 * clears the per-attempt latch when a new READ command is programmed, so a
 * retry is judged on its own transfer method, not the previous attempt's.
 *
 * The failure itself is a BUS POISONING, not an error status (measured:
 * probe 027 + the DoomPCFX_VID_20260719 frame timeline -- failed reads die
 * in milliseconds and retries/REQUEST SENSE/SEEK never recover, only a full
 * SCSI bus reset does).  At the boundary we call KING_PIOWedgeBus() and
 * silently DISCONNECT (BUS FREE); while KING_PIOBusWedgedNow(), the command
 * dispatch below accepts each new CDB and then drops it the same way.  RST
 * clears the wedge (king.c).  See docs/king-pio-read-erratum.md. */
extern bool KING_PIOTransferShouldFail(void);
extern bool KING_PIOBusWedgedNow(void);
extern void KING_PIOWedgeBus(void);
extern void KING_PIOReadResetLatch(void);

/* Silent disconnect: drop an in-progress or just-received command on the
 * floor and return the bus to BUS FREE, the way the poisoned bus does on
 * real hardware.  Same cleanup as the MESSAGE OUT/ABORT path below -- the
 * one other place this emulator already drops a command mid-flight. */
static void PIOWedgeDropToBusFree(void)
{
	SCSI_FIFO_Flush(din);
	cd.data_transfer_done = false;
	cd.data_out_pos = cd.data_out_size = 0;
	SectorCount = 0;
	CDReadTimer = 0;
	PCFX_ClearSeekDelay();
	ChangePhase(PHASE_BUS_FREE);
}

static bool ValidateRawDataSector(uint8 *data)
{
	if(!CDIF_ValidateRawSector_C(Cur_CDIF, data))
	{
		SCSI_FIFO_Flush(din);
		cd.data_transfer_done = false;

		CommandCCError(SENSEKEY_MEDIUM_ERROR, AP_LEC_UNCORRECTABLE_ERROR);
		return(false);
	}
	return(true);
}

/* Error judgement for one raw sector, following the sector header exactly
 * as NEC describes it: "Makes error judgement with the information of the
 * disk header. In Mode 1 an error check is made by [EDC/]ECC. No error check
 * is made in Mode 2" -- and in the XA modes a Form 1 sector is EDC-checked
 * while a Form 2 sector is not.  The drive reads by header address, so a
 * sector whose sync pattern or MSF does not match the LBA cannot be read at
 * all.  Returns true when the sector is deliverable. */
static bool PCFXEccWindowMode2(const uint8 *raw)
{
	static const uint8 sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	unsigned off, len;

	if(memcmp(raw, sync, 12) || raw[15] != 2)
		return false;
	if(!PCFXModeView(&PCFXMode, &off, &len) || (len != 2048 && len != 2056))
		return false;
	/* A genuine XA Form 1 sector (valid EDC) is correctable and reads fine; Form 2 (no ECC) and formless
	 * Mode 2 are what the drive cannot deliver through an error-correcting window (measured). */
	return (raw[18] & 0x20) || !edc_check(raw, true);
}

static bool PCFXJudgeSector(const uint8 *raw, uint32 lba)
{
	static const uint8 sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	uint8 m, s2, f;

	if(memcmp(raw, sync, 12))
	{
		PCFXCDTRACE("LBA %u: no sync pattern (audio, pregap silence or unwritten sector)", lba);
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return false;
	}

	LBA_to_AMSF(lba, &m, &s2, &f);
	if(raw[12] != U8_to_BCD(m) || raw[13] != U8_to_BCD(s2) || raw[14] != U8_to_BCD(f))
	{
		PCFXCDTRACE("LBA %u: header %02x:%02x:%02x does not match address %02x:%02x:%02x", lba,
		            raw[12], raw[13], raw[14], U8_to_BCD(m), U8_to_BCD(s2), U8_to_BCD(f));
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return false;
	}

	if(raw[15] == 1)
	{
		if(!edc_check(raw, false))
		{
			PCFXCDTRACE("LBA %u: Mode 1 EDC failure (uncorrectable)", lba);
			CommandCCError(SENSEKEY_MEDIUM_ERROR, AP_LEC_UNCORRECTABLE_ERROR);
			return false;
		}
	}
	else if(raw[15] == 2)
	{
		/* Measured: Mode 2 / Form 1-looking / Form 2 sectors read fine in every window that carries
		 * more than 2048/2056 bytes; the error-correcting 2048/2056 windows are handled (as a
		 * timeout + DATA FIELD UNCORRECT) before this function is reached. */
	}
	else
	{
		PCFXCDTRACE("LBA %u: unknown data mode %02x", lba, raw[15]);
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return false;
	}
	return true;
}

static void DoMODESELECT6(const uint8 *cdb)
{
	const bool PF = (cdb[1] & 0x10) != 0;
	const unsigned len = cdb[4];

	PCFXCDTRACE("MODE SELECT(6) PF=%u list length=%u", PF, len);

	/* Parameter list length 0: no DATA OUT phase, "all parameters take their
	 * initial values" (NEC SCSICMD_E.txt, vendor-unique list defaults). */
	if(!len)
	{
		if(WhichSystem == SCSICD_PCFX)
			PCFXModeDefaults(toc.disc_type);
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	/* PF=0: the vendor-unique list is exactly 10 bytes (NEC: "Byte 4 must be
	 * set to 0Ah").  A real drive does not guess at other lengths. */
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && !PF && len != 10)
	{
		PCFXCDTRACE("  rejected: vendor-unique list must be 10 bytes, got %u", len);
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	cd.data_out_pos = 0;
	cd.data_out_size = len;
	ChangePhase(PHASE_DATA_OUT);
}

/*
 All Japan Female Pro Wrestle:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0a

 Kokuu Hyouryuu Nirgends:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0f
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0f

 Last Imperial Prince:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0f 
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0f 

 Megami Paradise II:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0a

 Miraculum:
	Datumama: 7, 00 00 00 00 29 01 00 
	Datumama: 10, 00 00 00 00 00 00 00 00 00 0f 
	Datumama: 7, 00 00 00 00 29 01 00 
	Datumama: 10, 00 00 00 00 00 00 00 00 00 00 
	Datumama: 7, 00 00 00 00 29 01 00 

 Pachio Kun FX:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 14

 Return to Zork:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 00

 Sotsugyou II:
	Datumama: 10, 00 00 00 00 01 00 00 00 00 01

 Tokimeki Card Paradise:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 14 
	Datumama: 10, 00 00 00 00 00 00 00 00 00 07 

 Tonari no Princess Rolfee:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 00

 Zoku Hakutoi Monogatari:
	Datumama: 10, 00 00 00 00 00 00 00 00 00 14
*/

      // Page 151: MODE SENSE(6)
	// PC = 0 current
	// PC = 1 Changeable
	// PC = 2 Default
	// PC = 3 Saved
      // Page 183: Mode parameter header.
      // Page 363: CD-ROM density codes.
      // Page 364: CD-ROM mode page codes.
      // Page 469: ASC and ASCQ table


typedef struct ModePageParam
{
 uint8 default_value;
 uint8 alterable_mask;	// Alterable mask reported when PC == 1
 uint8 real_mask;		// Real alterable mask.
} ModePageParam;

typedef struct ModePage
{
 const uint8 code;
 const uint8 param_length;
 const ModePageParam params[64];	// 64 should be more than enough
 uint8 current_value[64];
} ModePage;

/*
 Mode pages present:
	0x00:
	0x0E:
	0x28:
	0x29:
	0x2A:
	0x2B:
	0x3F(Yes, not really a mode page but a fetch method)
*/
// Remember to update the code in StateAction() if we change the number or layout of modepages here.
enum { NumModePages = 5 };
static ModePage ModePages[NumModePages] =
{
 // Unknown
 { 0x28,
   0x04,
   {
        { 0x00, 0x00, 0xFF },
        { 0x00, 0x00, 0xFF },
        { 0x00, 0x00, 0xFF },
        { 0x00, 0x00, 0xFF },
   }
 },

 // Unknown
 { 0x29,
   0x01,
   {
	{ 0x00, 0x00, 0xFF },
   }
 },

 // Unknown
 { 0x2a,
   0x02,
   {
        { 0x00, 0x00, 0xFF },
        { 0x11, 0x00, 0xFF },
   }
 },

 // CD-DA playback speed modifier
 { 0x2B,
   0x01,
   {
	{ 0x00, 0x00, 0xFF },
   }
 },

 // 0x0E goes last, for correct order of return data when page code == 0x3F
 // Real mask values are probably not right; some functionality not emulated yet.
 // CD-ROM audio control parameters
 { 0x0E,
   0x0E,
   {
        { 0x04, 0x04, 0x04 },   // Immed
        { 0x00, 0x00, 0x00 },   // Reserved
        { 0x00, 0x00, 0x00 }, // Reserved
        { 0x00, 0x01, 0x01 }, // Reserved?
        { 0x00, 0x00, 0x00 },   // MSB of LBA per second.
        { 0x00, 0x00, 0x00 }, // LSB of LBA per second.
        { 0x01, 0x01, 0x03 }, // Outport port 0 channel selection.
        { 0xFF, 0x00, 0x00 }, // Outport port 0 volume.
        { 0x02, 0x02, 0x03 }, // Outport port 1 channel selection.
        { 0xFF, 0x00, 0x00 }, // Outport port 1 volume.
        { 0x00, 0x00, 0x00 }, // Outport port 2 channel selection.
        { 0x00, 0x00, 0x00 }, // Outport port 2 volume.
        { 0x00, 0x00, 0x00 }, // Outport port 3 channel selection.
        { 0x00, 0x00, 0x00 }, // Outport port 3 volume.
   }
 },
};

static void UpdateMPCache(uint8 code)
{
 for(int pi = 0; pi < NumModePages; pi++)
 { 
  const ModePage *mp = &ModePages[pi];
  //const ModePageParam *params = &ModePages[pi].params[0];

  if(mp->code != code)
   continue;

  switch(mp->code)
  {
   case 0x0E:
	     {
              const uint8 *pd = &mp->current_value[0];

              for(int i = 0; i < 2; i++)
               cdda.OutPortChSelect[i] = pd[6 + i * 2];
              FixOPV();
	     }
	     break;

   case 0x28:
	     break;

   case 0x29:
	     break;

   case 0x2A:
	     break;

   case 0x2B:
	    {
             int8 speed = mp->current_value[0];
             float rate = 44100 + (float)44100 * speed / 100;
             //printf("Speed: %d %f\n", speed, rate);
             cdda.CDDADivAcc = (int32)((int64)System_Clock * 65536 / rate);
	    }
	    break;
  }

  break;
 }
}

static void InitModePages(void)
{
	for(int pi = 0; pi < NumModePages; pi++)
	{
		ModePage *mp = &ModePages[pi];
		const ModePageParam *params = &ModePages[pi].params[0];

		for(int parami = 0; parami < mp->param_length; parami++)
			mp->current_value[parami] = params[parami].default_value;

		UpdateMPCache(mp->code);
	}
}

static void FinishMODESELECT6(const uint8 *data, const uint32 data_len)
{
	uint8 mode_data_length, medium_type, device_specific, block_descriptor_length;
	uint32 offset = 0;
	PCFXReadMode pending_mode = PCFXMode;
	const bool PF = (cd.command_buffer[1] & 0x10) != 0;

	/* PF=0: NEC vendor-unique parameter list (10 bytes). */
	if(WhichSystem == SCSICD_PCFX && !PF && !PCFXLegacyCD)
	{
		if(data_len != 10 || data[3] != 0 || (data[4] & 0x38) || (data[9] & 0xF0))
		{
			PCFXCDTRACE("  rejected vendor-unique list: len=%u bdl=%02x b4=%02x b9=%02x",
			            data_len, data[3], data[4], data[9]);
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
			return;
		}
		PCFXMode.scsi2 = 0;
		PCFXMode.density = 0;
		PCFXMode.block_len = 0;
		PCFXMode.xa = (data[4] >> 7) & 1;
		PCFXMode.sh = (data[4] >> 6) & 1;
		PCFXMode.ec = (data[4] >> 2) & 1;
		PCFXMode.ej = data[4] & 3;
		PCFXMode.retry = data[9] & 0x0F;
		PCFXModeRefresh();
		PCFXCDTRACE("  vendor-unique list: XA=%u SH=%u EC=%u EJ=%u retry=%u -> %u-byte blocks",
		            PCFXMode.xa, PCFXMode.sh, PCFXMode.ec, PCFXMode.ej, PCFXMode.retry, PCFXSectorBytes);
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	if(data_len < 4)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
		return;
	}

	mode_data_length = data[offset++];
	medium_type = data[offset++];
	device_specific = data[offset++];
	block_descriptor_length = data[offset++];

	// For now, shut up gcc.
	(void)mode_data_length;
	(void)medium_type;
	(void)device_specific;

	if(block_descriptor_length & 0x7)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
		return;
	}

	if((offset + block_descriptor_length) > data_len)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
		return;
	}

	/* SCSI-2 8-byte block descriptor: density code at +0, 24-bit block
	 * length at +5..+7 (bytes 9..11 of the list).  Commit only after every
	 * mode page has passed validation. */
	if(WhichSystem == SCSICD_PCFX && block_descriptor_length == 8)
	{
		const uint32 requested = ((uint32)data[9] << 16) | ((uint32)data[10] << 8) | data[11];

		pending_mode.scsi2 = 1;
		pending_mode.density = data[4];
		pending_mode.block_len = (uint16)requested;
		PCFXCDTRACE("  SCSI-2 block descriptor: density %02x block length %u", data[4], requested);

		if(PCFXLegacyCD)
		{
			/* Old behaviour: density ignored, 2352 accepted. */
			switch(requested)
			{
				case 2048: case 2324: case 2336: case 2340: case 2352:
					break;
				default:
					CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
					return;
			}
		}
		else if(requested > 0xFFFF || !PCFXScsi2Valid(data[4], requested))
		{
			PCFXCDTRACE("  rejected: density %02x / %u-byte blocks is not a supported combination", data[4], requested);
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
			return;
		}
	}
	offset += block_descriptor_length;

	// Now handle mode pages
	while(offset < data_len)
	{
	 const uint8 code = data[offset++];
	 uint8 param_len = 0;
	 bool page_found = false;

	 if(code == 0x00)
	 {
	  if((offset + 0x5) > data_len)
	  {
           CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
	   return;
	  }

	  UpdateMPCache(0x00);

	  offset += 0x5;
 	  continue;
	 }

	 if(offset >= data_len)
	 {
          CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
	  return;
	 }

         param_len = data[offset++];

	 for(int pi = 0; pi < NumModePages; pi++)
	 {
	  ModePage *mp = &ModePages[pi];

	  if(code == mp->code)
	  {
	   page_found = true;
	
	   if(param_len != mp->param_length)
	   {
            CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
            return;
	   }

	   if((param_len + offset) > data_len)
	   {
            CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
            return;
	   }

	   for(int parami = 0; parami < mp->param_length; parami++)
	   {
	    mp->current_value[parami] &= ~mp->params[parami].real_mask;
	    mp->current_value[parami] |= (data[offset++]) & mp->params[parami].real_mask;
	   }

	   UpdateMPCache(mp->code);
	   break;
	  }
	 }

	 if(!page_found)
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
	  return;
	 }
	}

	if(WhichSystem == SCSICD_PCFX)
	{
		PCFXMode = pending_mode;
		if(PCFXLegacyCD && PCFXMode.scsi2)
			PCFXSectorBytes = PCFXMode.block_len;
		else
			PCFXModeRefresh();
		PCFXCDTRACE("  mode now: %s density %02x, %u-byte blocks", PCFXMode.scsi2 ? "SCSI-2" : "vendor", PCFXMode.density, PCFXSectorBytes);
	}
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoMODESENSE6(const uint8 *cdb)
{
 unsigned int PC = (cdb[2] >> 6) & 0x3;
 unsigned int PageCode = cdb[2] & 0x3F;
 bool DBD = cdb[1] & 0x08;
 int AllocSize = cdb[4];
 int index = 0;
 uint8 data_in[8192];
 uint8 PageMatchOR = 0x00;
 bool AnyPageMatch = false;

 if(!AllocSize)
 {
  SendStatusAndMessage(STATUS_GOOD, 0x00);
  return;
 }

 if(PC == 3)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 if(PageCode == 0x00)	// Special weird case.
 {
  if(DBD || PC)
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }

  memset(data_in, 0, 0xA);
  data_in[0] = 0x09;
  data_in[2] = 0x80;
  if(WhichSystem == SCSICD_PCFX)
  {
   data_in[4] = (PCFXMode.xa << 7) | (PCFXMode.sh << 6) | (PCFXMode.ec << 2) | (PCFXMode.ej & 3);
   data_in[9] = PCFXMode.retry;
  }
  else
   data_in[9] = 0x0F;

  if(AllocSize > 0xA)
   AllocSize = 0xA;

  DoSimpleDataIn(data_in, AllocSize);
  return;
 }

 data_in[0] = 0x00;	// Fill this in later.
 data_in[1] = 0x00;	// Medium type
 data_in[2] = 0x00;	// Device-specific parameter.
 data_in[3] = DBD ? 0x00 : 0x08;	// Block descriptor length.
 index += 4;

 if(!DBD)
 {
  {
   /* Report the density / block length the drive is really using, so that
    * a "save mode, change mode, restore mode" sequence (the BIOS Photo CD
    * probe does exactly this) puts the drive back where it was. */
   uint8 density = 0x00;
   unsigned block_len = 2048;

   if(WhichSystem == SCSICD_PCFX && PC == 0)
   {
    density = PCFXModeIsXA(&PCFXMode) ? 0x81 : 0x00;
    if(PCFXMode.scsi2)
     density = PCFXMode.density;
    block_len = PCFXSectorBytes;
   }
   data_in[index++] = density;
   MDFN_en24msb(&data_in[index], 0x6E); // Number of blocks?
   index += 3;

   data_in[index++] = 0x00;	// Reserved
   MDFN_en24msb(&data_in[index], block_len); // Block length;
   index += 3;
  }
 }

 PageMatchOR = 0x00;
 if(PageCode == 0x3F)
  PageMatchOR = 0x3F;

 for(int pi = 0; pi < NumModePages; pi++)
 {
  const ModePage *mp = &ModePages[pi];
  const ModePageParam *params = &ModePages[pi].params[0];

  if((mp->code | PageMatchOR) != PageCode)
   continue;

  AnyPageMatch = true;

  data_in[index++] = mp->code;
  data_in[index++] = mp->param_length;
  
  for(int parami = 0; parami < mp->param_length; parami++)
  {
   uint8 data;

   if(PC == 0x02)
    data = params[parami].default_value;
   else if(PC == 0x01)
    data = params[parami].alterable_mask;
   else
    data = mp->current_value[parami];

   data_in[index++] = data;
  }
 }

 if(!AnyPageMatch)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 if(AllocSize > index)
  AllocSize = index;

 data_in[0] = AllocSize - 1;

 DoSimpleDataIn(data_in, AllocSize);
}

static void DoSTARTSTOPUNIT6(const uint8 *cdb)
{
	/*
	bool Immed = cdb[1] & 0x01;
	bool LoEj = cdb[4] & 0x02;
	bool Start = cdb[4] & 0x01;
	*/
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoREZEROUNIT(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

// Miraculum behaves differently if the last byte(offset 0x23) of the inquiry data is 0x45(ASCII character 'E').  Relavent code is at PC=0x3E382
// If it's = 0x45, it will run MODE SELECT, and transfer this data to the CD unit: 00 00 00 00 29 01 00
static const uint8 InqData[0x24] =
{
 // Peripheral device-type: CD-ROM/read-only direct access device
 0x05,

 // Removable media: yes
 // Device-type qualifier: 0
 0x80,

 // ISO version: 0
 // ECMA version: 0
 // ANSI version: 2	(SCSI-2? ORLY?)
 0x02,

 // Supports asynchronous event notification: no
 // Supports the terminate I/O process message: no
 // Response data format: 0 (not exactly correct, not exactly incorrect, meh. :b)
 0x00,

 // Additional Length
 0x1F,

 // Reserved
 0x00, 0x00,

 // Yay, no special funky features.
 0x00,

 // 8-15, vendor ID
 // NEC     
 0x4E, 0x45, 0x43, 0x20, 0x20, 0x20, 0x20, 0x20,

 // 16-31, product ID
 // CD-ROM DRIVE:FX 
 0x43, 0x44, 0x2D, 0x52, 0x4F, 0x4D, 0x20, 0x44, 0x52, 0x49, 0x56, 0x45, 0x3A, 0x46, 0x58, 0x20,

 // 32-35, product revision level
 // 1.0 
 0x31, 0x2E, 0x31, 0x20
};

static void DoINQUIRY(const uint8 *cdb)
{
	unsigned int AllocSize = (cdb[4] < sizeof(InqData)) ? cdb[4] : sizeof(InqData);

	if(AllocSize)
		DoSimpleDataIn(InqData, AllocSize);
	else
		SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoNEC_NOP(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}



/********************************************************
*							*
*	PC-FX CD Command 0xDC - EJECT			*
*				  			*
********************************************************/
static void DoNEC_EJECT(const uint8 *cdb)
{
	CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_REQUEST_IN_CDB);
}

/********************************************************
*							*
*	Undocumented 0x3B WRITE BUFFER / 0x3C READ BUFFER	*
*	(one handler in the drive firmware, 4DF4)		*
*							*
********************************************************/
/* The firmware checks the CDB before it moves any data (DRIVE_MCU_FINDINGS.md, 4.1):
 * byte 1 must be 01h, byte 2 (buffer ID) 00h, byte 9 (control) 00h; anything else is
 * INVALID PARAMETER. The data phase of a well-formed command is not modelled here
 * (its direction and target are open items), so that case keeps the INVALID COMMAND
 * answer. */
static void DoNEC_BUFFERCMD(const uint8 *cdb)
{
	if(cdb[1] != 0x01 || cdb[2] != 0x00 || cdb[9] != 0x00)
	 CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	else
	 CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_COMMAND);
}

/********************************************************
*							*
*	SCSI-2 CD Command 0x16 - RESERVE, 0x17 - RELEASE	*
*							*
********************************************************/
/* The firmware (RESERVE 6DF8, RELEASE 6E0C) answers INITIATOR'S ID UNDEFINED (2Fh) only
 * when the initiator ID it took from the selection (C4CBh) equals the drive's own ID
 * (C4CCh). The PC-FX console is the only initiator, so its ID is always defined. The
 * reservation byte (C4CFh) only matters to a second initiator, so it is not kept here.
 * Probed on the firmware (tests/upd7810_handler_probe.c): with C4CBh = 00h, 01h or 07h
 * both commands end GOOD; with C4CBh = 02h (the drive's own ID) both give 2Fh. */
static void DoNEC_RESERVE(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoNEC_RELEASE(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

/********************************************************
*							*
*	SCSI-2 CD Command 0x2F VERIFY(10), 0xAF VERIFY(12)	*
*							*
********************************************************/
/* The firmware (VERIFY 5199) returns GOOD when the transfer length is 0 (probed, both
 * CDB sizes). With a length above 0 it runs a capacity check instead, which answers
 * END OF VOLUME (25h) (probed with no disc). The limit used here is the one READ uses;
 * the firmware's exact comparison was not traced. Nothing is read from the disc. */
static void DoVERIFY(const uint8 *cdb)
{
	uint32 sa = MDFN_de32msb(cdb + 0x2);
	uint32 sc = (cdb[0] == 0x2F) ? MDFN_de16msb(cdb + 0x7) : MDFN_de32msb(cdb + 0x6);

	if(sc && sa > toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

/********************************************************
*							*
*	SCSI-2 CD Command 0x1D - SEND DIAGNOSTIC	*
*							*
********************************************************/
/* NEC SCSICMD_E 1-14: SELF=1 runs the drive's own self-test series, SELF=0 runs none. A healthy drive passes, so
 * both answer GOOD. The firmware's handler (6FC2) was not run to its end (its self-test waits on the 9xxx mechanism
 * answers, see docs/PCFX_CD_MCU.md), so no failure is reported here. No data phase. */
static void DoNEC_SENDDIAG(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoREQUESTSENSE(const uint8 *cdb)
{
	uint8 data_in[8192];

	MakeSense(data_in, cd.key_pending, cd.asc_pending, cd.ascq_pending, cd.fru_pending);

	DoSimpleDataIn(data_in, 18);

	cd.key_pending = 0;
	cd.asc_pending = 0;
	cd.ascq_pending = 0;
	cd.fru_pending = 0;
}

static void EncodeM3TOC(uint8 *buf, uint8 POINTER_RAW, int32 LBA, uint32 PLBA, uint8 control)
{
	uint8 MIN, SEC, FRAC;
	uint8 PMIN, PSEC, PFRAC;

	LBA_to_AMSF(LBA, &MIN, &SEC, &FRAC);
	LBA_to_AMSF(PLBA, &PMIN, &PSEC, &PFRAC);

	buf[0x0] = control << 4;
	buf[0x1] = 0x00;	// TNO
	buf[0x2] = POINTER_RAW;
	buf[0x3] = U8_to_BCD(MIN);
	buf[0x4] = U8_to_BCD(SEC);
	buf[0x5] = U8_to_BCD(FRAC);
	buf[0x6] = 0x00;	// Zero
	buf[0x7] = U8_to_BCD(PMIN);
	buf[0x8] = U8_to_BCD(PSEC);
	buf[0x9] = U8_to_BCD(PFRAC);
}

/********************************************************
*							*
*	PC-FX CD Command 0xDE - Get Directory Info	*
*							*
********************************************************/
static void DoNEC_GETDIRINFO(const uint8 *cdb)
{
 // Problems:
 //	Mode 0x03 has a few semi-indeterminate(but within a range, and they only change when the disc is reloaded) fields on a real PC-FX, that correspond to where in the lead-in area the data
 //	was read, that we don't bother to handle here.
 //	Mode 0x03 returns weird/wrong control field data for the "last track" and "leadout" entries in the "Blue Breaker" TOC.
 //		A bug in the PC-FX CD firmware, or an oddity of the disc(maybe other PC-FX discs are similar)?  Or maybe it's an undefined field in that context?
 //	"Match" value of 0xB0 is probably not handled properly.  Is it to return the catalog number, or something else?

 uint8 data_in[2048];
 uint32 data_in_size = 0;

 memset(data_in, 0, sizeof(data_in));

 switch(cdb[1] & 0x03)
 {
  // This commands returns relevant raw TOC data as encoded in the Q subchannel(sans the CRC bytes).
  case 0x3:
   {
    int offset = 0;
    int32 lilba = -150;
    uint8 match = cdb[2];

    if(match != 0x00 && match != 0xA0 && match != 0xA1 && match != 0xA2 && match != 0xB0)
    {
     CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_ADDRESS);
     return;
    }
    memset(data_in, 0, sizeof(data_in));

    data_in[0] = 0x00;	// Size MSB???
    data_in[1] = 0x00;	// Total Size - 2(we'll fill it in later).
    offset = 2;

    if(!match || match == 0xA0)
    {
     EncodeM3TOC(&data_in[offset], 0xA0, lilba, toc.first_track * 75 * 60 - 150, toc.tracks[toc.first_track].control);
     /* A0 PSEC carries the DISC ID (00h CD-DA/CD-ROM, 10h CD-i, 20h CD-ROM XA). */
     data_in[offset + 0x8] = toc.disc_type;
     lilba++;
     offset += 0xA;
    }

    if(!match || match == 0xA1)
    {
     EncodeM3TOC(&data_in[offset], 0xA1, lilba, toc.last_track * 75 * 60 - 150, toc.tracks[toc.last_track].control);
     lilba++;
     offset += 0xA;
    }
  
    if(!match || match == 0xA2)
    {
     EncodeM3TOC(&data_in[offset], 0xA2, lilba, toc.tracks[100].lba, toc.tracks[100].control);
     lilba++;
     offset += 0xA;
    }

    if(!match)
     for(int track = toc.first_track; track <= toc.last_track; track++)
     {
      EncodeM3TOC(&data_in[offset], U8_to_BCD(track), lilba, toc.tracks[track].lba, toc.tracks[track].control);
      lilba++;
      offset += 0xA;
     }

    if(match == 0xB0)
    {
     memset(&data_in[offset], 0, 0x14);
     offset += 0x14;
    }
    data_in_size = offset;
    MDFN_en16msb(&data_in[0], offset - 2);
   }
   break;

  case 0x0:
   data_in[0] = U8_to_BCD(toc.first_track);
   data_in[1] = U8_to_BCD(toc.last_track);

   data_in_size = 4;
   break;

  case 0x1:
   {
    uint8 m, s, f;

    LBA_to_AMSF(toc.tracks[100].lba, &m, &s, &f);

    data_in[0] = U8_to_BCD(m);
    data_in[1] = U8_to_BCD(s);
    data_in[2] = U8_to_BCD(f);

    data_in_size = 4;
   }
   break;

  case 0x2:
   {
    uint8 m, s, f;
    int track = BCD_to_U8(cdb[2]);

    if(track < toc.first_track || track > toc.last_track)
    {
     CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_ADDRESS);
     return;
    }

    LBA_to_AMSF(toc.tracks[track].lba, &m, &s, &f);

    data_in[0] = U8_to_BCD(m);
    data_in[1] = U8_to_BCD(s);
    data_in[2] = U8_to_BCD(f);
    data_in[3] = toc.tracks[track].control;
    data_in_size = 4;
   }
   break;
 }

 DoSimpleDataIn(data_in, data_in_size);
}

static void DoREADTOC(const uint8 *cdb)
{
 uint8 data_in[8192];
 int FirstTrack = toc.first_track;
 int LastTrack = toc.last_track;
 int StartingTrack = cdb[6];
 unsigned int AllocSize = (cdb[7] << 8) | cdb[8];
 unsigned int RealSize = 0;
 const bool WantInMSF = cdb[1] & 0x2;

 if(!AllocSize)
 {
  SendStatusAndMessage(STATUS_GOOD, 0x00);
  return;
 }

 if((cdb[1] & ~0x2) || cdb[2] || cdb[3] || cdb[4] || cdb[5] || cdb[9])
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 if(!StartingTrack)
  StartingTrack = 1;
 else if(StartingTrack == 0xAA)
 {
  StartingTrack = LastTrack + 1;
 }
 else if(StartingTrack > toc.last_track)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 data_in[2] = FirstTrack;
 data_in[3] = LastTrack;

 RealSize += 4;

 // Read leadout track too LastTrack + 1 ???
 for(int track = StartingTrack; track <= (LastTrack + 1); track++)
 {
  uint8 *subptr = &data_in[RealSize];
  uint32 lba;
  uint8 m, s, f;
  uint32 eff_track;

  if(track == (LastTrack + 1))
   eff_track = 100;
  else
   eff_track = track;

  lba = toc.tracks[eff_track].lba;
  LBA_to_AMSF(lba, &m, &s, &f);

  subptr[0] = 0;
  subptr[1] = toc.tracks[eff_track].control | (toc.tracks[eff_track].adr << 4);

  if(eff_track == 100)
   subptr[2] = 0xAA;
  else
   subptr[2] = track;

  subptr[3] = 0;

  if(WantInMSF)
  {
   subptr[4] = 0;
   subptr[5] = m;		// Min
   subptr[6] = s;		// Sec
   subptr[7] = f;		// Frames
  }
  else
  {
   subptr[4] = lba >> 24;
   subptr[5] = lba >> 16;
   subptr[6] = lba >> 8;
   subptr[7] = lba >> 0;
  }
  RealSize += 8;
 }

 // PC-FX: AllocSize too small doesn't reflect in this.
 data_in[0] = (RealSize - 2) >> 8;
 data_in[1] = (RealSize - 2) >> 0;

 DoSimpleDataIn(data_in, (AllocSize < RealSize) ? AllocSize : RealSize);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x25 - READ CD-ROM CAPACITY	*
*							*
********************************************************/
static void DoREADCDCAP10(const uint8 *cdb)
{
 bool pmi = cdb[8] & 0x1;
 uint32 lba = MDFN_de32msb(cdb + 0x2);
 uint32 ret_lba;
 uint32 ret_bl;
 uint8 data_in[8];

 memset(data_in, 0, sizeof(data_in));

 if(lba > 0x05FF69)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
  return;
 }

 ret_lba = toc.tracks[100].lba - 1;

 if(pmi)
 {
  // Look for the track containing the LBA specified, then search for the first track afterwards that has a different track type(audio, data),
  // and set the returned LBA to the sector preceding that track.
  //
  // If the specified LBA is >= leadout track, return the LBA of the sector immediately before the leadout track.
  //
  // If the specified LBA is < than the LBA of the first track, then return the LBA of sector preceding the first track.  (I don't know if PC-FX can even handle discs like this, though)
  if(lba >= toc.tracks[100].lba)
   ret_lba = toc.tracks[100].lba - 1;
  else if(lba < toc.tracks[toc.first_track].lba)
   ret_lba = toc.tracks[toc.first_track].lba - 1;
  else
  {
   const int track = TOC_FindTrackByLBA(&toc, lba);

   for(int st = track + 1; st <= toc.last_track; st++)
   {
    if((toc.tracks[st].control ^ toc.tracks[track].control) & 0x4)
    {
     ret_lba = toc.tracks[st].lba - 1;
     break;
    }
   }
  }
 }

 ret_bl = (WhichSystem == SCSICD_PCFX) ? PCFXSectorBytes : 2048;

 MDFN_en32msb(&data_in[0], ret_lba);
 MDFN_en32msb(&data_in[4], ret_bl);

 cdda.CDDAStatus = CDDASTATUS_STOPPED;

 DoSimpleDataIn(data_in, 8);
}

static void DoREADHEADER10(const uint8 *cdb)
{
 uint8 data_in[8192];
 bool WantInMSF = cdb[1] & 0x2;
 uint32 HeaderLBA = MDFN_de32msb(cdb + 0x2);
 int AllocSize = MDFN_de16msb(cdb + 0x7);
 uint8 raw_buf[2352 + 96];
 uint8 mode;
 int m, s, f;
 uint32 lba;

 // Don't run command at all if AllocSize == 0(FIXME: On a real PC-FX, this command will return success
 // if there's no CD when AllocSize == 0, implement this here, might require refactoring).
 if(!AllocSize)
 {
  SendStatusAndMessage(STATUS_GOOD, 0x00);
  return;
 }

 if(HeaderLBA >= toc.tracks[100].lba)
 {
  /* measured: END OF VOLUME (A25) */
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, (WhichSystem == SCSICD_PCFX && !PCFXLegacyCD) ? NSE_END_OF_VOLUME : NSE_INVALID_PARAMETER);
  return;
 }

 if(HeaderLBA < toc.tracks[toc.first_track].lba)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  const int hdr_track = TOC_FindTrackByLBA(&toc, HeaderLBA);
  if(hdr_track && !(toc.tracks[hdr_track].control & 0x4))
  {
   /* measured (DIAG5 lab): READ HEADER on an audio sector never completes (>5 s, the initiator gives up) */
   PCFXCDTRACE("READ HEADER at audio LBA %u: no answer", HeaderLBA);
   PCFX_DeferCC(20000.0f, SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK, 0);
   return;
  }
 }

 CDIF_ReadRawSector_C(Cur_CDIF, raw_buf, HeaderLBA);	//, HeaderLBA + 1);
 if(!ValidateRawDataSector(raw_buf))
  return;

 m = BCD_to_U8(raw_buf[12 + 0]);
 s = BCD_to_U8(raw_buf[12 + 1]);
 f = BCD_to_U8(raw_buf[12 + 2]);
 mode = raw_buf[12 + 3];
 lba = AMSF_to_LBA(m, s, f);

 //printf("%d:%d:%d(LBA=%08x) %02x\n", m, s, f, lba, mode);

 data_in[0] = mode;
 data_in[1] = 0;
 data_in[2] = 0;
 data_in[3] = 0;

 if(WantInMSF)
 {
  data_in[4] = 0;
  data_in[5] = m;	// Min
  data_in[6] = s;	// Sec
  data_in[7] = f;	// Frames
 }
 else
 {
  data_in[4] = lba >> 24;
  data_in[5] = lba >> 16;
  data_in[6] = lba >> 8;
  data_in[7] = lba >> 0;
 }

 cdda.CDDAStatus = CDDASTATUS_STOPPED;

 DoSimpleDataIn(data_in, 8);
}

static void DoNEC_SST(const uint8 *cdb)		// Command 0xDB, Set Stop Time
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoPABase_Impl(const uint32 lba, const uint32 length, unsigned int status, unsigned int mode)
{
 if(lba > toc.tracks[100].lba) // > is not a typo, it's a PC-FX bug apparently.
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }
  
 if(lba < toc.tracks[toc.first_track].lba)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 if(!length)	// FIXME to return good status in this case even if no CD is present
 {
  SendStatusAndMessage(STATUS_GOOD, 0x00);
  return;
 }
 else
 {
  if(toc.tracks[TOC_FindTrackByLBA(&toc, lba)].control & 0x04)
  {
   CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_AUDIO_TRACK);
   return;
  }

  cdda.CDDAReadPos = 588;
  read_sec = read_sec_start = lba;
  read_sec_end = read_sec_start + length;

  cdda.CDDAStatus = status;
  cdda.PlayMode = mode;

  if(read_sec < toc.tracks[100].lba)
  {
   CDIF_HintReadSector_C(Cur_CDIF, read_sec);	//, read_sec_end, read_sec_start);
  }
 }

 PCFX_SetAudioSeekDelay(lba, STATUS_GOOD, 0x00);
}



/********************************************************
*							*
*	PC-FX CD Command 0xD8 - SAPSP			*
*							*
********************************************************/
static void DoNEC_SAPSP(const uint8 *cdb)
{
 uint32 lba;

 switch (cdb[9] & 0xc0)
 {
  default: 
	CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	return;
	break;

  case 0x00:
	lba = MDFN_de24msb(&cdb[3]);
	break;

  case 0x40:
	{
	 uint8 m, s, f;

	 if(!BCD_to_U8_check(cdb[2], &m) || !BCD_to_U8_check(cdb[3], &s) || !BCD_to_U8_check(cdb[4], &f))
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	  return;
	 }

	 lba = AMSF_to_LBA(m, s, f);
	}
	break;

  case 0x80:
	{
	 uint8 track;

	 if(!cdb[2] || !BCD_to_U8_check(cdb[2], &track))
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	  return;
	 }

	 if(track == toc.last_track + 1)
	  track = 100;
	 else if(track > toc.last_track)
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
	  return;
	 }
	 lba = toc.tracks[track].lba;
	}
	break;
 }

 if(cdb[1] & 0x01)
  DoPABase(lba, toc.tracks[100].lba - lba, CDDASTATUS_PLAYING, PLAYMODE_NORMAL);
 else
  DoPABase(lba, toc.tracks[100].lba - lba, CDDASTATUS_PAUSED, PLAYMODE_SILENT);
}



/********************************************************
*							*
*	PC-FX CD Command 0xD9 - SAPEP			*
*							*
********************************************************/
static void DoNEC_SAPEP(const uint8 *cdb)
{
 uint32 lba;

 if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
  return;
 }

 switch (cdb[9] & 0xc0)
 {
  default: 
	CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	return;
	break;

  case 0x00:
	lba = MDFN_de24msb(&cdb[3]);
	break;

  case 0x40:
	{
	 uint8 m, s, f;

	 if(!BCD_to_U8_check(cdb[2], &m) || !BCD_to_U8_check(cdb[3], &s) || !BCD_to_U8_check(cdb[4], &f))
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	  return;
	 }

	 lba = AMSF_to_LBA(m, s, f);
	}
	break;

  case 0x80:
	{
	 uint8 track;

	 if(!cdb[2] || !BCD_to_U8_check(cdb[2], &track))
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
	  return;
	 }

	 if(track == toc.last_track + 1)
	  track = 100;
	 else if(track > toc.last_track)
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
	  return;
	 }
	 lba = toc.tracks[track].lba;
	}
	break;
 }

 switch(cdb[1] & 0x7)
 {
   case 0x00: cdda.PlayMode = PLAYMODE_SILENT;
	      break;

   case 0x04: cdda.PlayMode = PLAYMODE_LOOP;
	      break;

   default:   cdda.PlayMode = PLAYMODE_NORMAL;
	      break;
 }
 const bool from_pause = cdda.CDDAStatus == CDDASTATUS_PAUSED;
 cdda.CDDAStatus = CDDASTATUS_PLAYING;

 read_sec_end = lba;

 /* FE_game hwtest4 Page 8 (c) (console 2026-12-12, pressed Blue Breaker): D9 after D8 answers in
  * 11 ms (0 ms gap) / 9 ms (300 ms gap), with audio output starting ~78 ms after the answer.
  * Keep the +100 ms answer delay only on CD-R where the 2026-12-09 recordings were taken. */
 if(from_pause && PCFX_ShouldDelayCommandSeek())
 {
  if(PCFX_CDR())
  {
   PCFX_DelayStatusAndMessage(STATUS_GOOD, 0x00, PCFX_MSToClocks(100.0f), pcfx_head_pos);
   PCFXAudioDelay = PCFX_MSToClocks(100.0f + 78.0f);
   return;
  }
  PCFXAudioDelay = PCFX_MSToClocks(78.0f);
 }
 SendStatusAndMessage(STATUS_GOOD, 0x00);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x45 - PLAY AUDIO(10) 	*
*				  			*
********************************************************/
static void DoPA10(const uint8 *cdb)
{
	// Real PC-FX Bug: Error out on LBA >(not >=) leadout sector number
	const uint32 lba = MDFN_de32msb(cdb + 0x2);
	const uint16 length = MDFN_de16msb(cdb + 0x7);

	DoPABase(lba, length);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0xA5 - PLAY AUDIO(12) 	*
*				  			*
********************************************************/
static void DoPA12(const uint8 *cdb)
{
	// Real PC-FX Bug: Error out on LBA >(not >=) leadout sector number
	const uint32 lba = MDFN_de32msb(cdb + 0x2);
	const uint32 length = MDFN_de32msb(cdb + 0x6);

	DoPABase(lba, length);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x47 - PLAY AUDIO MSF 	*
*				  			*
********************************************************/
static void DoPAMSF(const uint8 *cdb)
{
	int32 lba_start, lba_end;
	lba_start = AMSF_to_LBA(cdb[3], cdb[4], cdb[5]);
	lba_end = AMSF_to_LBA(cdb[6], cdb[7], cdb[8]);

	if(lba_start < 0 || lba_end < 0 || lba_start >= (int32)toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	if(lba_start == lba_end)
	{
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}
	else if(lba_start > lba_end)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_ADDRESS);
		return;
	}

	cdda.CDDAReadPos = 588;
	read_sec = read_sec_start = lba_start;
	read_sec_end = lba_end;

	cdda.CDDAStatus = CDDASTATUS_PLAYING;
	cdda.PlayMode = PLAYMODE_NORMAL;

	PCFX_SetAudioSeekDelay((uint32)lba_start, STATUS_GOOD, 0x00);
}



static void DoPATI(const uint8 *cdb)
{
	// "Boundary Gate" uses this command.
	// Problems:
	//  The index fields aren't handled.  The ending index wouldn't be too bad, but the starting index would require a bit of work and code uglyfying(to scan for the index), and may be highly
	//  problematic when Mednafen is used with a physical CD.
	int StartTrack = cdb[4];
	int EndTrack = cdb[7];
	//int StartIndex = cdb[5];
	//int EndIndex = cdb[8];
	if(!StartTrack || StartTrack < toc.first_track || StartTrack > toc.last_track)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}
	DoPABase(toc.tracks[StartTrack].lba, toc.tracks[EndTrack].lba - toc.tracks[StartTrack].lba);
}


static void DoPATRBase(const uint32 lba, const uint32 length)
{
	if(lba >= toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	if(lba < toc.tracks[toc.first_track].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	if(!length)	// FIXME to return good status in this case even if no CD is present
	{
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}
	else
	{  
		if(toc.tracks[TOC_FindTrackByLBA(&toc, lba)].control & 0x04)
		{
			CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_AUDIO_TRACK);
			return;
		}

		cdda.CDDAReadPos = 588;
		read_sec = read_sec_start = lba;
		read_sec_end = read_sec_start + length;

		cdda.CDDAStatus = CDDASTATUS_PLAYING;
		cdda.PlayMode = PLAYMODE_NORMAL;
	}
	PCFX_SetAudioSeekDelay(lba, STATUS_GOOD, 0x00);
}


/********************************************************
*							*
*	SCSI-2 CD Command 0x49 - PLAY AUDIO TRACK 	*
*				  RELATIVE(10)		*
********************************************************/
static void DoPATR10(const uint8 *cdb)
{
 const int32 rel_lba = MDFN_de32msb(cdb + 0x2);
 const int StartTrack = cdb[6];
 const uint16 length = MDFN_de16msb(cdb + 0x7);

 if(!StartTrack || StartTrack < toc.first_track || StartTrack > toc.last_track)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 DoPATRBase(toc.tracks[StartTrack].lba + rel_lba, length);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0xA9 - PLAY AUDIO TRACK 	*
*				  RELATIVE(12)		*
********************************************************/
static void DoPATR12(const uint8 *cdb)
{
 const int32 rel_lba = MDFN_de32msb(cdb + 0x2);
 const int StartTrack = cdb[10];
 const uint32 length = MDFN_de32msb(cdb + 0x6);

 if(!StartTrack || StartTrack < toc.first_track || StartTrack > toc.last_track)
 { 
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
  return;
 }

 DoPATRBase(toc.tracks[StartTrack].lba + rel_lba, length);
}

static void DoPAUSERESUME(const uint8 *cdb)
{
	// Pause/resume
	// "It shall not be considered an error to request a pause when a pause is already in effect, 
	// or to request a resume when a play operation is in progress."

	if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
		return;
	}

	if(cdb[8] & 1)	// Resume
		cdda.CDDAStatus = CDDASTATUS_PLAYING;
	else
		cdda.CDDAStatus = CDDASTATUS_PAUSED;

	SendStatusAndMessage(STATUS_GOOD, 0x00);
}





static void DoREADBase(uint32 sa, uint32 sc)
{
	int track;

	if(sa > toc.tracks[100].lba) // Another one of those off-by-one PC-FX CD bugs.
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	if((track = TOC_FindTrackByLBA(&toc, sa)) == 0)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	if(!((toc.tracks[track].control) & 0x4))
	{
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK);
		return;
	}

	// Case for READ(10) and READ(12) where sc == 0, and sa == toc.tracks[100].lba
	if(!sc && sa == toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return;
	}
 
	SectorAddr = sa;
	SectorCount = sc;
	if(SectorCount)
	{
		/* KING CPU-PIO read-failure model: a new command is a fresh attempt --
		 * its transfer method (PIO vs DMA) hasn't been observed yet, so don't
		 * carry over whether the previous attempt was seen as CPU-PIO. See
		 * KING_PIOReadResetLatch() in king.c. */
		KING_PIOReadResetLatch();
		CDIF_HintReadSector_C(Cur_CDIF, sa);	//, sa + sc);
		int64 land = 0;				/* clocks from now until the head is on the target track */
		bool buffered = false;
		PCFXBufferedLeft = 0;
		if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
		{
			if(PCFXRAValid)		/* where the read-ahead got to */
			{
				int64 got = (monotonic_timestamp - PCFXRATime) / PCFX_SectorClocks();
				if(got > PCFX_ReadAheadSectors()) got = PCFX_ReadAheadSectors();
				if(sa >= PCFXRAStart && sa < PCFXRAStart + (uint32)got)
				{
					buffered = true;
					PCFXBufferedLeft = (int32)(PCFXRAStart + (uint32)got - sa);
				}
				if(PCFX_ShouldEmulateSeek())
					pcfx_head_pos = PCFXRAStart + (uint32)got;
				PCFXRAValid = false;
			}
			PCFXEccStalled = false;
			/* A read served wholly from the drive's read-ahead buffer answers immediately without spinning up
			 * the disc (FE_game hwtest4 S15, console 2026-12-12: after 2/6/9/12 s idle, LBA+1 answered in
			 * 30..34 ms with 1st byte in 6..7 ms; also diagnostic disc D5: 6..8 ms after 5..30 s idle). */
			if(!(buffered && SectorCount <= (uint32)PCFXBufferedLeft) &&
			   !PCFXEnvFlag("PCFXEMU_CD_NO_SPINUP") && PCFXIdleClocks > PCFXSpinDownClocks())	/* the motor idled and stopped */
			{
				PCFXSpinStart = monotonic_timestamp;
				land += PCFX_MSToClocks(PCFX_SPINUP_LOCK_FIELDS * PCFX_FIELD_MS);
			}
			if(!(buffered && SectorCount <= (uint32)PCFXBufferedLeft))
				PCFXIdleClocks = 0;
		}
		CDReadTimer = PCFX_SectorClocks();
		if(buffered)
			CDReadTimer = PCFX_SectorClocks() / PCFX_BUFFER_SECTOR_DIV;
		else if(PCFX_ShouldEmulateSeek())
		{
			const int spr = PCFX_CDSectorsPerRevolution((int)sa);
			const double sector = (double)PCFX_SectorClocks();
			float ms = PCFX_CDSeekMS((int)pcfx_head_pos, (int)sa);
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			{
				/* half a revolution of the measured seek was rotation: wait for the real one */
				const float half = (float)(spr * sector * 500.0 / System_Clock);
				ms = ms > half ? ms - half : 0.0f;
				land += PCFX_MSToClocks(ms);
				const double phase = fmod((double)(monotonic_timestamp + land) / sector, (double)spr);
				land += (int64)(fmod((double)(sa % (uint32)spr) - phase + 2.0 * spr, (double)spr) * sector);
			}
			else
				land += PCFX_MSToClocks(ms);
		}
		CDReadTimer += (int32)land;
	}
	else
	{
		CDReadTimer = 0;
		SendStatusAndMessage(STATUS_GOOD, 0x00);
	}
	cdda.CDDAStatus = CDDASTATUS_STOPPED;
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x08 - READ(6)		*
*							*
********************************************************/
static void DoREAD6(const uint8 *cdb)
{
	uint32 sa = ((cdb[1] & 0x1F) << 16) | (cdb[2] << 8) | (cdb[3] << 0);
	uint32 sc = cdb[4];

	// TODO: confirm real PCE does this(PC-FX does at least).
	if(!sc) sc = 256;

	CDXFERDBG("READ(6)  lba=%u sectors=%u\n", sa, sc);
	DoREADBase(sa, sc);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x28 - READ(10)		*
*							*
********************************************************/
static void DoREAD10(const uint8 *cdb)
{
 uint32 sa = MDFN_de32msb(cdb + 0x2);
 uint32 sc = MDFN_de16msb(cdb + 0x7);

 CDXFERDBG("READ(10) lba=%u sectors=%u\n", sa, sc);
 DoREADBase(sa, sc);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0xA8 - READ(12)		*
*							*
********************************************************/
static void DoREAD12(const uint8 *cdb)
{
 uint32 sa = MDFN_de32msb(cdb + 0x2);
 uint32 sc = MDFN_de32msb(cdb + 0x6);

 CDXFERDBG("READ(12) lba=%u sectors=%u\n", sa, sc);
 DoREADBase(sa, sc);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x34 - PREFETCH(10)		*
*							*
********************************************************/
static void DoPREFETCH(const uint8 *cdb)
{
	uint32 lba = MDFN_de32msb(cdb + 0x2);
	//uint32 len = MDFN_de16msb(cdb + 0x7);
	//bool reladdr = cdb[1] & 0x1;
	//bool immed = cdb[1] & 0x2;

	// Note: This command appears to lock up the CD unit to some degree on a real PC-FX if the (lba + len) >= leadout_track_lba,
	// more testing is needed if we ever try to fully emulate this command.
	if(lba >= (int32)toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	SendStatusAndMessage(STATUS_CONDITION_MET, 0x00);
}




static void DoSEEKBase(uint32 lba)
{
	if(lba >= toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	} 
	cdda.CDDAStatus = CDDASTATUS_STOPPED;
	PCFX_SetSeekStatusDelay(lba, STATUS_GOOD, 0x00);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x0B - SEEK(6)		*
*							*
********************************************************/
static void DoSEEK6(const uint8 *cdb)
{
	uint32 lba = ((cdb[1] & 0x1F) << 16) | (cdb[2] << 8) | cdb[3];
	DoSEEKBase(lba);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x2B - SEEK(10)		*
*							*
********************************************************/
static void DoSEEK10(const uint8 *cdb)
{
	uint32 lba = MDFN_de32msb(cdb + 0x2);
	DoSEEKBase(lba);
}

// 353
/********************************************************
*							*
*	SCSI-2 CD Command 0x42 - READ SUB-CHANNEL(10)	*
*							*
********************************************************/
static void DoREADSUBCHANNEL(const uint8 *cdb)
{
	uint8 data_in[8192];
	int DataFormat = cdb[3];
	int TrackNum = cdb[6];
	int AllocSize = (cdb[7] << 8) | cdb[8];
	bool WantQ = cdb[2] & 0x40;
	bool WantMSF = cdb[1] & 0x02;
	uint32 offset = 0;

	if(!AllocSize)
	{
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	if(DataFormat > 0x3)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	if(DataFormat == 0x3 && (TrackNum < toc.first_track || TrackNum > toc.last_track))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	data_in[offset++] = 0;

	// FIXME:  Is this audio status code correct for scanning playback??
	if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
		data_in[offset++] = 0x11;	// Audio play operation in progress
	else if(cdda.CDDAStatus == CDDASTATUS_PAUSED)
		data_in[offset++] = 0x12;	// Audio play operation paused
	else
		data_in[offset++] = 0x13;	// 0x13(audio play operation completed successfully) or 0x15(no current audio status to return)? :(

	// Subchannel data length(at data_in[0x2], filled out at the end of the function)
	data_in[offset++] = 0x00;
	data_in[offset++] = 0x00;

	if(WantQ)
	{
		// Sub-channel format code
		data_in[offset++] = DataFormat;
		if(!DataFormat || DataFormat == 0x01)
		{
			uint8 *SubQBuf = cd.SubQBuf[QMode_Time];
			data_in[offset++] = ((SubQBuf[0] & 0x0F) << 4) | ((SubQBuf[0] & 0xF0) >> 4); // Control/adr
			data_in[offset++] = SubQBuf[1]; // Track
			data_in[offset++] = SubQBuf[2]; // Index

			// Absolute CD-ROM address
			if(WantMSF)
			{
				data_in[offset++] = 0;
				data_in[offset++] = BCD_to_U8(SubQBuf[7]); // M
				data_in[offset++] = BCD_to_U8(SubQBuf[8]); // S
				data_in[offset++] = BCD_to_U8(SubQBuf[9]); // F
			}
			else
			{
				uint32 tmp_lba = BCD_to_U8(SubQBuf[7]) * 60 * 75 + BCD_to_U8(SubQBuf[8]) * 75 + BCD_to_U8(SubQBuf[9]) - 150;
				data_in[offset++] = tmp_lba >> 24;
				data_in[offset++] = tmp_lba >> 16;
				data_in[offset++] = tmp_lba >> 8;
				data_in[offset++] = tmp_lba >> 0;
			}

			// Relative CD-ROM address
			if(WantMSF)
			{
				data_in[offset++] = 0;
				data_in[offset++] = BCD_to_U8(SubQBuf[3]); // M
				data_in[offset++] = BCD_to_U8(SubQBuf[4]); // S
				data_in[offset++] = BCD_to_U8(SubQBuf[5]); // F
			}
			else
			{
				uint32 tmp_lba = BCD_to_U8(SubQBuf[3]) * 60 * 75 + BCD_to_U8(SubQBuf[4]) * 75 + BCD_to_U8(SubQBuf[5]);	// Don't subtract 150 in the conversion!

				data_in[offset++] = tmp_lba >> 24;
				data_in[offset++] = tmp_lba >> 16;
				data_in[offset++] = tmp_lba >> 8;
				data_in[offset++] = tmp_lba >> 0;
			}
		}

		if(!DataFormat || DataFormat == 0x02)
		{
			if(DataFormat == 0x02)
			{
				data_in[offset++] = 0x00;
				data_in[offset++] = 0x00;
				data_in[offset++] = 0x00;
			}
			data_in[offset++] = 0x00;	// MCVal and reserved.
			for(uint_fast8_t i = 0; i < 15; i++)
				data_in[offset++] = 0x00;
		}
		// Track ISRC
		if(!DataFormat || DataFormat == 0x03)
		{
			if(DataFormat == 0x03)
			{
				uint8 *SubQBuf = cd.SubQBuf[QMode_Time];	// FIXME
				data_in[offset++] = ((SubQBuf[0] & 0x0F) << 4) | ((SubQBuf[0] & 0xF0) >> 4); // Control/adr
				data_in[offset++] = TrackNum;	// From sub Q or from parameter?
				data_in[offset++] = 0x00;		// Reserved.
			}
			data_in[offset++] = 0x00; // TCVal and reserved
			for(uint_fast8_t i = 0; i < 15; i++)
				data_in[offset++] = 0x00;
		}
	}

	MDFN_en16msb(&data_in[0x2], offset - 0x4);
	DoSimpleDataIn(data_in, (AllocSize > offset) ? offset : AllocSize);
}



/********************************************************
*							*
*	PC-FX CD Command 0xDD - READ SUB Q		*
*				  			*
********************************************************/
static void DoNEC_READSUBQ(const uint8 *cdb)
{
	uint8 *SubQBuf = cd.SubQBuf[QMode_Time];
	uint8 data_in[10];
	const uint8 alloc_size = (cdb[1] < 10) ? cdb[1] : 10;

	memset(data_in, 0x00, 10);

	if(cdda.CDDAStatus == CDDASTATUS_PAUSED)
		data_in[0] = 2;		// Pause
	else if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING) // FIXME:  Is this the correct status code for scanning playback?
		data_in[0] = 0;		// Playing
	else
		data_in[0] = 3;		// Stopped

	data_in[1] = SubQBuf[0];	// Control/adr
	data_in[2] = SubQBuf[1];	// Track
	data_in[3] = SubQBuf[2];	// Index
	data_in[4] = SubQBuf[3];	// M(rel)
	data_in[5] = SubQBuf[4];	// S(rel)
	data_in[6] = SubQBuf[5];	// F(rel)
	data_in[7] = SubQBuf[7];	// M(abs)
	data_in[8] = SubQBuf[8];	// S(abs)
	data_in[9] = SubQBuf[9];	// F(abs)

	DoSimpleDataIn(data_in, alloc_size);
}

static void DoTESTUNITREADY(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoNEC_PAUSE(const uint8 *cdb)
{
	if(cdda.CDDAStatus != CDDASTATUS_STOPPED) // Hmm, should we give an error if it tries to pause and it's already paused?
	{
		cdda.CDDAStatus = CDDASTATUS_PAUSED;
		SendStatusAndMessage(STATUS_GOOD, 0x00);
	}
	else // Definitely give an error if it tries to pause when no track is playing!
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
	}
}

static void DoNEC_SCAN(const uint8 *cdb)
{
	uint32 sector_tmp = 0;
	// 0: 0xD2
	// 1: 0x03 = reverse scan, 0x02 = forward scan
	// 2: End M
	// 3: End S
	// 4: End F

	switch (cdb[9] & 0xc0)
	{
		default:
		break;
		case 0x00:
			sector_tmp = (cdb[3] << 16) | (cdb[4] << 8) | cdb[5];
		break;
		case 0x40:
			sector_tmp = AMSF_to_LBA(BCD_to_U8(cdb[2]), BCD_to_U8(cdb[3]), BCD_to_U8(cdb[4]));
		break;
		case 0x80:	// FIXME: error on invalid track number???
			sector_tmp = toc.tracks[BCD_to_U8(cdb[2])].lba;
		break;
	}

	cdda.ScanMode = cdb[1] & 0x3;
	cdda.scan_sec_end = sector_tmp;

	if(cdda.CDDAStatus != CDDASTATUS_STOPPED)
	{
		if(cdda.ScanMode)
		{
			cdda.CDDAStatus = CDDASTATUS_SCANNING;
		}
	}
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0x1E - PREVENT/ALLOW MEDIUM 	*
*				  REMOVAL		*
********************************************************/
static void DoPREVENTALLOWREMOVAL(const uint8 *cdb)
{
	CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_REQUEST_IN_CDB);
}


#define SCF_REQUIRES_MEDIUM	0x0001
#define SCF_INCOMPLETE		0x4000
#define SCF_UNTESTED		0x8000

typedef struct
{
 uint8 cmd;
 uint32 flags;
 void (*func)(const uint8 *cdb);
 const char *pretty_name;
 const char *format_string;
} SCSICH;

static const int32 RequiredCDBLen[16] =
{
 6, // 0x0n
 6, // 0x1n
 10, // 0x2n
 10, // 0x3n
 10, // 0x4n
 10, // 0x5n
 10, // 0x6n
 10, // 0x7n
 10, // 0x8n
 10, // 0x9n
 12, // 0xAn
 12, // 0xBn
 10, // 0xCn
 10, // 0xDn
 10, // 0xEn
 10, // 0xFn
};

static SCSICH PCFXCommandDefs[] =
{
 { 0x00, SCF_REQUIRES_MEDIUM, DoTESTUNITREADY, "Test Unit Ready" },
 { 0x01, 0/* ? */, DoREZEROUNIT, "Rezero Unit" },
 { 0x03, 0, DoREQUESTSENSE, "Request Sense" },
 { 0x08, SCF_REQUIRES_MEDIUM, DoREAD6, "Read(6)" },
 { 0x0B, SCF_REQUIRES_MEDIUM, DoSEEK6, "Seek(6)" },
 { 0x0D, 0, DoNEC_NOP, "No Operation" },
 { 0x12, 0, DoINQUIRY, "Inquiry" },
 { 0x15, 0, DoMODESELECT6, "Mode Select(6)" },
 { 0x16, 0, DoNEC_RESERVE, "Reserve" },			// 9.2.12, firmware 6DF8
 { 0x17, 0, DoNEC_RELEASE, "Release" },			// 9.2.11, firmware 6E0C
 { 0x1A, 0, DoMODESENSE6, "Mode Sense(6)" },
 { 0x1B, SCF_REQUIRES_MEDIUM, DoSTARTSTOPUNIT6, "Start/Stop Unit" },		// 9.2.17
 { 0x1D, 0, DoNEC_SENDDIAG, "Send Diagnostic" },		// 8.2.15
 { 0x1E, 0, DoPREVENTALLOWREMOVAL, "Prevent/Allow Media Removal" },

 { 0x25, SCF_REQUIRES_MEDIUM, DoREADCDCAP10, "Read CD-ROM Capacity" },	// 14.2.8
 { 0x28, SCF_REQUIRES_MEDIUM, DoREAD10, "Read(10)" },
 { 0x2B, SCF_REQUIRES_MEDIUM, DoSEEK10, "Seek(10)" },

 { 0x2F, SCF_REQUIRES_MEDIUM, DoVERIFY, "Verify(10)" },		// 16.2.11, firmware 5199

 { 0x34, SCF_REQUIRES_MEDIUM, DoPREFETCH, "Prefetch" },
 { 0x3B, 0, DoNEC_BUFFERCMD, "Write Buffer" },		// 8.2.17, firmware 4DF4
 { 0x3C, 0, DoNEC_BUFFERCMD, "Read Buffer" },		// 8.2.12, firmware 4DF4

 { 0x42, SCF_REQUIRES_MEDIUM, DoREADSUBCHANNEL, "Read Subchannel" },
 { 0x43, SCF_REQUIRES_MEDIUM, DoREADTOC, "Read TOC" },
 { 0x44, SCF_REQUIRES_MEDIUM, DoREADHEADER10, "Read Header" },

 { 0x45, SCF_REQUIRES_MEDIUM, DoPA10, "Play Audio(10)" },
 { 0x47, SCF_REQUIRES_MEDIUM, DoPAMSF, "Play Audio MSF" },
 { 0x48, SCF_REQUIRES_MEDIUM, DoPATI, "Play Audio Track Index" },
 { 0x49, SCF_REQUIRES_MEDIUM, DoPATR10, "Play Audio Track Relative(10)" },
 { 0x4B, SCF_REQUIRES_MEDIUM, DoPAUSERESUME, "Pause/Resume" },

 { 0xA5, SCF_REQUIRES_MEDIUM, DoPA12, "Play Audio(12)" },
 { 0xA8, SCF_REQUIRES_MEDIUM, DoREAD12, "Read(12)" },
 { 0xA9, SCF_REQUIRES_MEDIUM, DoPATR12, "Play Audio Track Relative(12)" },

 { 0xAF, SCF_REQUIRES_MEDIUM, DoVERIFY, "Verify(12)" },		// 16.2.12, firmware 5199

 { 0xD2, SCF_REQUIRES_MEDIUM, DoNEC_SCAN, "Scan" },
 { 0xD8, SCF_REQUIRES_MEDIUM, DoNEC_SAPSP, "Set Audio Playback Start Position" }, // "Audio track search"
 { 0xD9, SCF_REQUIRES_MEDIUM, DoNEC_SAPEP, "Set Audio Playback End Position" },   // "Play"
 { 0xDA, SCF_REQUIRES_MEDIUM, DoNEC_PAUSE, "Pause" },			     // "Still"
 { 0xDB, SCF_REQUIRES_MEDIUM | SCF_UNTESTED, DoNEC_SST, "Set Stop Time" },
 { 0xDC, SCF_REQUIRES_MEDIUM, DoNEC_EJECT, "Eject" },
 { 0xDD, SCF_REQUIRES_MEDIUM, DoNEC_READSUBQ, "Read Subchannel Q" },
 { 0xDE, SCF_REQUIRES_MEDIUM, DoNEC_GETDIRINFO, "Get Dir Info" },

 { 0xFF, 0, 0, NULL, NULL },
};


void SCSICD_ResetTS(uint32 ts_base)
{
	lastts = ts_base;
}

void SCSICD_GetCDDAValues(int16 *left, int16 *right)
{
 if(cdda.CDDAStatus)
 {
  if(left) *left = cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2];
  if(right) *right = cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + 1];
 }
 else
 {
  if(left) *left = 0;
  if(right) *right = 0;
 }
}

static inline int32 scale_cdda_delta(int32 v)
{
	return (v >= 0) ? ((v + 8) / 16) : ((v - 8) / 16);
}

static void PCFX_DeferCC(float ms, int key, int asc, int ascq)
{
	PCFXDeferCCTimer = PCFX_MSToClocks(ms);
	PCFXDeferKey = key;
	PCFXDeferAsc = asc;
	PCFXDeferAscq = ascq;
}

/* A command whose firmware latency has elapsed: apply the post-reset behaviour, then run it. */
static void PCFXRunDeferredCommand(void)
{
	const uint8 cmd = PCFXCmdCdb[0];
	const bool media_address = (cmd == 0x08 || cmd == 0x28 || cmd == 0xA8 || cmd == 0x44 ||
	                            cmd == 0x0B || cmd == 0x2B || cmd == 0x34);

	if(cmd != 0x12 && cmd != 0x03 && PCFXUnitAttention)
	{
		PCFXUnitAttention = false;
		PCFXCDTRACE("UNIT ATTENTION after bus reset");
		CommandCCError(SENSEKEY_UNIT_ATTENTION, NSE_UNIT_ATTENTION_RESET);
		return;
	}
	if(media_address && PCFXInitTimer > 0)
	{
		PCFXCDTRACE("drive still initialising after reset: END OF VOLUME");
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}
	if((PCFXCmdFlags & SCF_REQUIRES_MEDIUM) && cmd != 0xDC && cmd != 0x2F && cmd != 0xAF && PCFXInitTimer > 0)
	{
		/* NEC uPD78C10 drive firmware (CALL 01F9h -> 618Eh) and SCSICMD_E 1-2: while the drive is still
		 * initialising after power-on/reset (before TOC read completes and C400h leaves 00h), TEST UNIT READY,
		 * READ TOC, GET DIR INFO, READ CAPACITY, etc. return CHECK CONDITION / NOT READY / DRIVE NOT READY (02/04h). */
		PCFXCDTRACE("drive still initialising after reset: DRIVE NOT READY");
		CommandCCError(SENSEKEY_NOT_READY, NSE_DRIVE_NOT_READY);
		return;
	}

	{
		const bool prev_ps = (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING);
		PCFXCmdFunc(PCFXCmdCdb);
		const bool new_ps = (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING);
		if(!prev_ps && new_ps)
		{
			memset(cdda.sr, 0, sizeof(cdda.sr));
			memset(cdda.DeemphState, 0, sizeof(cdda.DeemphState));
		}
	}
}

static inline void RunPCFXLatency(int32 run_time)
{
	if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD)
		return;

	if(PCFXIdleClocks < ((int64)1 << 40))
		PCFXIdleClocks += run_time;
	if(PCFXReqWait > 0)
		PCFXReqWait = PCFXReqWait > run_time ? PCFXReqWait - run_time : 0;
	if(PCFXStatusPhaseTimer > 0)
		PCFXStatusPhaseTimer = PCFXStatusPhaseTimer > run_time ? PCFXStatusPhaseTimer - run_time : 0;
	if(PCFXBsyHoldTimer > 0)
		PCFXBsyHoldTimer = PCFXBsyHoldTimer > run_time ? PCFXBsyHoldTimer - run_time : 0;
	if(PCFXInitTimer > 0)
		PCFXInitTimer -= run_time;

	if(PCFXDeferCCTimer > 0)
	{
		PCFXDeferCCTimer -= run_time;
		if(PCFXDeferCCTimer <= 0)
		{
			SCSI_FIFO_Flush(din);
			cd.data_transfer_done = false;
			CDReadTimer = 0;
			CommandCCError_Impl(PCFXDeferKey, PCFXDeferAsc, PCFXDeferAscq);
		}
	}
	if(PCFXCmdTimer > 0)
	{
		PCFXCmdTimer -= run_time;
		if(PCFXCmdTimer <= 0)
			PCFXRunDeferredCommand();
	}
}

static inline void RunPCFXDelayedStatus(int32 run_time)
{
	/* Disabling the option while a command is waiting completes it immediately. */
	if(!MDFN_GetPCFXSeekAudioDelay())
	{
		PCFXSeekTimer = 0;
		PCFXAudioDelay = 0;
	}

	if(PCFXSeekTimer > 0)
	{
		PCFXSeekTimer -= run_time;
		if(PCFXSeekTimer < 0)
			PCFXSeekTimer = 0;
	}

	if(PCFXSeekTimer == 0 && PCFXHasPendingHeadPos)
	{
		pcfx_head_pos = PCFXSeekTarget;
		PCFXHasPendingHeadPos = false;
	}

	if(PCFXSeekTimer == 0 && PCFXHasDelayedStatus)
	{
		const uint8 status = PCFXDelayedStatus;
		const uint8 message = PCFXDelayedMessage;

		PCFXHasDelayedStatus = false;
		SendStatusAndMessage(status, message);
	}
}

static inline void RunCDDA(uint32 system_timestamp, int32 run_time)
{
	if(PCFXSeekTimer > 0)
		return;

	if(PCFXAudioDelay > 0)
	{
		PCFXAudioDelay -= run_time;
		if(PCFXAudioDelay < 0)
			PCFXAudioDelay = 0;
	}

	if(PCFXAudioDelay > 0)
		return;

	if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
	{
		int32 sample[2];
		cdda.CDDADiv -= run_time << 16;

		while(cdda.CDDADiv <= 0)
		{
			cdda.CDDADiv += cdda.CDDADivAcc;
			if(cdda.CDDAReadPos == 588)
			{
				if(read_sec >= read_sec_end || (cdda.CDDAStatus == CDDASTATUS_SCANNING && read_sec == cdda.scan_sec_end))
				{
					switch(cdda.PlayMode)
					{
						case PLAYMODE_SILENT:
						case PLAYMODE_NORMAL:
							cdda.CDDAStatus = CDDASTATUS_STOPPED;
						break;
						case PLAYMODE_INTERRUPT:
							cdda.CDDAStatus = CDDASTATUS_STOPPED;
							CDIRQCallback(SCSICD_IRQ_DATA_TRANSFER_DONE);
						break;
						case PLAYMODE_LOOP:
							read_sec = read_sec_start;
						break;
					}

					// If CDDA playback is stopped, break out of our while(CDDADiv ...) loop and don't play any more sound!
					if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
						break;
				}

				// Don't play past the user area of the disc.
				if(read_sec >= toc.tracks[100].lba)
				{
					cdda.CDDAStatus = CDDASTATUS_STOPPED;
					break;
				}
				if(TrayOpen)
				{
					cdda.CDDAStatus = CDDASTATUS_STOPPED;
					break;
				}

				cdda.CDDAReadPos = 0;
				if(PCFXSelWait) PCFXSelOK = 1;	/* the drive looks at the bus once per sector */

				uint8 tmpbuf[2352 + 96];

				CDIF_ReadRawSector_C(Cur_CDIF, tmpbuf, read_sec);	//, read_sec_end, read_sec_start);
				if(PCFX_ShouldEmulateSeek())
					pcfx_head_pos = read_sec;

				for(int i = 0; i < 588 * 2; i++)
					cdda.CDDASectorBuffer[i] = MDFN_de16lsb(&tmpbuf[i * 2]);

				memcpy(cd.SubPWBuf, tmpbuf + 2352, 96);
			 
				GenSubQFromSubPW();

				if(cdda.CDDAStatus == CDDASTATUS_SCANNING)
				{
					int64 tmp_read_sec = read_sec;

					if(cdda.ScanMode & 1)
					{
						tmp_read_sec -= 24;
						if(tmp_read_sec < cdda.scan_sec_end)
							tmp_read_sec = cdda.scan_sec_end;
					}
					else
					{
						tmp_read_sec += 24;
						if(tmp_read_sec > cdda.scan_sec_end)
							tmp_read_sec = cdda.scan_sec_end;
					}
					read_sec = tmp_read_sec;
				}
				else
					read_sec++;

			} // End    if(CDDAReadPos == 588)

			// If the last valid sub-Q data decoded indicate that the corresponding sector is a data sector, don't output the
			// current sector as audio.
			sample[0] = sample[1] = 0;

			if(!(cd.SubQBuf_Last[0] & 0x40) && cdda.PlayMode != PLAYMODE_SILENT)
			{
				sample[0] += (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + cdda.OutPortChSelectCache[0]] * cdda.OutPortVolumeCache[0]) >> 16;
				sample[1] += (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + cdda.OutPortChSelectCache[1]] * cdda.OutPortVolumeCache[1]) >> 16;
			}

			uint32 synthtime = ((system_timestamp + (cdda.CDDADiv >> 16))) / cdda.CDDATimeDiv;
			if(!(cdda.CDDAReadPos % 6))
			{
				int subindex = cdda.CDDAReadPos / 6 - 2;

				if(subindex >= 0)
					CDStuffSubchannels(cd.SubPWBuf[subindex], subindex);
				else // The system-specific emulation code should handle what value the sync bytes are.
					CDStuffSubchannels(0x00, subindex);
			}

			if(cdda_mixer)
				PCFX_RawAudio_AddDelta(cdda_mixer, synthtime, scale_cdda_delta(sample[0] - cdda.last_sample[0]), scale_cdda_delta(sample[1] - cdda.last_sample[1]));

			cdda.last_sample[0] = sample[0];
			cdda.last_sample[1] = sample[1];
			cdda.CDDAReadPos++;
		}

		/* The Blip buffer path masked this by its DC blocker, but a direct
		   mixer must explicitly return CD-DA to zero when playback stops;
		   otherwise the last sector sample becomes a permanent DC level until
		   the next playback command. */
		if(cdda.CDDAStatus == CDDASTATUS_STOPPED && (cdda.last_sample[0] || cdda.last_sample[1]))
		{
			uint32 synthtime = system_timestamp / cdda.CDDATimeDiv;
			if(cdda_mixer)
				PCFX_RawAudio_AddDelta(cdda_mixer, synthtime, scale_cdda_delta(-cdda.last_sample[0]), scale_cdda_delta(-cdda.last_sample[1]));
			cdda.last_sample[0] = 0;
			cdda.last_sample[1] = 0;
		}
	}
}



static inline void RunCDRead(int32 run_time)
{
	if(CDReadTimer > 0)
	{
		CDReadTimer -= run_time;
		if(CDReadTimer <= 0)
		{
			if(SCSI_FIFO_CanWrite(din) < 2352)	// +96 if we find out the PC-FX can read subchannel data along with raw data too. ;)
			{
				CDXFERDBG("FIFO full (in_count=%u): sector delivery delayed a full sector period\n",
				          (unsigned)din->in_count);
				CDReadTimer += (uint64) 1 * 2048 * System_Clock / CD_DATA_TRANSFER_RATE;
				//CDReadTimer += (uint64) 1 * 128 * System_Clock / CD_DATA_TRANSFER_RATE;
				if(CDReadTimer <= 0) CDReadTimer = 1;	// see the catch-up note at the sector-delivery site below
			}
			else
			{
				uint8 tmp_read_buf[2352 + 96];

				/* KING CPU-PIO read-failure model: the FIRST sector of a
				 * command always delivers normally (below) -- that's what lets
				 * the CPU reveal the transfer method by reading the SCSI data
				 * register itself (king.c's KING_Read16 case 0x00), which a
				 * KING real-DMA pump never does. Only once a transfer is
				 * already under way (CurrentPhase == PHASE_DATA_IN) do we ask
				 * whether to fail the *next* sector -- at this exact point the
				 * FIFO is drained and REQ is deasserted, so the driver is
				 * between sectors in its wait-for-REQ/phase-poll loop, not
				 * mid-byte-handshake (failing there would desync its ACK
				 * bookkeeping).
				 *
				 * The failure is a silent DISCONNECT that poisons the bus,
				 * not CHECK CONDITION: hardware's failed reads die in
				 * milliseconds with retries/sense/seek all equally dead
				 * until a full SCSI reset (probe 027 fld=0 / rty=fails*7;
				 * the real-hw video's bar ticks ~30 ms apart then blinks).
				 * A CHECK CONDITION here instead sends libpcfx into its
				 * REQUEST-SENSE + SEEK-reposition retry mill -- ~seconds of
				 * emulated seek time per failed read, nothing like the
				 * measured timeline.  See KING_PIOTransferShouldFail() /
				 * KING_PIOWedgeBus() in king.c. */
				if(CurrentPhase == PHASE_DATA_IN && KING_PIOTransferShouldFail())
				{
					CDXFERDBG("PIO-erratum wedge: lba=%u (mid-transfer, hot timer)\n", read_sec);
					KING_PIOWedgeBus();
					PIOWedgeDropToBusFree();
				}
				else if(TrayOpen)
				{
					SCSI_FIFO_Flush(din);
					cd.data_transfer_done = false;
					CommandCCError(SENSEKEY_NOT_READY, NSE_TRAY_OPEN);
				}
				else if(!Cur_CDIF)
				{
					CommandCCError(SENSEKEY_NOT_READY, NSE_NO_DISC);
				}
				else if(SectorAddr >= toc.tracks[100].lba)
				{
					CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
				}
				else if(!CDIF_ReadRawSector_C(Cur_CDIF, tmp_read_buf, SectorAddr))	//, SectorAddr + SectorCount))
				{
					cd.data_transfer_done = false;
					CommandCCError(SENSEKEY_ILLEGAL_REQUEST);
				}
				else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
				        !(toc.tracks[TOC_FindTrackByLBA(&toc, SectorAddr)].control & 0x4))
				{
					/* A READ may not run from a data track into an audio track. */
					SCSI_FIFO_Flush(din);
					cd.data_transfer_done = false;
					PCFXCDTRACE("LBA %u: READ reached an audio track", SectorAddr);
					CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK);
				}
				else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXEccWindowMode2(tmp_read_buf))
				{
					/* Measured: a Mode 2 sector read through a 2048/2056-byte (error correcting) window is
					 * retried for ~4.5 s and then reported as DATA FIELD UNCORRECT. */
					PCFXCDTRACE("LBA %u: Mode 2 sector through a %u-byte error-correcting window: retrying", SectorAddr,
					            PCFXSectorBytes);
					SCSI_FIFO_Flush(din);
					cd.data_transfer_done = false;
					CDReadTimer = 0;
					PCFX_DeferCC(270.0f * PCFX_FIELD_MS, SENSEKEY_MEDIUM_ERROR, 0x11, 0x00);
				}
				else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
				        !PCFXJudgeSector(tmp_read_buf, SectorAddr))
				{
					/* PCFXJudgeSector() already raised CHECK CONDITION. */
					SCSI_FIFO_Flush(din);
					cd.data_transfer_done = false;
				}
				else if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD ? ValidateRawDataSector(tmp_read_buf) : true)
				{
					memcpy(cd.SubPWBuf, tmp_read_buf + 2352, 96);

                    const uint8 *payload = NULL;
                    unsigned payload_off = 0, payload_size = 0;
                    if(WhichSystem != SCSICD_PCFX)
                    {
                        payload_off = (tmp_read_buf[15] == 2) ? 24 : 16;
                        payload_size = 2048;
                    }
                    else if(PCFXLegacyCD && PCFXMode.scsi2 && PCFXSectorBytes == 2352)
                    {
                        payload_off = 0;
                        payload_size = 2352;
                    }
                    else if(!PCFXModeView(&PCFXMode, &payload_off, &payload_size))
                    {
                        SCSI_FIFO_Flush(din);
                        cd.data_transfer_done = false;
                        CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
                        return;
                    }
                    payload = tmp_read_buf + payload_off;
                    SCSI_FIFO_Write(din, payload, payload_size);

					GenSubQFromSubPW();

					CDIRQCallback(SCSICD_IRQ_DATA_TRANSFER_READY);

					if(PCFX_ShouldEmulateSeek())
						pcfx_head_pos = SectorAddr;
					PCFXIdleClocks = 0;
					SectorAddr++;
					SectorCount--;

					if(CurrentPhase != PHASE_DATA_IN)
						ChangePhase(PHASE_DATA_IN);

					if(SectorCount)
					{
						cd.data_transfer_done = false;
						if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD)
							CDReadTimer += (int32)((uint64) 1 * 2048 * System_Clock / CD_DATA_TRANSFER_RATE);
						else if(--PCFXBufferedLeft > 0)
							CDReadTimer += PCFX_SectorClocks() / PCFX_BUFFER_SECTOR_DIV;
						else
							CDReadTimer += PCFX_SpinSectorClocks();
						/* Catch-up: this routine only runs while CDReadTimer > 0 and SCSICD_Run() is called when the CPU
						 * touches the drive.  If the CPU went a long time without doing so (a 700-word KRAM copy, the
						 * header parse) the timer was overshot by more than one sector period, so the sum above is still
						 * <= 0 and the pump would never run again: the drive sat in DATA IN with REQ low, with 26 sectors
						 * still to deliver, forever (DIAG9 PLAY, emulator only).  Deliver the next sector at once instead. */
						if(CDReadTimer <= 0) CDReadTimer = 1;
					}
					else
					{
						cd.data_transfer_done = true;
						if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
						{
							PCFXRAValid = true;
							PCFXRAStart = SectorAddr;
							PCFXRATime = monotonic_timestamp;
						}
					}
				}
			}// end else to if(!Cur_CDIF->ReadSector
		}
	}
}


uint32 SCSICD_Run(scsicd_timestamp_t system_timestamp)
{
	int32 run_time = system_timestamp - lastts;

	monotonic_timestamp += run_time;

	lastts = system_timestamp;

	RunPCFXDelayedStatus(run_time);
	RunPCFXLatency(run_time);
	RunCDRead(run_time);
	RunCDDA(system_timestamp, run_time);

	bool ResetNeeded = false;

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		/* RESET HOLD TIME: the drive resets once RST has been true for 25 us, not on a shorter glitch. */
		if(RST_signal || cd.last_RST_signal)
		{
			if(RST_signal && !cd.last_RST_signal)
			{
				PCFXRstHeld = 0;	/* asserted since the previous run: KING runs us 1 clock after the write */
				PCFXRstDone = false;
			}
			else if(PCFXRstHeld < 0x40000000)
				PCFXRstHeld += run_time;

			if(!PCFXRstDone && PCFXRstHeld >= PCFXRstHoldClocks())
			{
				PCFXRstDone = true;
				ResetNeeded = true;
			}
			else if(!RST_signal && !PCFXRstDone)
				PCFXCDTRACE("RST pulse of %d clocks ignored (shorter than the RESET HOLD TIME)", (int)PCFXRstHeld);
		}
	}
	else if(RST_signal && !cd.last_RST_signal)
		ResetNeeded = true;

	cd.last_RST_signal = RST_signal;

	if(ResetNeeded)
	{
		VirtualReset();
	}
	else if(CurrentPhase == PHASE_BUS_FREE)
	{
		if(!SEL_signal)
			PCFXSelWait = PCFXSelOK = 0;
		else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXSelTick() && !PCFXSelOK &&
		        (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING))
			PCFXSelWait = 1;
		else
		{
			PCFXSelWait = PCFXSelOK = 0;
			ChangePhase(PHASE_COMMAND);
		}
	}
	else if(ATN_signal && !REQ_signal && !ACK_signal)
	{
		ChangePhase(PHASE_MESSAGE_OUT);
	}
	else 
	{
		switch(CurrentPhase)
		{
		  case PHASE_COMMAND:
			if(REQ_signal && ACK_signal)	// Data bus is valid nowww
			{
			 cd.command_buffer[cd.command_buffer_pos++] = cd_bus.DB;
			 SetREQ(false);
			}

			if(!REQ_signal && !ACK_signal && cd.command_buffer_pos)	// Received at least one byte, what should we do?
			{
			 if(cd.command_buffer_pos == RequiredCDBLen[cd.command_buffer[0] >> 4])
			 {
			  const SCSICH *cmd_info_ptr;

			   cmd_info_ptr = PCFXCommandDefs;
			  while(cmd_info_ptr->pretty_name && cmd_info_ptr->cmd != cd.command_buffer[0])
			   cmd_info_ptr++;

			  if(cmd_info_ptr->pretty_name == NULL)	// Command not found!
			  {
			   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_COMMAND);
			   cd.command_buffer_pos = 0;
			  }
			  else if(KING_PIOBusWedgedNow())
			  {
			   /* KING CPU-PIO read-failure model: the bus is poisoned (a
			    * CPU-PIO read under a hot timer IRQ failed earlier -- see
			    * king.c).  Selection and the CDB handshake still work, but
			    * the command then dies with a silent disconnect, so the
			    * driver's whole recovery arsenal (retry READs, REQUEST
			    * SENSE, SEEK repositioning) fails as instantly as probe 027
			    * measured on hardware.  Only RST clears this. */
			   PIOWedgeDropToBusFree();
			   cd.command_buffer_pos = 0;
			  }
			  else
			  {
			   if(TrayOpen && (cmd_info_ptr->flags & SCF_REQUIRES_MEDIUM))
			   {
			CommandCCError(SENSEKEY_NOT_READY, NSE_TRAY_OPEN);
			   }
			   else if(!Cur_CDIF && (cmd_info_ptr->flags & SCF_REQUIRES_MEDIUM))
			   {
			CommandCCError(SENSEKEY_NOT_READY, NSE_NO_DISC);
			   }
			   else if(cd.DiscChanged && (cmd_info_ptr->flags & SCF_REQUIRES_MEDIUM))
			   {
			CommandCCError(SENSEKEY_UNIT_ATTENTION, NSE_DISC_CHANGED);
			cd.DiscChanged = false;
			   }
			   else
			   {
			bool prev_ps = (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING);

				if(PCFXCDTrace)
				{
					fprintf(stderr, "[CD] f%lld cdb:", (long long)(monotonic_timestamp / 358995));
					for(int q = 0; q < 12; q++) fprintf(stderr, " %02x", cd.command_buffer[q]);
					fprintf(stderr, "  (%s)\n", cmd_info_ptr->pretty_name);
				}
				if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && cd.command_buffer[0] != 0x12 && cd.command_buffer[0] != 0x03)
				{
					/* Real firmware latency (see the measurements note above): the target stays in COMMAND
					 * phase, REQ low, until it has decided what to do with the CDB. */
					memcpy(PCFXCmdCdb, cd.command_buffer, sizeof(PCFXCmdCdb));
					PCFXCmdFunc = cmd_info_ptr->func;
					PCFXCmdFlags = cmd_info_ptr->flags;
					{
						const uint8 op = cd.command_buffer[0];
						const bool rd = op == 0x08 || op == 0x28 || op == 0xA8;
						PCFXCmdTimer = PCFX_MSToClocks((rd ? (PCFX_CDR() ? PCFX_READ_LATENCY_FIELDS : 0.0f) : PCFXLatencyFields()) * PCFX_FIELD_MS);
					}
					if(PCFXCmdTimer < 1)
						PCFXCmdTimer = 1;	/* zero latency: run on the next scheduler step */
				}
				else
				{
					cmd_info_ptr->func(cd.command_buffer);
				}

			bool new_ps = (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING);

			// A bit kludgey, but ehhhh.
			if(!prev_ps && new_ps)
			{
			 memset(cdda.sr, 0, sizeof(cdda.sr));
			 memset(cdda.DeemphState, 0, sizeof(cdda.DeemphState));
			}
			   }
			   cd.command_buffer_pos = 0;
			  }
			 } // end if(cd.command_buffer_pos == RequiredCDBLen[cd.command_buffer[0] >> 4])
			 else			// Otherwise, get more data for the command!
			  SetREQ(true);
			}
			break;

		  case PHASE_DATA_OUT:
			if(REQ_signal && ACK_signal)	// Data bus is valid nowww
			{
			 cd.data_out[cd.data_out_pos++] = cd_bus.DB;
			 SetREQ(false);
			}
			else if(!REQ_signal && !ACK_signal && cd.data_out_pos)
			{
			 if(cd.data_out_pos == cd.data_out_size)
			 {
			  cd.data_out_pos = 0;

			  if(cd.command_buffer[0] == 0x15)
			FinishMODESELECT6(cd.data_out, cd.data_out_size);
			  else	// Error out here?  It shouldn't be reached:
			   SendStatusAndMessage(STATUS_GOOD, 0x00);
			 }
			 else
			  SetREQ(true);
			}
			break;

		  
			case PHASE_MESSAGE_OUT:
			if(REQ_signal && ACK_signal)
			{
				SetREQ(false);

				// ABORT message is 0x06, but the code isn't set up to be able to recover from a MESSAGE OUT phase back to the previous phase, so we treat any message as an ABORT.
				// Real tests are needed on the PC-FX to determine its behavior.
				//  (Previously, ATN emulation was a bit broken, which resulted in the wrong data on the data bus in this code path in at least "Battle Heat", but it's fixed now and 0x06 is on the data bus).
				SCSI_FIFO_Flush(din);
				cd.data_out_pos = cd.data_out_size = 0;
				SectorCount = 0;

				CDReadTimer = 0;
				PCFX_ClearSeekDelay();
				cdda.CDDAStatus = CDDASTATUS_STOPPED;
				ChangePhase(PHASE_BUS_FREE);
			}
			break;


		  case PHASE_STATUS:
			if(PCFXReqWait == 0 && !REQ_signal && !ACK_signal && !cd.status_sent)
			{
			 PCFXReqWait = -1;			/* the status byte's delay has passed */
			 SetREQ(true);
			}
			if(REQ_signal && ACK_signal)
			{
			 SetREQ(false);
			 cd.status_sent = true;
			}

			if(!REQ_signal && !ACK_signal && cd.status_sent)
			{
			 // Status sent, so get ready to send the message!
			 cd.status_sent = false;
			 cd_bus.DB = cd.message_pending;

			 ChangePhase(PHASE_MESSAGE_IN);
			}
			break;

		  case PHASE_DATA_IN:
			if(!REQ_signal && !ACK_signal)
			{
			 //puts("REQ and ACK false");
			  if(din->in_count == 0)	// aaand we're done!
			 {
			  CDIRQCallback(0x8000 | SCSICD_IRQ_DATA_TRANSFER_READY);

			  if(cd.data_transfer_done)
			  {
			   if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			   {
			    if(PCFXStatusPhaseTimer < 0)
			    {
			     const int32 total = PCFXStatusReqClocks();
			     if(total > 0)
			     {
			      const int32 setup = PCFXStatusPhaseToReqClocks(total);
			      const int32 hold = total - setup;
			      if(hold > 0)
			      {
			       /* Real drive stays in DATA IN (REQ=0) until the MCU polls DMA completion
			        * and writes ($900B)=$5E, then asserts REQ ~70 us later. */
			       PCFXStatusPhaseTimer = hold;
			       PCFXStatusReqPending = setup;
			       break;
			      }
			      PCFXReqWait = setup;
			     }
			     else
			      PCFXReqWait = -1;
			    }
			    else if(PCFXStatusPhaseTimer > 0)
			     break;
			    else
			    {
			     PCFXStatusPhaseTimer = -1;
			     PCFXReqWait = PCFXStatusReqPending > 0 ? PCFXStatusReqPending : -1;
			     PCFXStatusReqPending = 0;
			    }
			   }
			   SendStatusAndMessage(STATUS_GOOD, 0x00);
			   cd.data_transfer_done = false;
			   CDIRQCallback(SCSICD_IRQ_DATA_TRANSFER_DONE);
			  }
			 }
			 else
			 {
			  if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXReqWait < 0)
			   PCFXReqWait = PCFXReqDelayClocks(cd.command_buffer[0]);
			 }
			 if(din->in_count && !REQ_signal && !ACK_signal && PCFXReqWait <= 0)
			 {
			  PCFXReqWait = -1;
			  cd_bus.DB = SCSI_FIFO_ReadByte(din);
			  SetREQ(true);
			 }
			}
			if(REQ_signal && ACK_signal)
			{
			 //puts("REQ and ACK true");
			 SetREQ(false);
			}
			break;

		  case PHASE_MESSAGE_IN:
		   if(REQ_signal && ACK_signal)
		   {
			SetREQ(false);
			cd.message_sent = true;
		   }

		   if(!REQ_signal && !ACK_signal && cd.message_sent)
		   {
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			{
			 if(PCFXBsyHoldTimer < 0)
			 {
			  const int32 w = PCFXBsyFreeClocks();
			  if(w > 0) { PCFXBsyHoldTimer = w; break; }
			 }
			 else if(PCFXBsyHoldTimer > 0)
			  break;
			}
			PCFXBsyHoldTimer = -1;
			cd.message_sent = false;
			ChangePhase(PHASE_BUS_FREE);
		   }
		   break;
		}
	}
	int32 next_time = 0x7fffffff;

	if(CDReadTimer > 0 && CDReadTimer < next_time)
		next_time = CDReadTimer;

	if(PCFXSeekTimer > 0 && PCFXSeekTimer < next_time)
		next_time = PCFXSeekTimer;

	if(PCFXCmdTimer > 0 && PCFXCmdTimer < next_time)
		next_time = PCFXCmdTimer;

	if(PCFXReqWait > 0 && PCFXReqWait < next_time)
		next_time = PCFXReqWait;

	if(PCFXStatusPhaseTimer > 0 && PCFXStatusPhaseTimer < next_time)
		next_time = PCFXStatusPhaseTimer;

	if(PCFXBsyHoldTimer > 0 && PCFXBsyHoldTimer < next_time)
		next_time = PCFXBsyHoldTimer;

	if(PCFXDeferCCTimer > 0 && PCFXDeferCCTimer < next_time)
		next_time = PCFXDeferCCTimer;

	if(PCFXAudioDelay > 0 && PCFXAudioDelay < next_time)
		next_time = PCFXAudioDelay;

	if(RST_signal && !PCFXRstDone && WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		const int32 rst_left = PCFXRstHoldClocks() - PCFXRstHeld;
		const int32 w = (rst_left > 0) ? rst_left : 1;
		if(w < next_time)
			next_time = w;
	}

	if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
	{
		int32 cdda_div_sexytime = (cdda.CDDADiv + (cdda.CDDADivAcc) + ((1 << 20) - 1)) >> 20;
		//int32 cdda_div_sexytime = (cdda.CDDADiv + (cdda.CDDADivAcc * (cdda.OversamplePos & 1)) + ((1 << 20) - 1)) >> 20;
		if(cdda_div_sexytime > 0 && cdda_div_sexytime < next_time)
		next_time = cdda_div_sexytime;
	}
	return(next_time);
}


void SCSICD_SetTransferRate(uint32 TransferRate)
{
	CD_DATA_TRANSFER_RATE = TransferRate;
}

void SCSICD_Close(void)
{
	if(din)
	{
		SCSI_FIFO_Destroy(din);
		din = NULL;
	}
}

void SCSICD_Init(int type, int cdda_time_div, PCFX_RawAudioMixer *audio_mixer, uint32 TransferRate, uint32 SystemClock, void (*IRQFunc)(int), void (*SSCFunc)(uint8, int))
{
	Cur_CDIF = NULL;
	TrayOpen = true;

	{
		const char *e = getenv("PCFXEMU_CD_LEGACY");
		PCFXLegacyCD = e && *e && *e != '0';
		e = getenv("PCFXEMU_CD_TRACE");
		PCFXCDTrace = e && *e && *e != '0';
	}

	//assert(SystemClock < 30000000);	// 30 million, sanity check.

	monotonic_timestamp = 0;
	lastts = 0;

	din = SCSI_FIFO_Create(65536);
	WhichSystem = type;

	cdda.CDDATimeDiv = cdda_time_div;
 
	for(uint8_t i = 0; i < 2; i++)
		cdda.CDDAVolume[i] = 65536; //1.0;

	FixOPV();

	cdda_mixer = audio_mixer;

	CD_DATA_TRANSFER_RATE = TransferRate;
	System_Clock = SystemClock;
	CDIRQCallback = IRQFunc;
	CDStuffSubchannels = SSCFunc;
}

void SCSICD_SetCDDAVolume(float left, float right)
{
	cdda.CDDAVolume[0] = 65536 * left;
	cdda.CDDAVolume[1] = 65536 * right;

	for(uint_fast8_t i = 0; i < 2; i++)
	{
		if(cdda.CDDAVolume[i] > 65536)
		{
			cdda.CDDAVolume[i] = 65536;
		}
	}

	FixOPV();
}

int SCSICD_StateAction(StateMem* sm, const unsigned load, const bool data_only, const char *sname)
{
	SFORMAT StateRegs[] = 
	{
	  SFVARN(cd_bus.DB, "DB"),
	  SFVARN(cd_bus.signals, "Signals"),
	  SFVAR(CurrentPhase),
      SFVAR(PCFXSectorBytes),

	  //SFVARN(cd_bus.BSY, "BSY"),
	  //SFVARN(cd_bus.MSG, "MSG"),
	  //SFVARN(cd_bus.CD, "CD"),
	  //SFVARN(cd_bus.REQ, "REQ"),
	  //SFVARN(cd_bus.IO, "IO"),
	  //SFVARN(cd_bus.kingACK, "kingACK"),
	  //SFVARN(cd_bus.kingRST, "kingRST"),
	  //SFVARN(cd_bus.kingSEL, "kingSEL"),
	  //SFVARN(cd_bus.kingATN, "kingATN"),

	  SFVARN(cd.last_RST_signal, "last_RST"),
	  SFVARN(cd.message_pending, "message_pending"),
	  SFVARN(cd.status_sent, "status_sent"),
	  SFVARN(cd.message_sent, "message_sent"),
	  SFVARN(cd.key_pending, "key_pending"),
	  SFVARN(cd.asc_pending, "asc_pending"),
	  SFVARN(cd.ascq_pending, "ascq_pending"),
	  SFVARN(cd.fru_pending, "fru_pending"),

	  SFARRAYN(cd.command_buffer, 256, "command_buffer"),
	  SFVARN(cd.command_buffer_pos, "command_buffer_pos"),
	  SFVARN(cd.command_size_left, "command_size_left"),

	  // Don't save the FIFO's write position, it will be reconstructed from read_pos and in_count
	  SFARRAYN(din->data, din->size, "din_fifo"),
	  SFVARN(din->read_pos, "din_read_pos"),
	  SFVARN(din->in_count, "din_in_count"),
	  SFVARN(cd.data_transfer_done, "data_transfer_done"),

	  SFARRAYN(cd.data_out, 8192, "data_out"),
	  SFVARN(cd.data_out_pos, "data_out_pos"),
	  SFVARN(cd.data_out_size, "data_out_size"),

	  SFVARN(TrayOpen, "TrayOpen"),
	  SFVARN(cd.DiscChanged, "DiscChanged"),

	  SFVAR(cdda.PlayMode),
	  SFARRAY16(cdda.CDDASectorBuffer, 1176),
	  SFVAR(cdda.CDDAReadPos),
	  SFVAR(cdda.CDDAStatus),
	  SFVAR(cdda.CDDADiv),
	  SFVAR(read_sec_start),
	  SFVAR(read_sec),
	  SFVAR(read_sec_end),

	  SFVAR(CDReadTimer),
	  SFVAR(pcfx_head_pos),
	  SFVAR(PCFXSeekTimer),
	  SFVAR(PCFXSpinStart),
	  SFVAR(PCFXReqWait),
	  SFVAR(PCFXSelWait),
	  SFVAR(PCFXSelOK),
	  SFVAR(PCFXRAStart),
	  SFVAR(PCFXRATime),
	  SFVAR(PCFXRAValid),
	  SFVAR(PCFXBufferedLeft),
	  SFVAR(PCFXAudioDelay),
	  SFVAR(PCFXSeekTarget),
	  SFVAR(PCFXDelayedStatus),
	  SFVAR(PCFXDelayedMessage),
	  SFVAR(PCFXHasDelayedStatus),
	  SFVAR(PCFXHasPendingHeadPos),
	  SFVAR(SectorAddr),
	  SFVAR(SectorCount),

	  SFVAR(cdda.ScanMode),
	  SFVAR(cdda.scan_sec_end),

	  SFARRAYN(&cd.SubQBuf[0][0], sizeof(cd.SubQBuf), "SubQBufs"),
	  SFARRAYN(cd.SubQBuf_Last, sizeof(cd.SubQBuf_Last), "SubQBufLast"),
	  SFARRAYN(cd.SubPWBuf, sizeof(cd.SubPWBuf), "SubPWBuf"),

	  SFVAR(monotonic_timestamp),
	  SFVAR(pce_lastsapsp_timestamp),

	  SFEND
	};

	int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, sname, 0);

	{
		SFORMAT ModeRegs[] =
		{
			SFVARN(PCFXMode.xa, "pfx_xa"),
			SFVARN(PCFXMode.sh, "pfx_sh"),
			SFVARN(PCFXMode.ec, "pfx_ec"),
			SFVARN(PCFXMode.ej, "pfx_ej"),
			SFVARN(PCFXMode.retry, "pfx_retry"),
			SFVARN(PCFXMode.scsi2, "pfx_scsi2"),
			SFVARN(PCFXMode.density, "pfx_density"),
			SFVARN(PCFXMode.block_len, "pfx_blocklen"),
			SFEND
		};
		char mname[64];
		snprintf(mname, sizeof(mname), "%s_MODE", sname);
		/* Optional: savestates from before the drive-mode model lack it. */
		MDFNSS_StateAction(sm, load, data_only, ModeRegs, mname, true);
		if(load)
			PCFXModeRefresh();
	}

	{
		SFORMAT LatRegs[] =
		{
			SFVARN(PCFXCmdTimer, "pfx_cmdt"),
			SFARRAYN(PCFXCmdCdb, sizeof(PCFXCmdCdb), "pfx_cdb"),
			SFVARN(PCFXDeferCCTimer, "pfx_dcct"),
			SFVARN(PCFXDeferKey, "pfx_dkey"),
			SFVARN(PCFXDeferAsc, "pfx_dasc"),
			SFVARN(PCFXDeferAscq, "pfx_dascq"),
			SFVARN(PCFXUnitAttention, "pfx_ua"),
			SFVARN(PCFXInitTimer, "pfx_initt"),
			SFVARN(PCFXIdleClocks, "pfx_idle"),
			SFVARN(PCFXEccStalled, "pfx_eccs"),
			SFVARN(PCFXBsyHoldTimer, "pfx_bsyh"),
			SFVARN(PCFXRstHeld, "pfx_rsth"),
			SFVARN(PCFXRstDone, "pfx_rstd"),
			SFVARN(PCFXStatusReqSeed, "pfx_srseed"),
			SFVARN(PCFXStatusPhaseTimer, "pfx_stph"),
			SFVARN(PCFXStatusReqPending, "pfx_streqp"),
			SFEND
		};
		char lname[64];
		snprintf(lname, sizeof(lname), "%s_LAT", sname);
		if(load)
		{
			/* Clear transient/reset-model state first so older savestates lacking this
			 * optional section do not inherit boot-time PCFXUnitAttention/PCFXInitTimer. */
			PCFXBsyHoldTimer = -1;
			PCFXStatusReqSeed = 0x2545F491u;
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			PCFXCmdTimer = 0;
			PCFXCmdFunc = NULL;
			PCFXCmdFlags = 0;
			memset(PCFXCmdCdb, 0, sizeof(PCFXCmdCdb));
			PCFXDeferCCTimer = 0;
			PCFXDeferKey = PCFXDeferAsc = PCFXDeferAscq = 0;
			PCFXUnitAttention = false;
			PCFXInitTimer = 0;
			PCFXEccStalled = false;
			/* older states reset on the RST edge: an RST already held there has done its reset */
			PCFXRstHeld = 0;
			PCFXRstDone = true;
		}
		MDFNSS_StateAction(sm, load, data_only, LatRegs, lname, true);
		if(load && PCFXCmdTimer > 0)
		{
			const SCSICH *p = PCFXCommandDefs;
			while(p->pretty_name && p->cmd != PCFXCmdCdb[0])
				p++;
			if(p->pretty_name)
			{
				PCFXCmdFunc = p->func;
				PCFXCmdFlags = p->flags;
			}
			else
				PCFXCmdTimer = 0;
		}
	}

	if(load)
	{
		din->in_count &= din->size - 1;
		din->read_pos &= din->size - 1;
		din->write_pos = (din->read_pos + din->in_count) & (din->size - 1);
	}

	return (ret);
}


/* Debug: PCFXEMU_KING_TRACE=1 dumps this at exit (see king.c ktr_dump). */
void SCSICD_DebugDump(void)
{
 fprintf(stderr, "[SCSICD] phase %u REQ %d ACK %d BSY %d CDReadTimer %d SectorCount %u SectorAddr %u fifo_in %u done %d\n",
         CurrentPhase, (int)REQ_signal, (int)ACK_signal, (int)BSY_signal, (int)CDReadTimer, (unsigned)SectorCount,
         (unsigned)SectorAddr, (unsigned)din->in_count, (int)cd.data_transfer_done);
}
