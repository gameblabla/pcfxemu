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

#include "../pcfx/pcfx_env.h"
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
static uint16 PCFXCustomOffset;		/* Page 28h custom sector offset (0..2352) */
static uint16 PCFXCustomLength;		/* Page 28h custom transfer length (0..2352) */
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
	if(density == 0x82)
		return len == 2352;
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
			case 2352: *offset = 0;  break;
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
				*offset = 16; *length = 2048;	/* default / Mode 1; EJ=01 dynamically switches Mode 2 -> 2336 per-sector */
			}
			else if(m->sh)
			{
				*offset = 24; *length = 2048;	/* subheader skipped: Form 1 user data (EJ=01 switches Form 2 -> 2324) */
			}
			else
			{
				*offset = 16; *length = 2056;	/* subheader + Form 1 user data (EJ=01 switches Form 2 -> 2332) */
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

/* Per-sector window calculation (firmware $5DF8-$5E7D): handles Page 28h custom offset/length
 * and PF=0 EJ=01 dynamic Mode 1/Mode 2 & XA Form 1/Form 2 sizing. */
static bool PCFXSectorView(const PCFXReadMode *m, const uint8 *raw, unsigned *offset, unsigned *length)
{
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXCustomLength > 0)
	{
		*offset = PCFXCustomOffset;
		*length = PCFXCustomLength;
		return true;
	}
	if(!m->scsi2 && (m->ej & 3) == 1 && raw)
	{
		if(m->xa)
		{
			const bool form2 = (raw[15] == 2) && ((raw[18] & 0x20) != 0);
			if(form2)
			{
				*offset = m->sh ? 24 : 16;
				*length = m->sh ? 2324 : 2332;
				return true;
			}
		}
		else if(raw[15] == 2)
		{
			*offset = 16;
			*length = 2336;
			return true;
		}
	}
	return PCFXModeView(m, offset, length);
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
	/* Firmware $4122-$412C, $4153-$415D: both CD-ROM XA (20h) and CD-i (10h) select XA defaults. */
	if(disc_type == 0x20 || disc_type == 0x10)
	{
		PCFXMode.xa = 1;
		PCFXMode.sh = 1;
		PCFXMode.ej = 1;
	}
	PCFXCustomOffset = 0;
	PCFXCustomLength = 0;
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
 const bool rising = (set && !REQ_signal);

 SetIOP(SCSICD_REQ_mask, set);

 if(rising)
  CDIRQCallback(SCSICD_IRQ_MAGICAL_REQ);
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
	bool sense_valid;
	uint32 sense_info;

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
	PLAYMODE_MONO_LEFT,
	PLAYMODE_MONO_RIGHT,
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
	uint8 PauseType;	/* 1 = Still (DAh/4Bh), 2 = Pause (D8h) */
	bool AudioCompleted;	/* 42h reports 0x13 once after play completes, then 0x15 */
	int32 CDDADiv;
	int CDDATimeDiv;

	int16 sr[2];

	uint8 OutPortChSelect[2];
	uint32 OutPortChSelectCache[2];
	int32 OutPortVolumeCache[2];

	float DeemphState[2][2];
} cdda_t;

extern scsicd_t cd;

void MakeSense(uint8 * target, uint8 key, uint8 asc, uint8 ascq, uint8 fru)
{
	memset(target, 0, 18);

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		target[0] = cd.sense_valid ? 0xF0 : 0x70;
		target[2] = key;
		if(cd.sense_valid)
			MDFN_en32msb(&target[3], cd.sense_info);
		target[7] = 0x0A;
		target[8] = 0x10;		// DeviceID (2) << 3
		target[9] = asc;		// NEC sub-error code mirror
		target[12] = asc;		// Additional Sense Code
		target[13] = 0x00;		// Firmware always zeroes ASCQ & FRU ($4304-$430A)
		target[14] = 0x00;
	}
	else
	{
		target[0] = 0x70;		// Current errors and sense data is not SCSI compliant
		target[2] = key;
		target[7] = 0x0A;
		target[12] = asc;		// Additional Sense Code
		target[13] = ascq;		// Additional Sense Code Qualifier
		target[14] = fru;		// Field Replaceable Unit code
	}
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
static int32 PCFXSelTimer;		/* selection of an idle drive: clocks until it answers (0: not selected, -1: answers now) */
static bool PCFXSelTick(void)
{
	static int v = -1;
	if(v < 0) v = pcfx_env.cd_sel_tick;
	return v != 0;
}
static uint32 PCFXRAStart;		/* read-ahead: the first sector after the last read, ... */
static int64 PCFXRATime;		/* ... when the drive started reading it, ... */
static bool PCFXRAValid;		/* ... and whether it is still reading ahead */
static int32 PCFXBufferedLeft;		/* sectors of the current read served from the buffer */
static bool PCFXEccStalled;
static uint8 PCFXDriveBuf[256 * 1024];	/* 256 KB drive DRAM buffer (3Bh WRITE BUFFER / 3Ch READ BUFFER) */
static bool PCFXWriteBufDone;		/* C4A2 bit 4: a 3Bh WRITE BUFFER has completed since reset */
static uint32 PCFXBufTransferOffset;
static uint32 PCFXBufTransferLeft;
static bool PCFXBlockingAudioPlay;	/* D9h mode 5 / Page 0Eh IMMED=0: hold STATUS until audio completes */
static bool PCFXStopTimeSet;
static int64 PCFXStopTimeClocks;
static uint8 PCFXModePage29Val;		/* cached Page 29h value (0=256KB, 1=128KB, 2=disabled) */
static uint8 PCFXInitiatorID;		/* C4CBh: initiator ID from selection (0..7), or 2 (own ID) if undefined */
static bool PCFXAudioPlayImmed;		/* Page 0Eh byte 0 bit 2 (IMMED) */
static unsigned int PCFXMsgOutResumePhase;
static uint8 PCFXMsgOutByte;
static bool PCFXMsgOutGotByte;
static bool PCFXMsgInRejectResume;
static bool PCFXCmdWaitingForExec;
static int32 PCFXSubcodeAcc;
static int PCFXSubcodePos;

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
#define PCFX_MSG_IN_PHASE_TO_REQ_NS     70000
#define PCFX_CMD_FIRST_REQ_NS           41500
#define PCFX_CMD_INTER_BYTE_NS         135000
#define PCFX_DATA_IN_FIRST_DMA_NS       56000
#define PCFX_DATA_IN_FIRST_PIO_NS       76800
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
		int a = PCFX_STATUS_REQ_MIN_NS / 1000, b = PCFX_STATUS_REQ_MAX_NS / 1000;
		if(pcfx_env.status_req_us[0] >= 0) { a = pcfx_env.status_req_us[0]; b = pcfx_env.status_req_us[1]; }
		lo = (int64)(a < 0 ? 0 : a) * 1000; hi = (int64)(b < a ? a : b) * 1000;
	}
	PCFXStatusReqSeed = PCFXStatusReqSeed * 1664525u + 1013904223u;
	return (int32)((int64)System_Clock * (lo + (int64)((PCFXStatusReqSeed >> 8) % (uint32)(hi - lo + 1))) / 1000000000);
}
/* SEL -> BSY of an idle drive: the main loop of its MCU looks at the bus only now and then. 343..4265 us in the 23 transactions
 * of the 50 MHz DSLogic boot capture (SCSI_KNOWN_GAPS.txt 6).  PCFXEMU_SEL_BSY_US=lo,hi overrides (0,0: at once, as before). */
#define PCFX_SEL_BSY_MIN_US 343
#define PCFX_SEL_BSY_MAX_US 4265
static uint32 PCFXSelSeed = 0x1B873593u;	/* its own, so that the times of the other phases do not depend on it */
static int32 PCFXSelBsyClocks(void)
{
	int lo = PCFX_SEL_BSY_MIN_US, hi = PCFX_SEL_BSY_MAX_US;
	if(pcfx_env.sel_bsy_us[0] >= 0) { lo = pcfx_env.sel_bsy_us[0]; hi = pcfx_env.sel_bsy_us[1]; }
	if(hi < lo) hi = lo;
	PCFXSelSeed = PCFXSelSeed * 1664525u + 1013904223u;
	return (int32)((int64)System_Clock * (lo + (PCFXSelSeed >> 8) % (uint32)(hi - lo + 1)) / 1000000);
}
static int32 PCFXNSToClocks(int64 ns)
{
	if(ns <= 0) return 0;
	return (int32)((int64)System_Clock * ns / 1000000000);
}
static int32 PCFXStatusPhaseToReqClocks(int32 total_clocks)
{
	const int32 setup = PCFXNSToClocks(PCFX_STATUS_PHASE_TO_REQ_NS);
	return total_clocks < setup ? total_clocks : setup;
}
static int32 PCFXBsyFreeClocks(void)
{
	static int64 lo = -1, hi = -1;
	if(lo < 0)
	{
		int a = PCFX_BSY_FREE_MIN_NS / 1000, b = PCFX_BSY_FREE_MAX_NS / 1000;
		if(pcfx_env.bsy_free_us[0] >= 0) { a = pcfx_env.bsy_free_us[0]; b = pcfx_env.bsy_free_us[1]; }
		lo = (int64)(a < 0 ? 0 : a) * 1000; hi = (int64)(b < a ? a : b) * 1000;
	}
	if(hi <= 0) return 0;
	PCFXStatusReqSeed = PCFXStatusReqSeed * 1664525u + 1013904223u;
	return (int32)((int64)System_Clock * (lo + (int64)((PCFXStatusReqSeed >> 8) % (uint32)(hi - lo + 1))) / 1000000000);
}
static int32 PCFXReqDelayClocks(uint8 op)
{
	static int64 subq_ns = -1;
	if(subq_ns < 0) subq_ns = pcfx_env.subq_byte_us >= 0 ? (int64)pcfx_env.subq_byte_us * 1000 : PCFX_SUBQ_BYTE_NS;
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
static inline int64 PCFX_ReadAheadSectors(void)
{
	if(PCFXModePage29Val == 2)
		return 0;
	const int64 base = PCFX_CDR() ? PCFX_READAHEAD : PCFX_READAHEAD_PRESSED;
	return (PCFXModePage29Val == 1) ? (base / 2) : base;
}
#define PCFX_BUFFER_SECTOR_DIV   4
/* Pressed-disc firmware command latency: FE_game hwtest4 Page 8 (c) (console 2026-12-12, pressed Blue Breaker):
 * TUR 13 ms, 1E 11 ms, 1A 11 ms, 25 13 ms, D9 9..11 ms, DA 9 ms (~11 ms = 0.66 fields).
 * CD-R keeps PCFX_CMD_LATENCY_FIELDS (7.0 fields from the DIAG5 CD-R lab). */
#define PCFX_CMD_LATENCY_PRESSED_FIELDS 0.66f
static float PCFXLatencyFields(void)
{
	if(pcfx_env.cd_latency_set)
		return pcfx_env.cd_latency;
	return PCFX_CDR() ? PCFX_CMD_LATENCY_FIELDS : PCFX_CMD_LATENCY_PRESSED_FIELDS;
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
	const float us = pcfx_env.cd_rst_hold_set ? pcfx_env.cd_rst_hold_us : PCFX_RST_HOLD_US;
	return PCFX_MSToClocks(us / 1000.0f);
}
/* How long the drive may stand by before its motor stops (the stop time).
 * DOCUMENTATION/: SCSICMD.TXT 1-34 (SET STOP-TIME, DBh): the time from the END of an operation to the STOP state, 10
 * minutes by default, 00:00 = never.  Drive firmware (PCFX_SCSI_Research, Rev A): 10:00 is loaded at power-on ($0155);
 * the only caller of the stop timer ($287A) is mechanism state 0, data standby ($13F2), and entering that state clears the
 * count ($13DB).  CD-DA play (state 8) and audio pause (state 7) never reach it, so music is not idle time, however long.
 * Console bounds:
 *  - Pressed disc: no spin-up after 30 s (FE_game hwtest4 Page 8 (c), 2026-12-12) nor after several idle minutes (PDG's
 *    D2, pcfx-pdg-mednafen README): the documented 10 minutes.
 *  - Burned CD-R: FE_game's KRAM lab read cold after 20..38 s (tests/fe_lab_test.py page 6), which the documented time
 *    does not explain; the measured bound stays until a console run says why.
 * PCFXEMU_CD_SPINDOWN_MS overrides. */
#define PCFX_SPINDOWN_MS_CDR     15000.0
#define PCFX_SPINDOWN_MS_PRESSED 600000.0
#define PCFX_MOTOR_STOPPED       ((int64)1 << 40)	/* PCFXIdleClocks: stopped, or not known to turn */
static int64 PCFXSpinDownClocks(void)
{
	double ms = PCFX_CDR() ? PCFX_SPINDOWN_MS_CDR : PCFX_SPINDOWN_MS_PRESSED;
	int64 clocks;
	if(pcfx_env.cd_spindown_set)
		ms = pcfx_env.cd_spindown_ms;
	else if(PCFXStopTimeSet)
		return PCFXStopTimeClocks ? PCFXStopTimeClocks : PCFX_MOTOR_STOPPED - 1;
	/* not PCFX_MSToClocks(): its int32 ends at 100 s */
	clocks = ms > 0 ? (int64)(ms * System_Clock / 1000.0) : 0;
	return clocks < PCFX_MOTOR_STOPPED ? clocks : PCFX_MOTOR_STOPPED - 1;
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
/* Optional transient media fault. NEC SCSICMD section 3: XA Form 2
 * has no P/Q parity. The 2324-byte window delivers the payload even
 * with a bad EDC. A lost payload here is a diagnostic stimulus, not a
 * prediction of the physical drive's error rate or concealment pattern. */
static uint32 XADropoutsUsed;

static void PCFXDropXAPayload(uint8 *raw, uint32 lba)
{
    if(raw[15] != 2 || !(raw[18] & 0x20) || memcmp(raw + 16, raw + 20, 4))
        return;
    for(unsigned i = 0; i < pcfx_env.xa_dropout_count; i++)
    {
        if(lba == pcfx_env.xa_dropout_lba[i] && !(XADropoutsUsed & (1u << i)))
        {
            XADropoutsUsed |= 1u << i;
            memset(raw + 24, 0, 2324);
            fprintf(stderr, "[SCSICD] injected XA Form 2 dropout at LBA %u\n", lba);
            break;
        }
    }
}

/* One reread of a sector the drive could not read: the measured ~4.5 s
 * (270 fields) before DATA FIELD UNCORRECT at the default retry count of 15
 * is the first try and 15 rereads, 16.875 fields each.  The drive rereads a
 * sector at most PCFXMode.retry times (vendor MODE SELECT byte 9, SCSICMD 4:
 * "a count of zero disables retrying") and then reports MEDIUM ERROR,
 * unrecovered read error (11h) with the sector in the sense information.
 * [assume] that every kind of reread (header not found, which is all a
 * Form 2 sector can fail) costs the same and obeys the count. */
#define PCFX_RETRY_FIELDS (270.0f / 16.0f)

static void PCFX_DeferCC(float ms, int key, int asc, int ascq);
static void PCFXSetSenseInfo(uint32 info);
static void PCFXIncECCErrorCount(void);

static void PCFXGiveUpSector(uint32 lba);

/* Optional drive retry (PCFX_CD_STALL=lba:fields,...): the first time a READ
 * reaches a listed sector, the drive holds DATA IN with REQ low for that many
 * fields before delivering it, as a console's drive does while it retries a
 * marginal sector (burned discs: 70..156 fields now and then, cd-drive-model.md).
 * The sector needs that many fields' worth of rereads: more than the retry
 * count allows and the drive gives up after its last one instead (MEDIUM
 * ERROR); a later read of the sector is not stalled.  PCFX_CD_BAD=lba,...
 * lists sectors no reread gets: every READ reaching one fails so.
 * Diagnostic stimuli, like PCFX_XA_DROPOUT. */
static uint32 CDStallsUsed;

/* A drive that stops answering (PCFX_CD_HANG, PCFX_CD_SUBQ_HANG; docs/cd-hang.md): it keeps BSY and raises REQ no more.  Only RST ends it. */
static bool PCFXHung;
static uint32 CDHangsUsed, CDHangSeen[32];	/* since power-on or the loading of a state */

static bool PCFXHangCommand(uint8 op)
{
    bool hang = false;
    for(unsigned i = 0; i < pcfx_env.cd_hang_count; i++)
        if(pcfx_env.cd_hang_op[i] == op && ++CDHangSeen[i] == pcfx_env.cd_hang_at[i]) hang = true;
    if(hang) fprintf(stderr, "[SCSICD] injected hang: command %02x is never answered\n", op);
    return hang;
}

static bool PCFXStallSector(uint32 lba)
{
    for(unsigned i = 0; i < pcfx_env.cd_hang_count && !PCFXHung; i++)
    {
        if(pcfx_env.cd_hang_op[i] < 0 && pcfx_env.cd_hang_at[i] == lba && !(CDHangsUsed & (1u << i)))
        {
            CDHangsUsed |= 1u << i;
            PCFXHung = true;
            fprintf(stderr, "[SCSICD] injected hang: the read stops at LBA %u\n", lba);
        }
    }
    if(PCFXHung)
    {
        CDReadTimer = 0x40000000;
        return true;
    }
    for(unsigned i = 0; i < pcfx_env.cd_bad_count; i++)
    {
        if(lba == pcfx_env.cd_bad_lba[i])
        {
            fprintf(stderr, "[SCSICD] unreadable LBA %u: MEDIUM ERROR after %u rereads\n", lba, PCFXMode.retry);
            PCFXGiveUpSector(lba);
            return true;
        }
    }
    for(unsigned i = 0; i < pcfx_env.cd_stall_count; i++)
    {
        if(lba == pcfx_env.cd_stall_lba[i] && !(CDStallsUsed & (1u << i)))
        {
            CDStallsUsed |= 1u << i;
            if(pcfx_env.cd_stall_fields[i] > PCFXMode.retry * PCFX_RETRY_FIELDS)
            {
                fprintf(stderr, "[SCSICD] injected %u-field drive retry at LBA %u: past %u rereads, MEDIUM ERROR\n",
                        pcfx_env.cd_stall_fields[i], lba, PCFXMode.retry);
                PCFXGiveUpSector(lba);
                return true;
            }
            CDReadTimer = PCFX_MSToClocks(pcfx_env.cd_stall_fields[i] * PCFX_FIELD_MS);
            if(CDReadTimer <= 0) CDReadTimer = 1;
            fprintf(stderr, "[SCSICD] injected %u-field drive retry at LBA %u\n", pcfx_env.cd_stall_fields[i], lba);
            return true;
        }
    }
    return false;
}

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

static bool PCFXAudioRanOut;	/* CD-DA has played to its end, and no DDh or new song has come since */

static void VirtualReset(void)
{
	InitModePages();
	PCFXModeDefaults((Cur_CDIF && !TrayOpen) ? toc.disc_type : 0);
	PCFXCDTRACE("drive reset: disc id %02x -> XA=%u SH=%u EC=%u EJ=%u retry=%u (%u-byte blocks)",
	            (Cur_CDIF && !TrayOpen) ? toc.disc_type : 0, PCFXMode.xa, PCFXMode.sh, PCFXMode.ec,
	            PCFXMode.ej, PCFXMode.retry, PCFXSectorBytes);

	SCSI_FIFO_Flush(din);
	PCFXHung = false;
	PCFXAudioRanOut = false;

	cdda.CDDADivAcc = (int64)System_Clock * 65536 / 44100;
	CDReadTimer = 0;
	PCFXCmdTimer = 0;
	PCFXCmdFlags = 0;
	PCFXDeferCCTimer = 0;
	PCFXEccStalled = false;
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		PCFXUnitAttention = !pcfx_env.cd_no_reset_model;
		PCFXInitTimer = pcfx_env.cd_no_reset_model ? 0 : PCFX_MSToClocks(1000.0f);
		PCFXIdleClocks = PCFX_MOTOR_STOPPED;	/* motor state unknown after a reset: first read pays the spin-up */
		PCFXSpinStart = 0;
		PCFXReqWait = -1;
		PCFXStatusPhaseTimer = -1;
		PCFXStatusReqPending = 0;
		PCFXBsyHoldTimer = -1;
		PCFXRAValid = false;
		PCFXBufferedLeft = 0;
		PCFXWriteBufDone = false;
		PCFXBufTransferOffset = 0;
		PCFXBufTransferLeft = 0;
		PCFXBlockingAudioPlay = false;
		PCFXStopTimeSet = false;
		PCFXStopTimeClocks = 0;
		PCFXMsgOutResumePhase = PHASE_COMMAND;
		PCFXMsgOutByte = 0;
		PCFXMsgOutGotByte = false;
		PCFXMsgInRejectResume = false;
		PCFXCmdWaitingForExec = false;
		PCFXSubcodeAcc = 0;
		PCFXSubcodePos = 0;
		PCFXInitiatorID = 7;
	}
	cdda.PauseType = 0;
	cdda.AudioCompleted = false;
	cd.sense_valid = false;
	cd.sense_info = 0;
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
	XADropoutsUsed = 0;
	CDStallsUsed = CDHangsUsed = 0;
	memset(CDHangSeen, 0, sizeof(CDHangSeen));
	PCFXHung = false;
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
	cd_bus.DB_initiator = data;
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
#define NSE_INVALID_CMD_SEQ		0x24		// INVALID COMMAND SEQUENCE
#define NSE_UNIT_ATTENTION_RESET	0x29		// UNIT ATTENTION: power-on / bus reset
#define NSE_INVALID_PARAMETER_LIST	0x2A		// MODE SELECT list refused (measured on real hardware, DIAG4 T2: K5 A2A)
#define NSE_END_OF_VOLUME		0x25
#define NSE_INVALID_REQUEST_IN_CDB	0x27
#define NSE_DISC_CHANGED		0x28		// Used with SENSEKEY_UNIT_ATTENTION
#define NSE_AUDIO_NOT_PLAYING		0x2C
#define NSE_INITIATOR_ID_UNDEF		0x2F		// RESERVE/RELEASE with no initiator ID bit on SEL DB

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
			cd_bus.DB = 0;
			PCFXReqWait = -1;
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			PCFXBsyHoldTimer = -1;
			PCFXCmdWaitingForExec = false;
			PCFXMsgInRejectResume = false;
			PCFXMsgOutGotByte = false;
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
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			{
				const uint8 op = cd.command_buffer[0];
				const bool is_dma = (op == 0x08 || op == 0x28 || op == 0xA8 || op == 0x3C);
				PCFXReqWait = PCFXNSToClocks(is_dma ? PCFX_DATA_IN_FIRST_DMA_NS : PCFX_DATA_IN_FIRST_PIO_NS);
			}
			else
				PCFXReqWait = -1;
			SetBSY(true);
				SetMSG(false);
				SetCD(false);
				SetIO(true);
				//SetREQ(true);
			SetREQ(false);
			break;

	  case PHASE_STATUS:		// Us to them
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXReqWait < 0)
				PCFXReqWait = PCFXNSToClocks(PCFX_STATUS_PHASE_TO_REQ_NS);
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
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
				PCFXReqWait = PCFXNSToClocks(PCFX_MSG_IN_PHASE_TO_REQ_NS);
			else
				PCFXReqWait = -1;
			SetBSY(true);
			SetMSG(true);
			SetCD(true);
			SetIO(true);
			if(PCFXReqWait <= 0)
			 SetREQ(true);
			else
			 SetREQ(false);
			break;


	  case PHASE_DATA_OUT:		// Them to us
			cd_bus.DB = 0;
			PCFXReqWait = -1;
			SetBSY(true);
				SetMSG(false);
				SetCD(false);
				SetIO(false);
				SetREQ(true);
			break;

	  case PHASE_COMMAND:		// Them to us
			cd_bus.DB = 0;
			PCFXCmdWaitingForExec = false;
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
				PCFXReqWait = PCFXNSToClocks(PCFX_CMD_FIRST_REQ_NS);
			else
				PCFXReqWait = -1;
			SetBSY(true);
				SetMSG(false);
				SetCD(true);
				SetIO(false);
			if(PCFXReqWait <= 0)
			 SetREQ(true);
			else
			 SetREQ(false);
			break;

	  case PHASE_MESSAGE_OUT:	// Them to us
			cd_bus.DB = 0;
			PCFXReqWait = -1;
			PCFXStatusPhaseTimer = -1;
			PCFXStatusReqPending = 0;
			PCFXMsgOutGotByte = false;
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

/* An operation that needs the disc turning: the clocks until a stopped motor has locked (0 when it still turns). */
static int32 PCFXStartMotor(void)
{
	int32 lock = 0;
	if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD)
		return 0;
	if(!pcfx_env.cd_no_spinup && PCFXIdleClocks > PCFXSpinDownClocks())
	{
		PCFXSpinStart = monotonic_timestamp;
		lock = PCFX_MSToClocks(PCFX_SPINUP_LOCK_FIELDS * PCFX_FIELD_MS);
	}
	PCFXIdleClocks = 0;
	return lock;
}

/* Sectors the drive has read ahead since the last READ. */
static uint32 PCFXReadAheadGot(void)
{
	const int64 got = (monotonic_timestamp - PCFXRATime) / PCFX_SectorClocks();
	const int64 cap = PCFX_ReadAheadSectors();
	return (uint32)(got < cap ? got : cap);
}

/* The read-ahead ends here, with the head where it got to.  A READ does this, and so does whatever else moves the head
 * (CD-DA, SEEK): the next READ then seeks from the music and not from the data read before it. */
static void PCFXEndReadAhead(void)
{
	if(!PCFXRAValid)
		return;
	if(PCFX_ShouldEmulateSeek())
		pcfx_head_pos = PCFXRAStart + PCFXReadAheadGot();
	PCFXRAValid = false;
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
		const int32 seek_clocks = PCFXStartMotor() + PCFX_MSToClocks(PCFX_CDSeekMS((int)pcfx_head_pos, (int)lba));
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
	/* (a target the drive already holds keeps the read-ahead) */
	if(PCFXRAValid && !(lba >= PCFXRAStart && lba - PCFXRAStart < PCFXReadAheadGot()))
		PCFXEndReadAhead();
	if(PCFX_ShouldDelayCommandSeek())
	{
		const int32 seek_clocks = PCFXStartMotor() + PCFX_MSToClocks(PCFX_CDSeekMS((int)pcfx_head_pos, (int)lba));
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
	// Firmware $624D clears sense data to NO SENSE after every succeeding command (except 0Dh NOP and 03h REQUEST SENSE).
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
	   (status == STATUS_GOOD || status == STATUS_CONDITION_MET) &&
	   cd.command_buffer[0] != 0x0D && cd.command_buffer[0] != 0x03)
	{
		cd.key_pending = 0;
		cd.asc_pending = 0;
		cd.ascq_pending = 0;
		cd.fru_pending = 0;
		cd.sense_valid = false;
		cd.sense_info = 0;
	}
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
	PCFXRAValid = false;
	PCFXBufferedLeft = 0;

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
	if(!PCFXSectorView(&PCFXMode, raw, &off, &len) || (len != 2048 && len != 2056))
		return false;
	/* A genuine XA Form 1 sector (valid EDC) is correctable and reads fine; Form 2 (no ECC) and formless
	 * Mode 2 are what the drive cannot deliver through an error-correcting window (measured). */
	return (raw[18] & 0x20) || !edc_check(raw, true);
}

static void PCFXSetSenseInfo(uint32 info)
{
	cd.sense_valid = true;
	cd.sense_info = info;
}

static void PCFXIncECCErrorCount(void);

static bool PCFXJudgeSector(const uint8 *raw, uint32 lba)
{
	static const uint8 sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	uint8 m, s2, f;

	if(memcmp(raw, sync, 12))
	{
		PCFXCDTRACE("LBA %u: no sync pattern (audio, pregap silence or unwritten sector)", lba);
		PCFXSetSenseInfo(lba);
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return false;
	}

	LBA_to_AMSF(lba, &m, &s2, &f);
	if(raw[12] != U8_to_BCD(m) || raw[13] != U8_to_BCD(s2) || raw[14] != U8_to_BCD(f))
	{
		PCFXCDTRACE("LBA %u: header %02x:%02x:%02x does not match address %02x:%02x:%02x", lba,
		            raw[12], raw[13], raw[14], U8_to_BCD(m), U8_to_BCD(s2), U8_to_BCD(f));
		PCFXSetSenseInfo(lba);
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return false;
	}

	if(raw[15] == 1)
	{
		if(!edc_check(raw, false))
		{
			PCFXCDTRACE("LBA %u: Mode 1 EDC failure (uncorrectable)", lba);
			PCFXIncECCErrorCount();
			PCFXSetSenseInfo(lba);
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
		PCFXSetSenseInfo(lba);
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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		/* Firmware $6921-$693E: cdb[2]==0, cdb[3]==0, cdb[5]==0, and cdb[1]==0x00 or 0x10. */
		if(cdb[2] || cdb[3] || cdb[5] || (cdb[1] != 0x00 && cdb[1] != 0x10))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
	}

	/* Parameter list length 0: no DATA OUT phase, "all parameters take their
	 * initial values" (NEC SCSICMD_E.txt, vendor-unique list defaults). */
	if(!len)
	{
		if(WhichSystem == SCSICD_PCFX)
			PCFXModeDefaults(toc.disc_type);
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	/* Firmware $6947: PF=0 with any non-zero cdb[4] transfers 10 bytes. */
	cd.data_out_pos = 0;
	cd.data_out_size = (WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && !PF) ? 10 : len;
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

 // Page 2Ah: cumulative 16-bit ECC error counter (default 00 00, firmware $41A5).
 { 0x2a,
   0x02,
   {
        { 0x00, 0x00, 0xFF },
        { 0x00, 0x00, 0xFF },
   }
 },

 // CD-DA playback speed modifier (-10..+10)
 { 0x2B,
   0x01,
   {
	{ 0x00, 0x00, 0xFF },
   }
 },

 // 0x0E goes last, for correct order of return data when page code == 0x3F
 // CD-ROM audio control parameters (firmware $41B1: changeable mask 0x01 at param byte 1)
 { 0x0E,
   0x0E,
   {
        { 0x04, 0x04, 0x04 },   // Immed
        { 0x00, 0x01, 0x01 },   // SOTC / reserved (firmware $41B1)
        { 0x00, 0x00, 0x00 },   // Reserved
        { 0x00, 0x00, 0x00 },   // Reserved
        { 0x00, 0x00, 0x00 },   // MSB of LBA per second.
        { 0x00, 0x00, 0x00 },   // LSB of LBA per second.
        { 0x01, 0x01, 0x03 },   // Output port 0 channel selection.
        { 0xFF, 0x00, 0x00 },   // Output port 0 volume.
        { 0x02, 0x02, 0x03 },   // Output port 1 channel selection.
        { 0xFF, 0x00, 0x00 },   // Output port 1 volume.
        { 0x00, 0x00, 0x00 },   // Output port 2 channel selection.
        { 0x00, 0x00, 0x00 },   // Output port 2 volume.
        { 0x00, 0x00, 0x00 },   // Output port 3 channel selection.
        { 0x00, 0x00, 0x00 },   // Output port 3 volume.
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

              PCFXAudioPlayImmed = (pd[0] & 0x04) != 0;
              for(int i = 0; i < 2; i++)
               cdda.OutPortChSelect[i] = pd[6 + i * 2];
              FixOPV();
	     }
	     break;

   case 0x28:
	     {
              const uint8 *pd = &mp->current_value[0];
              PCFXCustomOffset = ((uint16)pd[0] << 8) | pd[1];
              PCFXCustomLength = ((uint16)pd[2] << 8) | pd[3];
	     }
	     break;

   case 0x29:
	     {
              PCFXModePage29Val = mp->current_value[0];
              PCFXRAValid = false;
              PCFXBufferedLeft = 0;
	     }
	     break;

   case 0x2A:
	     break;

   case 0x2B:
	    {
             int8 speed = (int8)mp->current_value[0];
             if(speed < -10) speed = -10;
             if(speed > 10) speed = 10;
             float rate = 44100.0f + 44100.0f * (float)speed / 100.0f;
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

	/* PF=0: NEC vendor-unique parameter list (10 bytes, firmware $6956-$6988). */
	if(WhichSystem == SCSICD_PCFX && !PF && !PCFXLegacyCD)
	{
		if(data_len != 10 ||
		   data[0] != 0 || data[1] != 0 || data[2] != 0 || data[3] != 0 ||
		   (data[5] & 0x20) || (data[5] & 0x1F) >= 16 ||
		   data[6] != 0 || data[7] != 0 || data[8] != 0 ||
		   (data[9] & 0xF0))
		{
			PCFXCDTRACE("  rejected vendor-unique list: len=%u hdr=%02x%02x%02x%02x b4=%02x b5=%02x b9=%02x",
			            data_len, data[0], data[1], data[2], data[3], data[4], data[5], data[9]);
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER_LIST);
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
		PCFXCustomOffset = 0;
		PCFXCustomLength = 0;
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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		/* Firmware $69C6-$69D1: header bytes 0..2 must be 0 and BDL strictly 0 or 8. */
		if(mode_data_length != 0 || medium_type != 0 || device_specific != 0 ||
		   (block_descriptor_length != 0 && block_descriptor_length != 8))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER_LIST);
			return;
		}
	}
	else if(block_descriptor_length & 0x7)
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
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER_LIST);
			return;
		}
	}
	offset += block_descriptor_length;

	/* Two-pass validation for PC-FX non-legacy: validate all mode pages before mutating any state. */
	uint8 staged_vals[NumModePages][64];
	bool staged_dirty[NumModePages];
	memset(staged_dirty, 0, sizeof(staged_dirty));
	for(int pi = 0; pi < NumModePages; pi++)
		memcpy(staged_vals[pi], ModePages[pi].current_value, ModePages[pi].param_length);

	// Now handle mode pages
	while(offset < data_len)
	{
	 const uint8 code = data[offset++];
	 uint8 param_len = 0;
	 bool page_found = false;

	 if(code == 0x00)
	 {
	  if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	  {
	   /* Firmware rejects unknown page 0x00 under PF=1 with 2Ah. */
	   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER_LIST);
	   return;
	  }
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

	   const uint8 *pd = &data[offset];
	   if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	   {
	    bool valid = true;
	    switch(code)
	    {
	     case 0x28:
	     {
	      const uint16 off = ((uint16)pd[0] << 8) | pd[1];
	      const uint16 len = ((uint16)pd[2] << 8) | pd[3];
	      if(off > 2352 || len > 2352 || (uint32)off + (uint32)len > 2352)
	       valid = false;
	      break;
	     }
	     case 0x29:
	      if(pd[0] > 2)
	       valid = false;
	      break;
	     case 0x2A:
	      /* Firmware $6B94: only accepts 00 00 to clear the ECC error counter. */
	      if(pd[0] != 0 || pd[1] != 0)
	       valid = false;
	      break;
	     case 0x2B:
	     {
	      const int8 pitch = (int8)pd[0];
	      /* Firmware $6BA7-$6BB6: signed pitch must be in [-10, +10]. */
	      if(pitch < -10 || pitch > 10)
	       valid = false;
	      break;
	     }
	     case 0x0E:
	      /* Firmware $6BBC-$6BE0: reject invalid reserved bits or volume != 0xFF with 2Ah. */
	      if((pd[0] & ~0x04) || (pd[1] & ~0x01) ||
	         pd[2] || pd[3] || pd[4] || pd[5] ||
	         (pd[6] & ~0x03) || pd[7] != 0xFF ||
	         (pd[8] & ~0x03) || pd[9] != 0xFF ||
	         pd[10] || pd[11] || pd[12] || pd[13])
	       valid = false;
	      break;
	    }
	    if(!valid)
	    {
	     CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER_LIST);
	     return;
	    }
	    for(int parami = 0; parami < mp->param_length; parami++)
	    {
	     staged_vals[pi][parami] &= ~mp->params[parami].real_mask;
	     staged_vals[pi][parami] |= pd[parami] & mp->params[parami].real_mask;
	    }
	    staged_dirty[pi] = true;
	    offset += mp->param_length;
	   }
	   else
	   {
	    for(int parami = 0; parami < mp->param_length; parami++)
	    {
	     mp->current_value[parami] &= ~mp->params[parami].real_mask;
	     mp->current_value[parami] |= (data[offset++]) & mp->params[parami].real_mask;
	    }
	    UpdateMPCache(mp->code);
	   }
	   break;
	  }
	 }

	 if(!page_found)
	 {
	  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, PCFXLegacyCD ? NSE_INVALID_PARAMETER : NSE_INVALID_PARAMETER_LIST);
	  return;
	 }
	}

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		for(int pi = 0; pi < NumModePages; pi++)
		{
			if(staged_dirty[pi])
			{
				memcpy(ModePages[pi].current_value, staged_vals[pi], ModePages[pi].param_length);
				UpdateMPCache(ModePages[pi].code);
			}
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

static void PCFXIncECCErrorCount(void)
{
	ModePage *mp = &ModePages[2]; /* Page 2Ah */
	uint16 cnt = ((uint16)mp->current_value[0] << 8) | mp->current_value[1];
	if(cnt < 0xFFFF)
		cnt++;
	mp->current_value[0] = (uint8)(cnt >> 8);
	mp->current_value[1] = (uint8)(cnt & 0xFF);
}

static void DoSTARTSTOPUNIT6(const uint8 *cdb)
{
	const bool LoEj = (cdb[4] & 0x02) != 0;
	const bool Start = (cdb[4] & 0x01) != 0;

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if((cdb[1] & ~0x01) || cdb[2] || cdb[3] || (cdb[4] & ~0x03))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(LoEj)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_REQUEST_IN_CDB);
			return;
		}
		if(!Start)
		{
			cdda.CDDAStatus = CDDASTATUS_STOPPED;
			PCFXIdleClocks = PCFX_MOTOR_STOPPED;
		}
		else
		{
			PCFXIdleClocks = 0;
		}
	}
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoREZEROUNIT(const uint8 *cdb)
{
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[2] || cdb[3] || cdb[4])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		cdda.CDDAStatus = CDDASTATUS_STOPPED;
		pcfx_head_pos = 0;
		PCFXIdleClocks = PCFX_MOTOR_STOPPED;
	}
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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && ((cdb[1] & 0x1F) || cdb[2] || cdb[3]))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	if(AllocSize)
	{
		uint8 buf[sizeof(InqData)];
		memcpy(buf, InqData, sizeof(InqData));
		/* Firmware $683C-$689F: LUN != 0 returns 0x7F in byte 0 (unsupported logical unit). */
		if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && (cdb[1] & 0xE0))
			buf[0] = 0x7F;
		DoSimpleDataIn(buf, AllocSize);
	}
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
/* Firmware $4DF4-$50D3: WRITE BUFFER (3Bh) / READ BUFFER (3Ch) DMA to/from the drive's
 * 256 KB / 128 KB DRAM sector buffer. */
static void DoNEC_BUFFERCMD(const uint8 *cdb)
{
	if(cdb[1] != 0x01 || cdb[2] != 0x00 || cdb[9] != 0x00)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	const uint32 offset = MDFN_de24msb(cdb + 3);
	const uint32 len = MDFN_de24msb(cdb + 6);
	const uint32 cap = (PCFXModePage29Val == 1) ? (128u * 1024u) : (256u * 1024u);

	if(offset > cap || len > cap || offset + len > cap)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	/* Firmware $4E4D-$4E59: requires Page 29h != 0, and 3Ch requires a prior 3Bh. */
	if(PCFXModePage29Val == 0 || (cdb[0] == 0x3C && !PCFXWriteBufDone))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_CMD_SEQ);
		return;
	}

	if(len == 0)
	{
		if(cdb[0] == 0x3B)
			PCFXWriteBufDone = true;
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	PCFXRAValid = false;
	PCFXBufferedLeft = 0;
	PCFXBufTransferOffset = offset;
	PCFXBufTransferLeft = len;

	if(cdb[0] == 0x3B)
	{
		cd.data_out_pos = 0;
		cd.data_out_size = len;
		ChangePhase(PHASE_DATA_OUT);
	}
	else
	{
		SCSI_FIFO_Flush(din);
		uint32 chunk = PCFXBufTransferLeft;
		if(chunk > din->size)
			chunk = din->size;
		SCSI_FIFO_Write(din, &PCFXDriveBuf[PCFXBufTransferOffset], chunk);
		PCFXBufTransferOffset += chunk;
		PCFXBufTransferLeft -= chunk;
		cd.data_transfer_done = (PCFXBufTransferLeft == 0);
		ChangePhase(PHASE_DATA_IN);
	}
}

/********************************************************
*							*
*	SCSI-2 CD Command 0x16 - RESERVE, 0x17 - RELEASE	*
*							*
********************************************************/
/* The firmware (RESERVE 6DF8, RELEASE 6E0C) answers INITIATOR'S ID UNDEFINED (2Fh) only
 * when the initiator ID it took from the selection (C4CBh) equals the drive's own ID
 * (C4CCh = 2). */
static void DoNEC_RESERVE(const uint8 *cdb)
{
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[2] || cdb[3] || cdb[4])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(PCFXInitiatorID == 2)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INITIATOR_ID_UNDEF);
			return;
		}
	}
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoNEC_RELEASE(const uint8 *cdb)
{
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[2] || cdb[3] || cdb[4])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(PCFXInitiatorID == 2)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INITIATOR_ID_UNDEF);
			return;
		}
	}
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

/* Shared NEC TYPE address decoder (firmware $52C7-$5376, $77F3-$7933).
 * Decodes TYPE in cdb[cdb_len - 1] bits 7..6:
 *   00b = LBA, 01b = BCD M/S/F, 10b = BCD TNO, 11b = INVALID PARAMETER (22h). */
static bool PCFXDecodeTypeAddress(const uint8 *cdb, uint8 cdb_len, bool is_nec_vendor,
                                  bool allow_tno_zero, bool allow_leadout_tno,
                                  uint32 *out_lba, uint8 *out_asc)
{
	const uint8 type = cdb[cdb_len - 1] & 0xC0;

	if(type == 0xC0)
	{
		*out_asc = NSE_INVALID_PARAMETER;
		return false;
	}

	if(is_nec_vendor)
	{
		if(cdb[6] || cdb[7] || cdb[8])
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
	}

	if(type == 0x00)
	{
		if(is_nec_vendor)
		{
			if(cdb[2])
			{
				*out_asc = NSE_INVALID_PARAMETER;
				return false;
			}
			*out_lba = MDFN_de24msb(cdb + 3);
		}
		else
		{
			*out_lba = MDFN_de32msb(cdb + 2);
		}
		return true;
	}
	else if(type == 0x40)
	{
		uint8 m, s, f;
		if(cdb[5])
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		if(!BCD_to_U8_check(cdb[2], &m) || !BCD_to_U8_check(cdb[3], &s) || !BCD_to_U8_check(cdb[4], &f) ||
		   s >= 60 || f >= 75)
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		int32 lba_s = AMSF_to_LBA(m, s, f);
		if(lba_s < 0)
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		*out_lba = (uint32)lba_s;
		return true;
	}
	else /* 0x80: BCD TNO */
	{
		uint8 track;
		if(cdb[3] || cdb[4] || cdb[5])
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		if(cdb[2] == 0x00)
		{
			if(allow_tno_zero)
			{
				*out_lba = 0;
				return true;
			}
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		if(!BCD_to_U8_check(cdb[2], &track))
		{
			*out_asc = NSE_INVALID_PARAMETER;
			return false;
		}
		if(track == toc.last_track + 1)
		{
			if(allow_leadout_tno)
			{
				*out_lba = toc.tracks[100].lba;
				return true;
			}
			*out_asc = NSE_END_OF_VOLUME;
			return false;
		}
		if(track < toc.first_track || track > toc.last_track)
		{
			*out_asc = NSE_END_OF_VOLUME;
			return false;
		}
		*out_lba = toc.tracks[track].lba;
		return true;
	}
}

/********************************************************
*							*
*	SCSI-2 CD Command 0x2F VERIFY(10), 0xAF VERIFY(12)	*
*							*
********************************************************/
static void DoVERIFY(const uint8 *cdb)
{
	const uint8 cdb_len = (cdb[0] == 0x2F) ? 10 : 12;
	uint32 sa = 0;
	uint8 asc = 0;

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(PCFXMode.scsi2 && PCFXMode.density == 0x82)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_CMD_SEQ);
			return;
		}
		if(cdb[1] || (cdb[0] == 0x2F ? cdb[6] : cdb[10]))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(!PCFXDecodeTypeAddress(cdb, cdb_len, false, false, false, &sa, &asc))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
			return;
		}
	}
	else
		sa = MDFN_de32msb(cdb + 0x2);

	const uint32 sc = (cdb[0] == 0x2F) ? MDFN_de16msb(cdb + 0x7) : MDFN_de32msb(cdb + 0x6);

	if(sc && (sa >= toc.tracks[100].lba || (uint64)sa + (uint64)sc > (uint64)toc.tracks[100].lba))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && sc > 0)
	{
		uint8 raw_buf[2352 + 96];
		for(uint32 i = 0; i < sc; i++)
		{
			const uint32 cur = sa + i;
			const int track = TOC_FindTrackByLBA(&toc, cur);
			if(track == 0)
			{
				CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
				return;
			}
			if(!(toc.tracks[track].control & 0x04))
			{
				PCFXSetSenseInfo(cur);
				CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK);
				return;
			}
			if(!CDIF_ReadRawSector_C(Cur_CDIF, raw_buf, cur))
			{
				PCFXSetSenseInfo(cur);
				CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
				return;
			}
			if(!PCFXJudgeSector(raw_buf, cur))
				return;
		}
		cdda.CDDAStatus = CDDASTATUS_STOPPED;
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
	uint8 data_in[18];
	unsigned alloc = 18;

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[2] || cdb[3])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		/* Firmware $6802-$680A: cdb[4] == 0 ? 4 : min(cdb[4], 18). */
		alloc = (cdb[4] == 0) ? 4 : ((cdb[4] > 18) ? 18 : cdb[4]);

		/* Firmware $46F7-$4703: REQUEST SENSE as first command after reset/disc-change
		 * reports and clears pending Unit Attention directly with STATUS_GOOD. */
		if(cd.key_pending == 0)
		{
			if(PCFXUnitAttention)
			{
				PCFXUnitAttention = false;
				cd.key_pending = SENSEKEY_UNIT_ATTENTION;
				cd.asc_pending = NSE_UNIT_ATTENTION_RESET;
				cd.ascq_pending = 0;
				cd.fru_pending = 0;
				cd.sense_valid = false;
			}
			else if(cd.DiscChanged)
			{
				cd.DiscChanged = false;
				cd.key_pending = SENSEKEY_UNIT_ATTENTION;
				cd.asc_pending = NSE_DISC_CHANGED;
				cd.ascq_pending = 0;
				cd.fru_pending = 0;
				cd.sense_valid = false;
			}
		}
	}

	MakeSense(data_in, cd.key_pending, cd.asc_pending, cd.ascq_pending, cd.fru_pending);

	DoSimpleDataIn(data_in, alloc);

	cd.key_pending = 0;
	cd.asc_pending = 0;
	cd.ascq_pending = 0;
	cd.fru_pending = 0;
	cd.sense_valid = false;
	cd.sense_info = 0;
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
  StartingTrack = FirstTrack;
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

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  if(cdb[1] || cdb[2] || cdb[6] || cdb[7] || (cdb[8] & ~0x01) || cdb[9])
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
 }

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

 if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD)
  cdda.CDDAStatus = CDDASTATUS_STOPPED;

 DoSimpleDataIn(data_in, 8);
}

/* A data track behind an audio track is found by way of the end of its pregap: the head lands before the sector asked for and has to follow
 * the sectors up to it.  Where the last ones cannot be read, have a bad EDC, or lie on the disc unscrambled, it does not get there: retries, then
 * a medium error, and the BIOS takes the disc for none.  Inferred from burned discs: docs/cd-run-in.md */
enum { PCFX_RUN_IN = 4 };

/* A payload that is the scrambler's own sequence (ECMA-130 annex B) is nothing but 00 on the disc. */
static bool PCFXUnscrambled(const uint8 *raw)
{
	unsigned r = 1;
	for(int i = 12; i < 16 + 2048; i++)
	{
		if(i >= 16 && raw[i] != (r & 0xFF))
			return false;
		for(int k = 0; k < 8; k++)
			r = (r >> 1) | (((r ^ (r >> 1)) & 1) << 14);
	}
	return true;
}

static bool PCFXRunInBad(uint32 lba)
{
	static const uint8 sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	uint8 raw[2352 + 96];
	const int track = TOC_FindTrackByLBA(&toc, lba);

	if(!pcfx_env.cd_run_in || track <= toc.first_track || track > 99 ||
	   !(toc.tracks[track].control & 0x4) || (toc.tracks[track - 1].control & 0x4))
		return false;
	const uint32 start = toc.tracks[track].lba;
	if(lba - start >= PCFX_RUN_IN || start < PCFX_RUN_IN)
		return false;
	for(uint32 at = lba - PCFX_RUN_IN; at < start; at++)
	{
		const bool got = CDIF_ReadRawSector_C(Cur_CDIF, raw, at);
		const char *fault = !got ? "cannot be read" : memcmp(raw, sync, 12) || raw[15] != 1 ? NULL :
		                    !edc_check(raw, false) ? "has a bad EDC" : PCFXUnscrambled(raw) ? "is unscrambled" : NULL;
		if(fault)
		{
			PCFXCDTRACE("LBA %u: not found, pregap sector %u before it %s", lba, at, fault);
			return true;
		}
	}
	return false;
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

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  if((cdb[1] & ~0x02) || cdb[6] || cdb[9])
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
 }
 else if(!AllocSize)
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

 if(!AllocSize)
 {
  SendStatusAndMessage(STATUS_GOOD, 0x00);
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

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXRunInBad(HeaderLBA))
 {
  PCFXSetSenseInfo(HeaderLBA);
  PCFX_DeferCC((PCFXMode.retry + 1) * PCFX_RETRY_FIELDS * PCFX_FIELD_MS, SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR, 0);
  return;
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

 DoSimpleDataIn(data_in, (AllocSize < 8) ? AllocSize : 8);
}

static void DoNEC_SST(const uint8 *cdb)		// Command 0xDB, Set Stop Time
{
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		uint8 min, sec;
		if(!BCD_to_U8_check(cdb[1], &min) || !BCD_to_U8_check(cdb[2], &sec) ||
		   cdb[1] >= 0x20 || cdb[2] >= 0x60 ||
		   cdb[3] || cdb[4] || cdb[5] || cdb[6] || cdb[7] || cdb[8])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		PCFXStopTimeSet = true;
		PCFXStopTimeClocks = ((int64)min * 60 + (int64)sec) * (int64)System_Clock;
	}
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

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && length &&
    (uint64)lba + (uint64)length > (uint64)toc.tracks[100].lba)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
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
  PCFXEndReadAhead();
  read_sec = read_sec_start = lba;
  read_sec_end = read_sec_start + length;

  cdda.CDDAStatus = status;
  cdda.PlayMode = mode;
  cdda.AudioCompleted = false;
  if(status == CDDASTATUS_PAUSED)
   cdda.PauseType = 2;

  if(read_sec < toc.tracks[100].lba)
  {
   CDIF_HintReadSector_C(Cur_CDIF, read_sec);	//, read_sec_end, read_sec_start);
  }
 }

 /* Page 0Eh IMMED=0: block STATUS until playback completes (for 45h/47h/48h/49h/A5h/A9h). */
 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && !PCFXAudioPlayImmed &&
    status == CDDASTATUS_PLAYING && cd.command_buffer[0] != 0xD8 && cd.command_buffer[0] != 0xD9)
 {
  PCFXBlockingAudioPlay = true;
  if(PCFX_ShouldEmulateSeek())
   pcfx_head_pos = lba;
  return;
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
 uint32 lba = 0;
 uint8 asc = 0;

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  if(cdb[1] & ~0x01)
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
  /* Firmware $78C3: D8h rejects TNO == last_track + 1 with END OF VOLUME (25h). */
  if(!PCFXDecodeTypeAddress(cdb, 10, true, false, false, &lba, &asc))
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
   return;
  }
 }
 else
 {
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
 uint32 lba = 0;
 uint8 asc = 0;

 if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
 {
  CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
  return;
 }

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  /* Firmware $6F48: reject invalid play modes 6, 7 or reserved upper bits of cdb[1]. */
  if((cdb[1] & 0xF8) || (cdb[1] & 0x07) >= 6)
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
  if(!PCFXDecodeTypeAddress(cdb, 10, true, false, true, &lba, &asc))
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
   return;
  }
 }
 else
 {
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
 }

 const uint8 play_mode_field = cdb[1] & 0x7;
 switch(play_mode_field)
 {
   case 0x00: cdda.PlayMode = PLAYMODE_SILENT;
	      break;

   case 0x01: cdda.PlayMode = PLAYMODE_MONO_LEFT;
	      break;

   case 0x02: cdda.PlayMode = PLAYMODE_MONO_RIGHT;
	      break;

   case 0x04: cdda.PlayMode = PLAYMODE_LOOP;
	      break;

   default:   cdda.PlayMode = PLAYMODE_NORMAL;
	      break;
 }
 const bool from_pause = cdda.CDDAStatus == CDDASTATUS_PAUSED;
 cdda.CDDAStatus = CDDASTATUS_PLAYING;
 cdda.AudioCompleted = false;

 read_sec_end = lba;

 /* Mode 5: block STATUS until playback completes (or ABORT). */
 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && play_mode_field == 0x05)
 {
  PCFXBlockingAudioPlay = true;
  if(from_pause && PCFX_ShouldDelayCommandSeek())
   PCFXAudioDelay = PCFX_MSToClocks(78.0f);
  return;
 }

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
	uint32 lba = 0;
	uint8 asc = 0;
	const uint16 length = MDFN_de16msb(cdb + 0x7);

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[6])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(!PCFXDecodeTypeAddress(cdb, 10, false, false, false, &lba, &asc))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
			return;
		}
	}
	else
		lba = MDFN_de32msb(cdb + 0x2);

	DoPABase(lba, length);
}



/********************************************************
*							*
*	SCSI-2 CD Command 0xA5 - PLAY AUDIO(12) 	*
*				  			*
********************************************************/
static void DoPA12(const uint8 *cdb)
{
	uint32 lba = 0;
	uint8 asc = 0;
	const uint32 length = MDFN_de32msb(cdb + 0x6);

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[10])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(!PCFXDecodeTypeAddress(cdb, 12, false, false, false, &lba, &asc))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
			return;
		}
	}
	else
		lba = MDFN_de32msb(cdb + 0x2);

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
	PCFXEndReadAhead();
	read_sec = read_sec_start = lba_start;
	read_sec_end = lba_end;

	cdda.CDDAStatus = CDDASTATUS_PLAYING;
	cdda.PlayMode = PLAYMODE_NORMAL;

	PCFX_SetAudioSeekDelay((uint32)lba_start, STATUS_GOOD, 0x00);
}



static void DoPATI(const uint8 *cdb)
{
	// "Boundary Gate" uses this command. Firmware $4C29-$4CD5.
	const int StartTrack = cdb[4];
	const int StartIndex = cdb[5];
	const int EndTrack = cdb[7];
	const int EndIndex = cdb[8];

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[2] || cdb[3] || cdb[6] || cdb[9])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(StartIndex > 99 || EndIndex > 99)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
	}

	if(!StartTrack || StartTrack < toc.first_track || StartTrack > toc.last_track)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}
	if(!EndTrack || EndTrack < toc.first_track || EndTrack > toc.last_track + 1 || EndTrack < StartTrack)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	uint32 start_lba = toc.tracks[StartTrack].lba;
	uint32 end_lba;

	if(EndTrack == StartTrack)
	{
		if(EndIndex < StartIndex)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(EndIndex == StartIndex)
		{
			SendStatusAndMessage(STATUS_GOOD, 0x00);
			return;
		}
		/* EndIndex > StartIndex on same track: play through end of StartTrack. */
		end_lba = (StartTrack == toc.last_track) ? toc.tracks[100].lba : toc.tracks[StartTrack + 1].lba;
	}
	else
	{
		end_lba = (EndTrack == toc.last_track + 1) ? toc.tracks[100].lba : toc.tracks[EndTrack].lba;
	}

	if(end_lba < start_lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	DoPABase(start_lba, end_lba - start_lba);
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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && length &&
	   (uint64)lba + (uint64)length > (uint64)toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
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
		PCFXEndReadAhead();
		read_sec = read_sec_start = lba;
		read_sec_end = read_sec_start + length;

		cdda.CDDAStatus = CDDASTATUS_PLAYING;
		cdda.PlayMode = PLAYMODE_NORMAL;
		cdda.AudioCompleted = false;
	}

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && !PCFXAudioPlayImmed)
	{
		PCFXBlockingAudioPlay = true;
		if(PCFX_ShouldEmulateSeek())
			pcfx_head_pos = lba;
		return;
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
	{
		cdda.CDDAStatus = CDDASTATUS_PAUSED;
		cdda.PauseType = 1;
	}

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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && sc &&
	   (uint64)sa + (uint64)sc > (uint64)toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	if((track = TOC_FindTrackByLBA(&toc, sa)) == 0)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
		return;
	}

	/* Density 0x82: raw 2352-byte CD-DA audio stream reads (firmware $5F98-$611C). */
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXMode.scsi2 && PCFXMode.density == 0x82)
	{
		if(cdda.CDDAStatus != CDDASTATUS_PLAYING && cdda.CDDAStatus != CDDASTATUS_PAUSED)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_CMD_SEQ);
			return;
		}
		if(toc.tracks[track].control & 0x04)
		{
			PCFXSetSenseInfo(sa);
			CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_AUDIO_TRACK);
			return;
		}
	}
	else if(!((toc.tracks[track].control) & 0x4))
	{
		PCFXSetSenseInfo(sa);
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK);
		return;
	}

	// Case for READ(10) and READ(12) where sc == 0, and sa == toc.tracks[100].lba
	if(!sc && sa == toc.tracks[100].lba)
	{
		CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR);
		return;
	}
 
	if(sc && WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && !(PCFXRAValid && sa >= PCFXRAStart && sa < PCFXRAStart + PCFXReadAheadGot()) &&
	   PCFXRunInBad(sa))
	{
		PCFXEndReadAhead();
		PCFXSetSenseInfo(sa);
		cdda.CDDAStatus = CDDASTATUS_STOPPED;
		PCFX_DeferCC((PCFXMode.retry + 1) * PCFX_RETRY_FIELDS * PCFX_FIELD_MS, SENSEKEY_MEDIUM_ERROR, NSE_HEADER_READ_ERROR, 0);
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
			if(PCFXRAValid)
			{
				const uint32 got = PCFXReadAheadGot();
				if(sa >= PCFXRAStart && sa < PCFXRAStart + got)
				{
					buffered = true;
					PCFXBufferedLeft = (int32)(PCFXRAStart + got - sa);
				}
				PCFXEndReadAhead();
			}
			PCFXEccStalled = false;
			/* A read served wholly from the drive's read-ahead buffer answers immediately without spinning up
			 * the disc (FE_game hwtest4 S15, console 2026-12-12: after 2/6/9/12 s idle, LBA+1 answered in
			 * 30..34 ms with 1st byte in 6..7 ms; also diagnostic disc D5: 6..8 ms after 5..30 s idle). */
			if(!(buffered && SectorCount <= (uint32)PCFXBufferedLeft))
				land += PCFXStartMotor();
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
 uint32 sa = 0;
 uint8 asc = 0;
 const uint32 sc = MDFN_de16msb(cdb + 0x7);

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  if(cdb[1] || cdb[6])
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
  if(!PCFXDecodeTypeAddress(cdb, 10, false, false, false, &sa, &asc))
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
   return;
  }
 }
 else
  sa = MDFN_de32msb(cdb + 0x2);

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
 uint32 sa = 0;
 uint8 asc = 0;
 const uint32 sc = MDFN_de32msb(cdb + 0x6);

 if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
 {
  if(cdb[1] || cdb[10])
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
   return;
  }
  if(!PCFXDecodeTypeAddress(cdb, 12, false, false, false, &sa, &asc))
  {
   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
   return;
  }
 }
 else
  sa = MDFN_de32msb(cdb + 0x2);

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
	uint32 len = MDFN_de16msb(cdb + 0x7);

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(PCFXMode.scsi2 && PCFXMode.density == 0x82)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_CMD_SEQ);
			return;
		}
		if(cdb[1] || cdb[6])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(lba >= toc.tracks[100].lba || (len && (uint64)lba + (uint64)len > (uint64)toc.tracks[100].lba))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
			return;
		}
		const int64 cap_sectors = PCFX_ReadAheadSectors();
		if(cap_sectors > 0 && len > 0)
		{
			const uint32 fill = (len < (uint32)cap_sectors) ? len : (uint32)cap_sectors;
			PCFXRAValid = true;
			PCFXRAStart = lba;
			PCFXRATime = monotonic_timestamp - (int64)fill * (int64)PCFX_SectorClocks();
			PCFXIdleClocks = 0;
		}
		else
		{
			PCFXRAValid = false;
		}
		if(len <= (uint32)cap_sectors)
			SendStatusAndMessage(STATUS_CONDITION_MET, 0x00);
		else
			SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	if(lba >= toc.tracks[100].lba)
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
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		const int track = TOC_FindTrackByLBA(&toc, lba);
		if(track == 0)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_END_OF_VOLUME);
			return;
		}
		/* Firmware $68AE-$6920: in audio state (playing/paused/scanning), SEEK performs an
		 * audio seek (D8h); otherwise a data-track seek (failing with 1Dh on audio tracks). */
		if(cdda.CDDAStatus != CDDASTATUS_STOPPED)
		{
			if(toc.tracks[track].control & 0x04)
			{
				PCFXSetSenseInfo(lba);
				CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_AUDIO_TRACK);
				return;
			}
			cdda.CDDAReadPos = 588;
			read_sec = read_sec_start = lba;
			read_sec_end = toc.tracks[100].lba;
			cdda.CDDAStatus = CDDASTATUS_PAUSED;
			cdda.PauseType = 2;
			PCFX_SetSeekStatusDelay(lba, STATUS_GOOD, 0x00);
			return;
		}
		if(!(toc.tracks[track].control & 0x04))
		{
			PCFXSetSenseInfo(lba);
			CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_DATA_TRACK);
			return;
		}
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
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && (cdb[4] || cdb[5]))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}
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
	uint32 lba = 0;
	uint8 asc = 0;

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdb[1] || cdb[6] || cdb[7] || cdb[8])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(!PCFXDecodeTypeAddress(cdb, 10, false, false, false, &lba, &asc))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
			return;
		}
	}
	else
		lba = MDFN_de32msb(cdb + 0x2);

	DoSEEKBase(lba);
}

static char PCFXDecodeISRCChar(uint8 v)
{
	v &= 0x3F;
	if(v <= 9)
		return (char)('0' + v);
	if(v >= 0x11 && v <= 0x2A)
		return (char)('A' + (v - 0x11));
	return '0';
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

	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if((cdb[1] & ~0x02) || (cdb[2] & ~0x40) || cdb[4] || cdb[5])
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
	}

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

	if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
		data_in[offset++] = 0x11;	// Audio play operation in progress
	else if(cdda.CDDAStatus == CDDASTATUS_PAUSED)
		data_in[offset++] = 0x12;	// Audio play operation paused
	else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		/* Firmware $72A2-$72BD: returns 0x13 once after playback completes, then 0x15. */
		if(cdda.AudioCompleted)
		{
			data_in[offset++] = 0x13;
			cdda.AudioCompleted = false;
		}
		else
			data_in[offset++] = 0x15;
	}
	else
		data_in[offset++] = 0x13;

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
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			{
				/* Firmware $73C9 converts Track & Index from BCD to binary (0xAA leadout stays 0xAA). */
				data_in[offset++] = (SubQBuf[1] == 0xAA) ? 0xAA : BCD_to_U8(SubQBuf[1]);
				data_in[offset++] = BCD_to_U8(SubQBuf[2]);
			}
			else
			{
				data_in[offset++] = SubQBuf[1]; // Track
				data_in[offset++] = SubQBuf[2]; // Index
			}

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
				/* Firmware $76C9-$76F5: negative relative LBA in Index 00 pregap is 32-bit two's complement. */
				if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && SubQBuf[2] == 0x00 && tmp_lba != 0)
					tmp_lba = (uint32)(-(int32)tmp_lba);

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
			uint8 *SubQMCN = cd.SubQBuf[QMode_MCN];
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && (SubQMCN[0] & 0x0F) == QMode_MCN)
			{
				data_in[offset++] = 0x80;	// MCVal = 1
				for(int i = 0; i < 13; i++)
				{
					uint8 b = SubQMCN[1 + (i >> 1)];
					uint8 nib = (i & 1) ? (b & 0x0F) : ((b >> 4) & 0x0F);
					data_in[offset++] = (uint8)('0' + (nib <= 9 ? nib : 0));
				}
				data_in[offset++] = 0x00;
				data_in[offset++] = 0x00;
			}
			else
			{
				data_in[offset++] = 0x00;	// MCVal and reserved.
				for(uint_fast8_t i = 0; i < 15; i++)
					data_in[offset++] = 0x00;
			}
		}
		// Track ISRC
		if(!DataFormat || DataFormat == 0x03)
		{
			if(DataFormat == 0x03)
			{
				uint8 *SubQBuf = cd.SubQBuf[QMode_Time];
				data_in[offset++] = ((SubQBuf[0] & 0x0F) << 4) | ((SubQBuf[0] & 0xF0) >> 4); // Control/adr
				data_in[offset++] = TrackNum;
				data_in[offset++] = 0x00;		// Reserved.
			}
			uint8 *SubQISRC = cd.SubQBuf[QMode_ISRC];
			if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && (SubQISRC[0] & 0x0F) == QMode_ISRC)
			{
				data_in[offset++] = 0x80; // TCVal = 1
				/* 5 x 6-bit chars packed into bytes 1..4 (30 bits + 2 zero bits) */
				uint32 bits = ((uint32)SubQISRC[1] << 24) | ((uint32)SubQISRC[2] << 16) |
				              ((uint32)SubQISRC[3] << 8) | (uint32)SubQISRC[4];
				for(int i = 0; i < 5; i++)
					data_in[offset++] = (uint8)PCFXDecodeISRCChar((uint8)((bits >> (26 - i * 6)) & 0x3F));
				/* 7 BCD digits in bytes 5..8 (high nibble of byte 5 .. high nibble of byte 8) */
				for(int i = 0; i < 7; i++)
				{
					uint8 b = SubQISRC[5 + (i >> 1)];
					uint8 nib = (i & 1) ? (b & 0x0F) : ((b >> 4) & 0x0F);
					data_in[offset++] = (uint8)('0' + (nib <= 9 ? nib : 0));
				}
				data_in[offset++] = 0x00;
				data_in[offset++] = 0x00;
				data_in[offset++] = 0x00;
			}
			else
			{
				data_in[offset++] = 0x00; // TCVal and reserved
				for(uint_fast8_t i = 0; i < 15; i++)
					data_in[offset++] = 0x00;
			}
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

	/* Firmware $6F98: cdb[1] == 0 returns STATUS_GOOD directly without entering DATA_IN. */
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && alloc_size == 0)
	{
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	memset(data_in, 0x00, 10);

	if(cdda.CDDAStatus == CDDASTATUS_PAUSED)
		data_in[0] = (WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && cdda.PauseType == 1) ? 1 : 2;	// 1 = Still (DAh), 2 = Pause (D8h)
	else if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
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

	/* The first DDh after CD-DA has played to its end (PCFX_CD_SUBQ_HANG, docs/cd-hang.md): the bus stays in COMMAND, half way through
	 * DATA IN, or in STATUS. */
	if(PCFXAudioRanOut && data_in[0] == 3 && WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		PCFXAudioRanOut = false;
		PCFXCDTRACE("READ SUB Q after the audio's end (hang: %d)", pcfx_env.cd_subq_hang);
		if(pcfx_env.cd_subq_hang)
		{
			PCFXHung = true;
			if(pcfx_env.cd_subq_hang == 2)
			{
				DoSimpleDataIn(data_in, alloc_size / 2);
				cd.data_transfer_done = false;
			}
			else if(pcfx_env.cd_subq_hang == 3)
			{
				ChangePhase(PHASE_STATUS);
				PCFXReqWait = -1;
				SetREQ(false);
			}
			return;
		}
	}
	else if(data_in[0] != 3)
		PCFXAudioRanOut = false;

	DoSimpleDataIn(data_in, alloc_size);
}

static void DoTESTUNITREADY(const uint8 *cdb)
{
	SendStatusAndMessage(STATUS_GOOD, 0x00);
}

static void DoNEC_PAUSE(const uint8 *cdb)
{
	if(cdda.CDDAStatus != CDDASTATUS_STOPPED)
	{
		cdda.CDDAStatus = CDDASTATUS_PAUSED;
		cdda.PauseType = 1;	// Still
		SendStatusAndMessage(STATUS_GOOD, 0x00);
	}
	else
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
	}
}

static void DoNEC_SCAN(const uint8 *cdb)
{
	uint32 sector_tmp = 0;
	uint8 asc = 0;

	/* Firmware $6E95-$6F25:
	 *  - requires audio play/pause/scan state, else NOT AUDIO PLAY STATE (2Ch)
	 *  - validates NEC TYPE address with TNO=00 allowed (00:02:00 reverse scan target)
	 *  - cdb[1] bit 0 = direction (0=fwd, 1=rev), bit 1 = speed (0=low, 1=high)
	 *  - cdb[1] == 0x00 IS valid (low-speed forward scan) */
	if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
	{
		if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_AUDIO_NOT_PLAYING);
			return;
		}
		if(cdb[1] & ~0x03)
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		}
		if(!PCFXDecodeTypeAddress(cdb, 10, true, true, true, &sector_tmp, &asc))
		{
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, asc);
			return;
		}

		const bool reverse = (cdb[1] & 0x01) != 0;
		/* Firmware $6EB1-$6EEB: if target is already behind scan direction, return GOOD without scanning. */
		if((!reverse && read_sec >= sector_tmp) || (reverse && read_sec <= sector_tmp))
		{
			SendStatusAndMessage(STATUS_GOOD, 0x00);
			return;
		}

		cdda.ScanMode = cdb[1] & 0x03;
		cdda.scan_sec_end = sector_tmp;
		cdda.CDDAStatus = CDDASTATUS_SCANNING;
		SendStatusAndMessage(STATUS_GOOD, 0x00);
		return;
	}

	switch (cdb[9] & 0xc0)
	{
		default:
			CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			return;
		case 0x00:
			sector_tmp = (cdb[3] << 16) | (cdb[4] << 8) | cdb[5];
		break;
		case 0x40:
			sector_tmp = AMSF_to_LBA(BCD_to_U8(cdb[2]), BCD_to_U8(cdb[3]), BCD_to_U8(cdb[4]));
		break;
		case 0x80:
		{
			uint8 track;
			if(!BCD_to_U8_check(cdb[2], &track) || track > toc.last_track + 1)
			{
				CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
				return;
			}
			sector_tmp = (track == 0) ? 0 : toc.tracks[(track == toc.last_track + 1) ? 100 : track].lba;
		}
		break;
	}

	cdda.ScanMode = cdb[1] & 0x3;
	cdda.scan_sec_end = sector_tmp;

	if(cdda.CDDAStatus != CDDASTATUS_STOPPED)
	{
		cdda.CDDAStatus = CDDASTATUS_SCANNING;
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
 { 0x01, SCF_REQUIRES_MEDIUM, DoREZEROUNIT, "Rezero Unit" },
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

/* Of a level, not of a difference: what those lose to rounding adds up. */
static inline int32 scale_cdda(int32 v)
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

static void PCFXGiveUpSector(uint32 lba)
{
    SCSI_FIFO_Flush(din);
    cd.data_transfer_done = false;
    CDReadTimer = 0;
    PCFXIncECCErrorCount();
    PCFXSetSenseInfo(lba);
    PCFX_DeferCC((PCFXMode.retry + 1) * PCFX_RETRY_FIELDS * PCFX_FIELD_MS, SENSEKEY_MEDIUM_ERROR, 0x11, 0x00);
}

/* A command whose firmware latency has elapsed: apply firmware $0A4E -> $465B precedence, then run it. */
static void PCFXRunDeferredCommand(void)
{
	const uint8 cmd = PCFXCmdCdb[0];
	const int32 cdb_len = RequiredCDBLen[cmd >> 4];
	const bool media_address = (cmd == 0x08 || cmd == 0x28 || cmd == 0xA8 || cmd == 0x44 ||
	                            cmd == 0x0B || cmd == 0x2B || cmd == 0x34);

	/* 1. UNIT ATTENTION (29h reset / 28h disc change) before unknown-opcode and tray/disc checks
	 *    for all opcodes except 12h (INQUIRY), 0Dh (NOP), and 03h (REQUEST SENSE). */
	if(cmd != 0x12 && cmd != 0x03 && cmd != 0x0D)
	{
		if(PCFXUnitAttention)
		{
			PCFXUnitAttention = false;
			PCFXCDTRACE("UNIT ATTENTION after bus reset");
			CommandCCError(SENSEKEY_UNIT_ATTENTION, NSE_UNIT_ATTENTION_RESET);
			return;
		}
		if(cd.DiscChanged)
		{
			cd.DiscChanged = false;
			PCFXCDTRACE("UNIT ATTENTION disc changed");
			CommandCCError(SENSEKEY_UNIT_ATTENTION, NSE_DISC_CHANGED);
			return;
		}
	}

	/* 2. Unknown opcode check. */
	if(!PCFXCmdFunc)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_COMMAND);
		return;
	}

	/* 3. Control byte bits 0..5 ($498E, $49A3: ONI A, $3F) on every command. */
	if(PCFXCmdCdb[cdb_len - 1] & 0x3F)
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	/* 4. LUN != 0 ($469F/$49C7) on every command except 12h (INQUIRY) and 0Dh (NOP). */
	if(cmd != 0x12 && cmd != 0x0D && (PCFXCmdCdb[1] & 0xE0))
	{
		CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
		return;
	}

	/* 5. Tray open / No disc checks for medium-requiring commands. */
	if(TrayOpen && (PCFXCmdFlags & SCF_REQUIRES_MEDIUM))
	{
		CommandCCError(SENSEKEY_NOT_READY, NSE_TRAY_OPEN);
		return;
	}
	if(!Cur_CDIF && (PCFXCmdFlags & SCF_REQUIRES_MEDIUM))
	{
		CommandCCError(SENSEKEY_NOT_READY, NSE_NO_DISC);
		return;
	}

	/* 6. Post-reset drive initialisation gating. */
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
		if(cmd == 0xDE && pcfx_env.cd_hang_starting)
		{
			PCFXHung = true;	/* docs/cd-hang.md */
			fprintf(stderr, "[SCSICD] the drive hangs: GET DIR INFO while it starts up after a reset (PCFX_CD_HANG=off: it does not)\n");
			return;
		}
		PCFXCDTRACE("drive still initialising after reset: DRIVE NOT READY");
		CommandCCError(SENSEKEY_NOT_READY, NSE_DRIVE_NOT_READY);
		return;
	}

	/* Clear 42h audio-completed latch on any non-42h/DDh/DEh command (firmware $72A2-$72BD). */
	if(cmd != 0x42 && cmd != 0xDD && cmd != 0xDE)
		cdda.AudioCompleted = false;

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

	if(cdda.CDDAStatus != CDDASTATUS_STOPPED)
		PCFXIdleClocks = 0;		/* playing, scanning or paused: the stop timer does not run (PCFXSpinDownClocks) */
	else if(PCFXIdleClocks < PCFX_MOTOR_STOPPED)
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
						case PLAYMODE_MONO_LEFT:
						case PLAYMODE_MONO_RIGHT:
							cdda.CDDAStatus = CDDASTATUS_STOPPED;
							cdda.AudioCompleted = true;
							PCFXAudioRanOut = true;
						break;
						case PLAYMODE_INTERRUPT:
							cdda.CDDAStatus = CDDASTATUS_STOPPED;
							cdda.AudioCompleted = true;
							PCFXAudioRanOut = true;
							CDIRQCallback(SCSICD_IRQ_DATA_TRANSFER_DONE);
						break;
						case PLAYMODE_LOOP:
							read_sec = read_sec_start;
						break;
					}

					// If CDDA playback is stopped, break out of our while(CDDADiv ...) loop and don't play any more sound!
					if(cdda.CDDAStatus == CDDASTATUS_STOPPED)
					{
						if(PCFXBlockingAudioPlay)
						{
							PCFXBlockingAudioPlay = false;
							SendStatusAndMessage(STATUS_GOOD, 0x00);
						}
						break;
					}
				}

				// Don't play past the user area of the disc.
				if(read_sec >= toc.tracks[100].lba)
				{
					cdda.CDDAStatus = CDDASTATUS_STOPPED;
					cdda.AudioCompleted = true;
					if(PCFXBlockingAudioPlay)
					{
						PCFXBlockingAudioPlay = false;
						SendStatusAndMessage(STATUS_GOOD, 0x00);
					}
					break;
				}
				if(TrayOpen)
				{
					cdda.CDDAStatus = CDDASTATUS_STOPPED;
					if(PCFXBlockingAudioPlay)
					{
						PCFXBlockingAudioPlay = false;
						CommandCCError(SENSEKEY_NOT_READY, NSE_TRAY_OPEN);
					}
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
					const int64 step = (cdda.ScanMode & 2) ? 24 : 6;

					if(cdda.ScanMode & 1)
					{
						tmp_read_sec -= step;
						if(tmp_read_sec < (int64)cdda.scan_sec_end)
							tmp_read_sec = cdda.scan_sec_end;
					}
					else
					{
						tmp_read_sec += step;
						if(tmp_read_sec > (int64)cdda.scan_sec_end)
							tmp_read_sec = cdda.scan_sec_end;
					}
					read_sec = (uint32)tmp_read_sec;
				}
				else
					read_sec++;

			} // End    if(CDDAReadPos == 588)

			// If the last valid sub-Q data decoded indicate that the corresponding sector is a data sector, don't output the
			// current sector as audio.
			sample[0] = sample[1] = 0;

			if(!(cd.SubQBuf_Last[0] & 0x40) && cdda.PlayMode != PLAYMODE_SILENT)
			{
				if(cdda.PlayMode == PLAYMODE_MONO_LEFT)
				{
					int32 s = (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + 0] * cdda.OutPortVolumeCache[0]) >> 16;
					sample[0] += s;
					sample[1] += s;
				}
				else if(cdda.PlayMode == PLAYMODE_MONO_RIGHT)
				{
					int32 s = (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + 1] * cdda.OutPortVolumeCache[1]) >> 16;
					sample[0] += s;
					sample[1] += s;
				}
				else
				{
					sample[0] += (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + cdda.OutPortChSelectCache[0]] * cdda.OutPortVolumeCache[0]) >> 16;
					sample[1] += (cdda.CDDASectorBuffer[cdda.CDDAReadPos * 2 + cdda.OutPortChSelectCache[1]] * cdda.OutPortVolumeCache[1]) >> 16;
				}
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
				PCFX_RawAudio_AddDelta(cdda_mixer, synthtime, scale_cdda(sample[0]) - scale_cdda(cdda.last_sample[0]), scale_cdda(sample[1]) - scale_cdda(cdda.last_sample[1]));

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
				PCFX_RawAudio_AddDelta(cdda_mixer, synthtime, -scale_cdda(cdda.last_sample[0]), -scale_cdda(cdda.last_sample[1]));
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
		if(CDReadTimer <= 0 && (pcfx_env.cd_stall_count || pcfx_env.cd_bad_count || pcfx_env.cd_hang_count || PCFXHung) && WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
		   PCFXStallSector(SectorAddr))
			return;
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
				else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD && PCFXMode.scsi2 && PCFXMode.density == 0x82)
				{
					/* Density 0x82: raw 2352-byte CD-DA audio stream reads (firmware $5F98-$611C). */
					if(toc.tracks[TOC_FindTrackByLBA(&toc, SectorAddr)].control & 0x4)
					{
						SCSI_FIFO_Flush(din);
						cd.data_transfer_done = false;
						PCFXSetSenseInfo(SectorAddr);
						CommandCCError(SENSEKEY_MEDIUM_ERROR, NSE_NOT_AUDIO_TRACK);
					}
					else
					{
						memcpy(cd.SubPWBuf, tmp_read_buf + 2352, 96);
						SCSI_FIFO_Write(din, tmp_read_buf, 2352);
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
							CDReadTimer += PCFX_SpinSectorClocks();
							if(CDReadTimer <= 0) CDReadTimer = 1;
						}
						else
							cd.data_transfer_done = true;
					}
				}
				else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
				        !(toc.tracks[TOC_FindTrackByLBA(&toc, SectorAddr)].control & 0x4))
				{
					/* A READ may not run from a data track into an audio track. */
					SCSI_FIFO_Flush(din);
					cd.data_transfer_done = false;
					PCFXCDTRACE("LBA %u: READ reached an audio track", SectorAddr);
					PCFXSetSenseInfo(SectorAddr);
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
					PCFXIncECCErrorCount();
					PCFXSetSenseInfo(SectorAddr);
					PCFX_DeferCC((PCFXMode.retry + 1) * PCFX_RETRY_FIELDS * PCFX_FIELD_MS, SENSEKEY_MEDIUM_ERROR, 0x11, 0x00);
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
                    else if(!PCFXSectorView(&PCFXMode, tmp_read_buf, &payload_off, &payload_size))
                    {
                        SCSI_FIFO_Flush(din);
                        cd.data_transfer_done = false;
                        CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
                        return;
                    }
                    if(pcfx_env.xa_dropout_count && WhichSystem == SCSICD_PCFX && !PCFXLegacyCD &&
                       payload_off == 24 && payload_size == 2324)
                        PCFXDropXAPayload(tmp_read_buf, SectorAddr);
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


/* Continuous subcode pins (SCOR ~150 Hz / WFCK ~14.7 kHz at 2x) even during data/idle
 * when a disc is loaded (DSLogic capture: SCOR/WFCK run continuously whenever disc is spinning). */
static inline void RunSubcodeIdle(int32 run_time)
{
	if(WhichSystem != SCSICD_PCFX || PCFXLegacyCD || !CDStuffSubchannels || !Cur_CDIF || TrayOpen)
		return;
	if(cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING)
		return;
	if(PCFXIdleClocks > PCFXSpinDownClocks())
		return;

	/* 2x speed: 150 sectors/s * 98 subcode bytes/sector = 14700 bytes/s (~1461 clocks @ 21.477 MHz). */
	const int32 step_clocks = (int32)(System_Clock / 14700U);
	if(step_clocks <= 0)
		return;

	PCFXSubcodeAcc += run_time;
	while(PCFXSubcodeAcc >= step_clocks)
	{
		PCFXSubcodeAcc -= step_clocks;
		const int subindex = PCFXSubcodePos - 2;
		CDStuffSubchannels((subindex >= 0) ? cd.SubPWBuf[subindex] : 0x00, subindex);
		if(++PCFXSubcodePos >= 98)
			PCFXSubcodePos = 0;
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
	RunSubcodeIdle(run_time);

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
		{
			PCFXSelWait = PCFXSelOK = 0;
			PCFXSelTimer = 0;
		}
		else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
		{
			/* Firmware $45B0-$45EC: drive target ID is 2 (bit mask 0x04).
			 * Ignore SEL if target bit 0x04 is not set, or if >1 initiator bit is set.
			 * If 0 initiator bits are set, C4CBh = C4CCh (2) -> RESERVE/RELEASE returns 2Fh. */
			const uint8 db = DB_signal;
			if(!(db & 0x04))
			{
				PCFXSelWait = PCFXSelOK = 0;
			}
			else
			{
				const uint8 init_bits = db & ~0x04;
				int init_count = 0;
				uint8 init_id = 2;
				for(uint8 b = 0; b < 8; b++)
				{
					if(init_bits & (1u << b))
					{
						init_count++;
						init_id = b;
					}
				}
				if(init_count > 1)
				{
					PCFXSelWait = PCFXSelOK = 0;
				}
				else if(PCFXSelTick() && !PCFXSelOK &&
				        (cdda.CDDAStatus == CDDASTATUS_PLAYING || cdda.CDDAStatus == CDDASTATUS_SCANNING))
				{
					PCFXSelWait = 1;
				}
				else if(!PCFXSelOK && PCFXSelTimer == 0 && (PCFXSelTimer = PCFXSelBsyClocks()) > 0)
				{
					/* answers when the timer is over, see below */
				}
				else if(!PCFXSelOK && PCFXSelTimer > 0 && (PCFXSelTimer -= run_time) > 0)
				{
				}
				else
				{
					PCFXSelTimer = 0;
					PCFXSelWait = PCFXSelOK = 0;
					PCFXInitiatorID = (init_count == 1) ? init_id : 2;
					/* Firmware $45F5: if ATN is asserted with SEL, enter MESSAGE OUT before COMMAND. */
					if(ATN_signal)
					{
						PCFXMsgOutResumePhase = PHASE_COMMAND;
						ChangePhase(PHASE_MESSAGE_OUT);
					}
					else
						ChangePhase(PHASE_COMMAND);
				}
			}
		}
		else
		{
			PCFXSelWait = PCFXSelOK = 0;
			ChangePhase(PHASE_COMMAND);
		}
	}
	else if(ATN_signal && CurrentPhase != PHASE_MESSAGE_OUT && !REQ_signal && !ACK_signal)
	{
		PCFXMsgOutResumePhase = CurrentPhase;
		ChangePhase(PHASE_MESSAGE_OUT);
	}
	else 
	{
		switch(CurrentPhase)
		{
		  case PHASE_COMMAND:
			if(PCFXReqWait == 0 && !REQ_signal && !ACK_signal && !PCFXCmdWaitingForExec)
			{
			 PCFXReqWait = -1;
			 SetREQ(true);
			}
			if(REQ_signal && ACK_signal)	// Data bus is valid nowww
			{
			 cd.command_buffer[cd.command_buffer_pos++] = DB_signal;
			 SetREQ(false);
			}

			if(!REQ_signal && !ACK_signal && cd.command_buffer_pos && !PCFXCmdWaitingForExec)	// Received at least one byte, what should we do?
			{
			 if(cd.command_buffer_pos == RequiredCDBLen[cd.command_buffer[0] >> 4])
			 {
			  const SCSICH *cmd_info_ptr;

			   cmd_info_ptr = PCFXCommandDefs;
			  while(cmd_info_ptr->pretty_name && cmd_info_ptr->cmd != cd.command_buffer[0])
			   cmd_info_ptr++;

			  if(KING_PIOBusWedgedNow())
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
			  else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			  {
			   const uint8 op = cd.command_buffer[0];
			   const int32 cdb_len = RequiredCDBLen[op >> 4];

			   if(PCFXCDTrace)
			   {
			    fprintf(stderr, "[CD] f%lld cdb:", (long long)(monotonic_timestamp / 358995));
			    for(int q = 0; q < cdb_len; q++) fprintf(stderr, " %02x", cd.command_buffer[q]);
			    fprintf(stderr, "  (%s)\n", cmd_info_ptr->pretty_name ? cmd_info_ptr->pretty_name : "UNKNOWN");
			   }

			   PCFXCmdWaitingForExec = true;

			   if(PCFXHangCommand(op))
			   {
			    PCFXHung = true;
			    PCFXCmdTimer = 0;
			    PCFXReqWait = -1;
			   }
			   else if(op == 0x12 || op == 0x03 || op == 0x0D)
			   {
			    /* Immediate commands (no UA consumption, no firmware delay):
			     * still check Control byte bits 0..5 ($498E) and LUN != 0 (for 03h). */
			    if(cd.command_buffer[cdb_len - 1] & 0x3F)
			     CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			    else if(op == 0x03 && (cd.command_buffer[1] & 0xE0))
			     CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_PARAMETER);
			    else
			     cmd_info_ptr->func(cd.command_buffer);
			   }
			   else
			   {
			    /* Defer through PCFXRunDeferredCommand() which enforces exact firmware precedence:
			     * UA (29h/28h) -> Unknown Opcode -> Control/LUN -> Tray/Disc -> InitTimer -> Handler. */
			    memcpy(PCFXCmdCdb, cd.command_buffer, sizeof(PCFXCmdCdb));
			    PCFXCmdFunc = cmd_info_ptr->pretty_name ? cmd_info_ptr->func : NULL;
			    PCFXCmdFlags = cmd_info_ptr->pretty_name ? cmd_info_ptr->flags : 0;
			    {
			     const bool rd = op == 0x08 || op == 0x28 || op == 0xA8;
			     PCFXCmdTimer = PCFX_MSToClocks((rd ? (PCFX_CDR() ? PCFX_READ_LATENCY_FIELDS : 0.0f) : PCFXLatencyFields()) * PCFX_FIELD_MS);
			    }
			    if(PCFXCmdTimer < 1)
			     PCFXCmdTimer = 1;
			   }
			   cd.command_buffer_pos = 0;
			  }
			  else if(cmd_info_ptr->pretty_name == NULL)	// Command not found!
			  {
			   CommandCCError(SENSEKEY_ILLEGAL_REQUEST, NSE_INVALID_COMMAND);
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

				cmd_info_ptr->func(cd.command_buffer);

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
			 else if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
			 {
			  if(PCFXReqWait < 0)
			   PCFXReqWait = PCFXNSToClocks(PCFX_CMD_INTER_BYTE_NS);
			 }
			 else			// Otherwise, get more data for the command!
			  SetREQ(true);
			}
			break;

		  case PHASE_DATA_OUT:
			if(REQ_signal && ACK_signal)	// Data bus is valid nowww
			{
			 if(cd.command_buffer[0] == 0x3B)
			 {
			  if(PCFXBufTransferOffset < sizeof(PCFXDriveBuf))
			   PCFXDriveBuf[PCFXBufTransferOffset++] = DB_signal;
			  cd.data_out_pos++;
			 }
			 else if(cd.data_out_pos < sizeof(cd.data_out))
			  cd.data_out[cd.data_out_pos++] = DB_signal;
			 else
			  cd.data_out_pos++;
			 SetREQ(false);
			}
			else if(!REQ_signal && !ACK_signal && cd.data_out_pos)
			{
			 if(cd.data_out_pos == cd.data_out_size)
			 {
			  cd.data_out_pos = 0;

			  if(cd.command_buffer[0] == 0x15)
			   FinishMODESELECT6(cd.data_out, cd.data_out_size);
			  else if(cd.command_buffer[0] == 0x3B)
			  {
			   PCFXBufTransferLeft = 0;
			   PCFXWriteBufDone = true;
			   SendStatusAndMessage(STATUS_GOOD, 0x00);
			  }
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
				PCFXMsgOutByte = DB_signal;
				PCFXMsgOutGotByte = true;
				SetREQ(false);
			}
			else if(!REQ_signal && !ACK_signal && PCFXMsgOutGotByte)
			{
				PCFXMsgOutGotByte = false;
				const uint8 msg = PCFXMsgOutByte;

				if(WhichSystem == SCSICD_PCFX && !PCFXLegacyCD)
				{
					/* Firmware $45EE-$4645, $484E-$4959:
					 *  0x80..0xFF (IDENTIFY) / 0x08 (NOP): accept and proceed
					 *  0x0C (BUS DEVICE RESET): hard-reset MCU (UNIT ATTENTION 29h)
					 *  0x05 (INITIATOR DETECTED ERROR): reset transfer byte index and retry
					 *  0x06 (ABORT): drop to BUS FREE without stopping background CD-DA
					 *  anything else: MESSAGE IN 0x07 (MESSAGE REJECT), then resume */
					if((msg >= 0x80) || msg == 0x08)
					{
						if(ATN_signal)
							SetREQ(true);
						else
							ChangePhase(PCFXMsgOutResumePhase);
					}
					else if(msg == 0x0C)
					{
						VirtualReset();
					}
					else if(msg == 0x05)
					{
						if(PCFXMsgOutResumePhase == PHASE_COMMAND)
							cd.command_buffer_pos = 0;
						else if(PCFXMsgOutResumePhase == PHASE_DATA_OUT)
							cd.data_out_pos = 0;
						ChangePhase(PCFXMsgOutResumePhase);
					}
					else if(msg == 0x06)
					{
						SCSI_FIFO_Flush(din);
						cd.data_out_pos = cd.data_out_size = 0;
						cd.command_buffer_pos = 0;
						SectorCount = 0;
						CDReadTimer = 0;
						PCFXCmdTimer = 0;
						PCFXDeferCCTimer = 0;
						PCFXBlockingAudioPlay = false;
						PCFX_ClearSeekDelay();
						ChangePhase(PHASE_BUS_FREE);
					}
					else
					{
						cd.message_pending = 0x07;	/* MESSAGE REJECT */
						cd.message_sent = false;
						cd_bus.DB = 0x07;
						PCFXMsgInRejectResume = true;
						ChangePhase(PHASE_MESSAGE_IN);
					}
				}
				else
				{
					SCSI_FIFO_Flush(din);
					cd.data_out_pos = cd.data_out_size = 0;
					SectorCount = 0;

					CDReadTimer = 0;
					PCFX_ClearSeekDelay();
					cdda.CDDAStatus = CDDASTATUS_STOPPED;
					ChangePhase(PHASE_BUS_FREE);
				}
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
			  if(cd.command_buffer[0] == 0x3C && PCFXBufTransferLeft > 0)
			  {
			   uint32 chunk = PCFXBufTransferLeft;
			   if(chunk > din->size)
			    chunk = din->size;
			   SCSI_FIFO_Write(din, &PCFXDriveBuf[PCFXBufTransferOffset], chunk);
			   PCFXBufTransferOffset += chunk;
			   PCFXBufTransferLeft -= chunk;
			   if(PCFXBufTransferLeft == 0)
			    cd.data_transfer_done = true;
			  }
			  else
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
		   if(PCFXReqWait == 0 && !REQ_signal && !ACK_signal && !cd.message_sent)
		   {
			PCFXReqWait = -1;
			SetREQ(true);
		   }
		   if(REQ_signal && ACK_signal)
		   {
			SetREQ(false);
			cd.message_sent = true;
		   }

		   if(!REQ_signal && !ACK_signal && cd.message_sent)
		   {
			if(PCFXMsgInRejectResume)
			{
			 PCFXMsgInRejectResume = false;
			 cd.message_sent = false;
			 ChangePhase(PCFXMsgOutResumePhase);
			 break;
			}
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

	if(PCFXSelTimer > 0 && CurrentPhase == PHASE_BUS_FREE && PCFXSelTimer < next_time)
		next_time = PCFXSelTimer;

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
		PCFXEnv_Reload();	/* init time: the drive model's knobs (tests change the environment between inits) */
		PCFXLegacyCD = pcfx_env.cd_legacy;
		PCFXCDTrace = pcfx_env.cd_trace;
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
	  SFVAR(PCFXSelTimer),
	  SFVAR(PCFXSelSeed),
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
			SFVARN(XADropoutsUsed, "pfx_xa_drop"),
			SFVARN(CDStallsUsed, "pfx_cd_stall"),
			SFVARN(PCFXHung, "pfx_hung"),
			SFVARN(PCFXAudioRanOut, "pfx_ranout"),
			SFEND
		};
		char lname[64];
		snprintf(lname, sizeof(lname), "%s_LAT", sname);
		if(load)
		{
			XADropoutsUsed = 0;
			CDStallsUsed = CDHangsUsed = 0;
			memset(CDHangSeen, 0, sizeof(CDHangSeen));
			PCFXHung = PCFXAudioRanOut = false;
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
		cd_bus.DB_initiator = 0;
		PCFXInitiatorID = 7;
		PCFXCmdWaitingForExec = false;
		PCFXMsgInRejectResume = false;
		PCFXMsgOutGotByte = false;
		PCFXBlockingAudioPlay = false;
		UpdateMPCache(0x0E);
		UpdateMPCache(0x28);
		UpdateMPCache(0x29);
		UpdateMPCache(0x2B);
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
