/* PC-FX CD drive model regression test.
 *
 * Drives mednafen/cdrom/scsicd.c over the SCSI bus like the BIOS does and
 * checks the behaviour documented in docs/cd-drive-model.md:
 *   - CUE layout: INDEX 00/01, PREGAP, single-BIN and split-BIN LBAs
 *   - DISC ID (TOC point A0 PSEC) and the MODE SELECT defaults it selects
 *   - MODE SELECT PF=0 (10-byte vendor-unique list) and PF=1 (SCSI-2)
 *   - refusal of lists/lengths the real drive does not accept
 *   - error judgement by sector header (Mode 1 EDC, Mode 2 none)
 *   - audio / pregap / no-sync sectors cannot be read as data
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../mednafen/cdrom/scsicd.h"
#include "../mednafen/cdrom/cdromif.h"
#include "../mednafen/cdrom/CDUtility.h"
#include "../mednafen/cdrom/seektime_pcfx.h"
#include "../mednafen/settings.h"

static unsigned g_magical_req_irqs;
static void irq_cb(int v)
{
	if(v == SCSICD_IRQ_MAGICAL_REQ)
	{
		/* REQ must already be visible on the bus when the rising-edge IRQ fires
		 * (KING_CDIRQ checks SCSICD_GetREQ()). */
		assert(SCSICD_GetREQ());
		g_magical_req_irqs++;
	}
}
static void ssc_cb(uint8_t a, int b) { (void)a; (void)b; }

static uint32_t ts;
/* Optional initiator stall inside DATA IN: after every g_gap_every bytes the "CPU" goes away for g_gap_clocks clocks
 * (a long KRAM copy, a header parse) without touching the drive. */
static unsigned g_gap_every, g_gap_clocks;

static void run(unsigned n) { ts += n; SCSICD_Run(ts); }
/* let the drive finish initialising after a reset (1.3 s of emulated time) */
static void settle(void) { for(int i = 0; i < 13; i++) run(2147727); }

#define PH_MASK (SCSICD_MSG_mask | SCSICD_CD_mask | SCSICD_IO_mask)

/* One complete SCSI command.  Returns the SCSI status byte. */
static int scsi(const uint8_t *cdb, unsigned cdblen, const uint8_t *out, unsigned outlen,
                uint8_t *in, unsigned inmax, unsigned *inlen)
{
	unsigned ci = 0, oi = 0, ii = 0;
	int status = -1;

	if(inlen) *inlen = 0;
	SCSICD_SetDB(0x84);	/* initiator 7 | target 2 */
	SCSICD_SetSEL(true);
	for(unsigned g = 0; g < 10000 && !SCSICD_GetBSY(); g++)
		run(100);
	SCSICD_SetSEL(false);
	SCSICD_SetDB(0);

	for(unsigned guard = 0; guard < 4000000; guard++)
	{
		run(400);
		if(!SCSICD_GetBSY() && status >= 0)
			break;
		if(!SCSICD_GetREQ())
			continue;

		const uint32_t ph = cd_bus.signals & PH_MASK;
		if(ph == SCSICD_CD_mask)		/* COMMAND */
		{
			SCSICD_SetDB(ci < cdblen ? cdb[ci] : 0);
			ci++;
		}
		else if(ph == 0)			/* DATA OUT */
		{
			SCSICD_SetDB(oi < outlen ? out[oi] : 0);
			oi++;
		}
		else if(ph == SCSICD_IO_mask)		/* DATA IN */
		{
			uint8_t b = SCSICD_GetDB();
			if(in && ii < inmax) in[ii] = b;
			ii++;
			if(g_gap_every && (ii % g_gap_every) == 0)
				run(g_gap_clocks);
		}
		else if(ph == (SCSICD_IO_mask | SCSICD_CD_mask))	/* STATUS */
			status = SCSICD_GetDB();
		/* MESSAGE IN: just acknowledge. */

		SCSICD_SetACK(true);
		run(8);
		SCSICD_SetACK(false);
		SCSICD_SetDB(0);
		run(8);
	}
	if(inlen) *inlen = ii < inmax ? ii : inmax;
	return status;
}

static uint8_t sense_key(void)
{
	uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 }, buf[32];
	unsigned n;
	memset(buf, 0, sizeof(buf));
	scsi(cdb, 6, NULL, 0, buf, sizeof(buf), &n);
	return buf[2] & 0x0F;
}

static int do_read(unsigned lba, unsigned count, uint8_t *buf, unsigned max, unsigned *got)
{
	uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	return scsi(cdb, 10, NULL, 0, buf, max, got);
}

static unsigned read_capacity_bl(void)
{
	uint8_t cdb[10] = { 0x25 }, buf[8];
	unsigned n;
	assert(scsi(cdb, 10, NULL, 0, buf, 8, &n) == 0 && n == 8);
	return (buf[4] << 24) | (buf[5] << 16) | (buf[6] << 8) | buf[7];
}

static int mode_select(int pf, const uint8_t *list, unsigned len)
{
	uint8_t cdb[6] = { 0x15, pf ? 0x10 : 0x00, 0, 0, (uint8_t)len, 0 };
	return scsi(cdb, 6, list, len, NULL, 0, NULL);
}

static int vendor_select(uint8_t b4, uint8_t retry)
{
	uint8_t l[10] = { 0, 0, 0, 0, b4, 0, 0, 0, 0, retry };
	return mode_select(0, l, 10);
}

static int scsi2_select(uint8_t density, unsigned blen)
{
	uint8_t l[12] = { 0, 0, 0, 8, density, 0, 0, 0, 0, blen >> 16, blen >> 8, blen };
	return mode_select(1, l, 12);
}

static unsigned disc_id(void)
{
	uint8_t cdb[10] = { 0xDE, 0x03, 0xA0 }, buf[64];
	unsigned n;
	cdb[8] = 64;
	assert(scsi(cdb, 10, NULL, 0, buf, sizeof(buf), &n) == 0);
	return buf[2 + 8];	/* first descriptor: PSEC */
}

static unsigned track_lba(int track)
{
	uint8_t cdb[10] = { 0xDE, 0x02, 0 }, buf[4];
	unsigned n;
	cdb[2] = (track / 10) << 4 | (track % 10);
	assert(scsi(cdb, 10, NULL, 0, buf, 4, &n) == 0);
	return (((buf[0] >> 4) * 10 + (buf[0] & 15)) * 60 + ((buf[1] >> 4) * 10 + (buf[1] & 15))) * 75 +
	       ((buf[2] >> 4) * 10 + (buf[2] & 15)) - 150;
}

/* ---- synthetic discs ---- */
static char dir[256];

static void fname(char *out, const char *leaf) { snprintf(out, 512, "%s/%s", dir, leaf); }

static void put_sector(FILE *f, int mode, unsigned lba, unsigned fill)
{
	uint8_t s[2352];
	memset(s, 0, sizeof(s));
	if(mode == 0) { memset(s, 0x11, sizeof(s)); }		/* audio */
	else if(mode == 9) { }				/* zero pregap silence, no sync */
	else
	{
		for(int i = 0; i < 2048; i++) s[16 + i] = (uint8_t)(fill + i);
		if(mode == 1) encode_mode1_sector(lba + 150, s);
		else if(mode == 2)				/* XA Form 1 */
		{
			memset(s + 16, 0, 8);			/* subheader: file/channel/submode 08 (data)/coding */
			s[18] = s[22] = 0x08;
			for(int i = 0; i < 2048; i++) s[24 + i] = (uint8_t)(fill + i);
			encode_mode2_form1_sector(lba + 150, s);
		}
		else if(mode == 3)				/* formless Mode 2: raw 2336 user bytes */
		{
			for(int i = 0; i < 2336; i++) s[16 + i] = (uint8_t)(0xA0 + i);
			memcpy(s + 16, "PCFV0001", 8);
			encode_mode2_sector(lba + 150, s);
		}
		else if(mode == 4)				/* Mode 1 with a bad EDC */
		{
			encode_mode1_sector(lba + 150, s);
			s[2064] ^= 0xFF;
		}
		else if(mode == 5)				/* Mode 1, only 00 on the disc: scrambled twice */
		{
			unsigned r = 1;
			for(int i = 12; i < 16 + 2048; i++)
			{
				s[i] = (uint8_t)r;
				for(int k = 0; k < 8; k++) r = (r >> 1) | (((r ^ (r >> 1)) & 1) << 14);
			}
			encode_mode1_sector(lba + 150, s);
		}
	}
	fwrite(s, 1, 2352, f);
}

/* Layout that mimics the RAINBOW disc:
 *   LBA    0..374  audio                          (Track 1)
 *   LBA  375..449  75 sectors of silence, no sync (Track 2 INDEX 00)
 *   LBA  450..599  150 Mode 1 pregap sectors
 *   LBA  600..639  Mode 1 data                    (Track 2 INDEX 01)
 *   LBA  640..679  Mode 2 Form 1 (XA) data        (Track 3, own file)
 *   LBA  680..719  formless Mode 2 data           (Track 4, own file)
 *   LBA  720       Mode 1 with a bad EDC          (Track 4 tail)
 */
static void make_split_disc(const char *cue_name, const char *rem)
{
	char p[512];
	FILE *f;
	fname(p, "t1.bin"); f = fopen(p, "wb"); for(int i = 0; i < 375; i++) put_sector(f, 0, i, 0); fclose(f);
	fname(p, "t2.bin"); f = fopen(p, "wb");
	for(int i = 0; i < 75; i++) put_sector(f, 9, 375 + i, 0);
	for(int i = 0; i < 150; i++) put_sector(f, 1, 450 + i, 0x00);
	for(int i = 0; i < 40; i++) put_sector(f, 1, 600 + i, 0x40 + i);
	fclose(f);
	fname(p, "t3.bin"); f = fopen(p, "wb"); for(int i = 0; i < 40; i++) put_sector(f, 2, 640 + i, 0x80); fclose(f);
	fname(p, "t4.bin"); f = fopen(p, "wb");
	for(int i = 0; i < 40; i++) put_sector(f, 3, 680 + i, 0);
	put_sector(f, 4, 720, 0x30);
	fclose(f);
	fname(p, cue_name); f = fopen(p, "w");
	fprintf(f, "%s", rem);
	fprintf(f, "FILE \"t1.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n");
	fprintf(f, "FILE \"t2.bin\" BINARY\n  TRACK 02 MODE1/2352\n    INDEX 00 00:00:00\n    INDEX 01 00:03:00\n");
	fprintf(f, "FILE \"t3.bin\" BINARY\n  TRACK 03 MODE2/2352\n    INDEX 01 00:00:00\n");
	fprintf(f, "FILE \"t4.bin\" BINARY\n  TRACK 04 MODE2/2352\n    INDEX 01 00:00:00\n");
	fclose(f);
}

/* Data, 20000 sectors of audio (sparse), data: room for seeks and for minutes of music. */
#define LONG_T2 64
#define LONG_T3 (LONG_T2 + 20000)
static void make_long_disc(const char *cue_name)
{
	char p[600]; FILE *f;
	fname(p, "l1.bin"); f = fopen(p, "wb"); for(int i = 0; i < LONG_T2; i++) put_sector(f, 1, i, 0x40); fclose(f);
	fname(p, "l2.bin"); f = fopen(p, "wb"); assert(ftruncate(fileno(f), 20000L * 2352) == 0); fclose(f);
	fname(p, "l3.bin"); f = fopen(p, "wb"); for(int i = 0; i < 400; i++) put_sector(f, 1, LONG_T3 + i, 0x40); fclose(f);
	fname(p, cue_name); f = fopen(p, "w");
	fprintf(f, "FILE \"l1.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");
	fprintf(f, "FILE \"l2.bin\" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n");
	fprintf(f, "FILE \"l3.bin\" BINARY\n  TRACK 03 MODE1/2352\n    INDEX 01 00:00:00\n");
	fclose(f);
}

/* (1 ms steps: SCSICD_Run() takes less than 32768 clocks at a time while CD-DA plays, CDDADiv is 16.16) */
static void wait_s(unsigned s) { while(s--) for(int i = 0; i < 1000; i++) run(21477); }

/* ms a command takes */
static double cmd_ms(const uint8_t *cdb, unsigned len, int want)
{
	const uint32_t t0 = ts;
	assert(scsi(cdb, len, NULL, 0, NULL, 0, NULL) == want);
	return (uint32_t)(ts - t0) / 21477.27;
}
static double read_ms(unsigned lba)
{
	const uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 1, 0 };
	return cmd_ms(cdb, 10, 0);
}
static double d8_ms(unsigned lba, int play)
{
	const uint8_t cdb[10] = { 0xD8, play, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 0, 0 };
	return cmd_ms(cdb, 10, 0);
}
static void stop_time(uint8_t min, uint8_t sec)
{
	const uint8_t cdb[10] = { 0xDB, min, sec, 0, 0, 0, 0, 0, 0, 0 };
	cmd_ms(cdb, 10, 0);
}

/* The same disc as ONE bin, INDEX times absolute within it. */
static void make_single_disc(const char *cue_name)
{
	char p[512];
	FILE *f;
	fname(p, "one.bin"); f = fopen(p, "wb");
	for(int i = 0; i < 375; i++) put_sector(f, 0, i, 0);
	for(int i = 0; i < 75; i++) put_sector(f, 9, 375 + i, 0);
	for(int i = 0; i < 150; i++) put_sector(f, 1, 450 + i, 0x00);
	for(int i = 0; i < 40; i++) put_sector(f, 1, 600 + i, 0x40 + i);
	for(int i = 0; i < 40; i++) put_sector(f, 2, 640 + i, 0x80);
	fclose(f);
	fname(p, cue_name); f = fopen(p, "w");
	fprintf(f, "FILE \"one.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n"
	           "  TRACK 02 MODE1/2352\n    INDEX 00 00:05:00\n    INDEX 01 00:08:00\n"
	           "  TRACK 03 MODE2/2352\n    INDEX 01 00:08:40\n");
	fclose(f);
}

static void load(const char *cue)
{
	char p[512];
	fname(p, cue);
	CDIF *c = CDIF_Open_C(p, false);
	assert(c);
	SCSICD_SetDisc(true, NULL, true);
	SCSICD_SetDisc(false, c, false);
	SCSICD_Power(ts);
	/* clear UNIT ATTENTION from the reset, then wait for drive init (NOT READY -> GOOD) */
	uint8_t tur[6] = { 0 };
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0);
	assert(sense_key() == 6);	/* UNIT ATTENTION (29h) */
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0);
	assert(sense_key() == 2);	/* NOT READY / DRIVE NOT READY (04h) while initialising */
	settle();
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);
}

/* RST held for `clocks` (21.477 MHz).  The BIOS's reset_scsi() holds it 500 us; the drive executes its HARD
 * RESET only once RST has been true for the 25 us RESET HOLD TIME (NEC CDR-75/77 spec 3-3.8). */
static void pulse_rst(unsigned clocks)
{
	SCSICD_SetRST(true); run(1); run(clocks); SCSICD_SetRST(false); run(64);
}
#define RST_BIOS_CLOCKS 10739u		/* 500 us */

static void reset_bus(void)
{
	uint8_t tur[6] = { 0 };
	pulse_rst(RST_BIOS_CLOCKS);
	/* real drive (firmware 01F9h + DIAG5): UNIT ATTENTION on the first command, then ~1 s of
	 * DRIVE NOT READY on TEST UNIT READY / READ TOC and END OF VOLUME on address-bearing commands;
	 * poll TEST UNIT READY until the drive becomes ready (as retail games do). */
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0 && sense_key() == 6);
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0 && sense_key() == 2);
	settle();
	assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);
}

int main(void)
{
	snprintf(dir, sizeof(dir), "/tmp/cd_drive_mode_test.%d", (int)getpid());
	mkdir(dir, 0700);
	unsetenv("PCFXEMU_CD_LEGACY");
	unsetenv("PCFXEMU_CD_DISC_ID");

	SCSICD_Init(SCSICD_PCFX, 3, NULL, 153600, 21477273, irq_cb, ssc_cb);

	uint8_t buf[4096];
	unsigned n;

	/* ---------- 1. layout: split BINs, INDEX 00/01 ---------- */
	make_split_disc("split.cue", "");
	load("split.cue");
	assert(track_lba(1) == 0);
	assert(track_lba(2) == 600);	/* INDEX 01, NOT the start of the pregap file (375) */
	assert(track_lba(3) == 640);
	assert(track_lba(4) == 680);
	puts("ok  split CUE: track 2 starts at INDEX 01 (LBA 600), not at its pregap (375)");

	/* ---------- 2. layout: single BIN with absolute INDEX times ---------- */
	make_single_disc("single.cue");
	load("single.cue");
	assert(track_lba(2) == 600 && track_lba(3) == 640);
	assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x40);
	assert(do_read(601, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x41);
	puts("ok  single-BIN CUE: tracks share one file and land on 0/600/640");

	/* ---------- 3. defaults and READ in default mode ---------- */
	load("split.cue");
	assert(disc_id() == 0x00);
	assert(read_capacity_bl() == 2048);
	assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048);
	assert(buf[0] == 0x40 && buf[1] == 0x41);	/* Mode 1 user data starts at byte 16 */
	puts("ok  default mode (disc id 00): 2048-byte Mode 1 blocks");

	/* ---------- 4. things that cannot be read as data ---------- */
	assert(do_read(100, 1, buf, sizeof(buf), &n) != 0);		/* audio track */
	assert(sense_key() == 3);
	assert(do_read(400, 1, buf, sizeof(buf), &n) != 0);		/* pregap silence is in track 1's range */
	puts("ok  audio / pregap-silence sectors refuse to read as data");

	/* ---------- 5. MODE SELECT validation ---------- */
	{
		/* The RAINBOW player's original list: PF=0, 12 bytes, BDL=8, "2336". */
		uint8_t old_player[12] = { 0, 0, 0, 8, 0, 0, 0, 0, 0, 0x00, 0x09, 0x20 };
		assert(mode_select(0, old_player, 12) != 0);
		assert(sense_key() == 5);
		assert(read_capacity_bl() == 2048);	/* drive stayed in 2048-byte mode */
		puts("ok  PF=0 + 12-byte list (old RAINBOW player) -> CHECK CONDITION, still 2048-byte blocks");
	}
	assert(vendor_select(0x06, 3) == 0);			/* XA=0 SH=0 EC=1 EJ=2 (0x06) */
	assert(read_capacity_bl() == 2336);
	puts("ok  PF=0 vendor-unique list, EJ=10 -> 2336-byte blocks");
	assert(vendor_select(0x00, 0) == 0 && read_capacity_bl() == 2048);
	assert(vendor_select(0x03, 0) == 0 && read_capacity_bl() == 2340);
	assert(vendor_select(0x00, 0) == 0);
	{
		uint8_t bad_b5[10] = { 0, 0, 0, 0, 0x00, 0x20, 0, 0, 0, 0 };	/* byte 5 bit 5 set (firmware $6964) */
		assert(mode_select(0, bad_b5, 10) != 0);
		uint8_t bad_hdr[10] = { 1, 0, 0, 0, 0x00, 0, 0, 0, 0, 0 };	/* header byte 0 != 0 (firmware $6959) */
		assert(mode_select(0, bad_hdr, 10) != 0);
		uint8_t bad_retry[10] = { 0, 0, 0, 0, 0x00, 0, 0, 0, 0, 0x1F };
		assert(mode_select(0, bad_retry, 10) != 0);
	}
	assert(scsi2_select(0x00, 2352) != 0);		/* 2352 is not offered by the drive */
	assert(scsi2_select(0x00, 2324) != 0);		/* 2324 needs the XA density */
	assert(scsi2_select(0x42, 2048) != 0);		/* unknown density */
	assert(read_capacity_bl() == 2048);
	assert(scsi2_select(0x81, 2324) == 0 && read_capacity_bl() == 2324);
	assert(scsi2_select(0x00, 2336) == 0 && read_capacity_bl() == 2336);
	puts("ok  PF=1 density/block-length table enforced (2352, 2324@00, bad density refused)");

	/* ---------- 6. MODE SENSE reports the real mode; BIOS save/restore ---------- */
	{
		uint8_t sense[32], cdb[6] = { 0x1A, 0, 0x29, 0, 32, 0 };
		unsigned m;
		assert(vendor_select(0x06, 3) == 0);		/* 2336 */
		memset(sense, 0, sizeof(sense));
		assert(scsi(cdb, 6, NULL, 0, sense, 32, &m) == 0);
		assert(sense[3] == 8 && sense[4] == 0x00 && sense[9] == 0 && sense[10] == 0x09 && sense[11] == 0x20);
		/* The BIOS clears byte 0 and sends the first 12 bytes back with PF=1. */
		assert(vendor_select(0x00, 15) == 0 && read_capacity_bl() == 2048);
		sense[0] = 0;
		assert(mode_select(1, sense, 12) == 0);
		assert(read_capacity_bl() == 2336);
		puts("ok  MODE SENSE -> change -> MODE SELECT(PF=1) restore round-trips the mode");
		assert(vendor_select(0x00, 15) == 0);
	}

	/* ---------- 7. Mode 1 / Mode 2 windows ---------- */
	assert(vendor_select(0x00, 0) == 0);
	assert(vendor_select(0x06, 3) == 0);		/* 2336 */
	assert(do_read(640, 1, buf, sizeof(buf), &n) == 0 && n == 2336);
	assert(buf[2] == 0x08 && buf[6] == 0x08);	/* subheader first: bytes from offset 16 */
	assert(do_read(680, 1, buf, sizeof(buf), &n) == 0 && n == 2336);
	assert(memcmp(buf, "PCFV0001", 8) == 0);	/* formless Mode 2 is delivered as-is, no error check */
	puts("ok  2336 mode returns the raw Mode 2 user bytes (formless Mode 2: no error judgement)");

	assert(scsi2_select(0x81, 2048) == 0);		/* the BIOS Photo CD probe's select */
	assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x48);	/* Mode 1: data window starts at byte 24 (0x40 + 8) */
	puts("ok  density 81h / 2048 reads data from byte 24");
	/* measured on a real PC-FX: a Mode 2 sector that is not a valid Form 1 sector (Form 2, formless) cannot be
	 * delivered through the 2048/2056-byte error-correcting windows: ~4.5 s of retries, then DATA FIELD UNCORRECT */
	assert(do_read(640, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x80);	/* genuine XA Form 1 is correctable */
	assert(do_read(680, 1, buf, sizeof(buf), &n) != 0 && sense_key() == 3);			/* formless Mode 2 is not */
	puts("ok  formless Mode 2 through an error-correcting window -> DATA FIELD UNCORRECT (measured); Form 1 reads fine");

	/* ---------- 8. EDC judgement follows the header ---------- */
	assert(vendor_select(0x00, 0) == 0);
	assert(do_read(720, 1, buf, sizeof(buf), &n) != 0);
	assert(sense_key() == 3);
	puts("ok  Mode 1 sector with bad EDC -> MEDIUM ERROR");
	assert(vendor_select(0x06, 3) == 0);
	assert(do_read(720, 1, buf, sizeof(buf), &n) != 0);	/* Mode 1 is judged regardless of EJ */
	puts("ok  Mode 1 judged by ECC/EDC even in 2336 mode");

	/* ---------- 9. bus reset restores defaults and reports NOT READY / EOV until ready ---------- */
	assert(vendor_select(0x06, 3) == 0 && read_capacity_bl() == 2336);
	{
		/* Verify post-reset sequence: 1st cmd -> UNIT ATTENTION (6), then while initialising:
		 * READ(10) -> ILLEGAL REQUEST / END OF VOLUME (5), TEST UNIT READY -> NOT READY (2),
		 * and once TUR turns GOOD, READ(10) succeeds on the first try without resetting again. */
		uint8_t tur[6] = { 0 };
		/* liberis eris_king_init(): REG 01h = 80h then 00h back to back (8 clocks measured in pcfx-headless).
		 * Shorter than the RESET HOLD TIME, so no reset: the mode survives and no UNIT ATTENTION is
		 * reported (the tank3d demo reads its RAINBOW strip right after it and runs on the console). */
		pulse_rst(8);
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);
		assert(read_capacity_bl() == 2336);
		pulse_rst(400);			/* ~19 us: still a glitch */
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);
		puts("ok  RST shorter than the 25 us RESET HOLD TIME is ignored");
		pulse_rst(RST_BIOS_CLOCKS);
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0 && sense_key() == 6);
		assert(do_read(600, 1, buf, sizeof(buf), &n) != 0 && sense_key() == 5);
		int polls = 0;
		while(scsi(tur, 6, NULL, 0, NULL, 0, NULL) != 0)
		{
			assert(sense_key() == 2);
			assert(++polls < 200);	/* pressed-disc TUR takes ~11 ms (hwtest4 Page 8 (c)); ~90 polls over 1 s init */
		}
		assert(polls > 0);
		assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048);
	}
	assert(read_capacity_bl() == 2048);
	puts("ok  SCSI bus reset restores the default mode and gates TUR/READ consistently");

	/* ---------- 10. DISC ID 20h (CD-ROM XA) changes the default ---------- */
	make_split_disc("xa.cue", "REM PCFX_DISC_ID 20\n");
	load("xa.cue");
	assert(disc_id() == 0x20);
	assert(read_capacity_bl() == 2048);
	assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048);
	/* XA=1 SH=1 EJ=01: window starts at byte 24, so the PC-FX system sector
	 * is shifted by 8 bytes and the BIOS' 2048-byte compare fails. */
	assert(buf[0] != 0x40 && buf[0] == 0x48);
	puts("ok  DISC ID 20h: default read is XA (byte 24); Mode 1 boot sector comes back shifted by 8");
	assert(vendor_select(0x00, 15) == 0);
	assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && buf[0] == 0x40);
	puts("ok  an explicit XA=0 list recovers it");

	/* ---------- 11. a stalled initiator must not stall the drive ---------- */
	/* DIAG9 PLAY stalled in the emulator, and only for some code layouts: the player's CPU did not touch the drive for more
	 * than one sector period (the 654-word guard restore), CDReadTimer was overshot by more than a period, the sum after the
	 * delivery was still <= 0 and the read pump never ran again -- the drive sat in DATA IN, REQ low, 26 sectors short. */
	{
		static uint8_t big[8 * 2336 + 64];
		assert(vendor_select(0x00, 0) == 0);
		assert(vendor_select(0x06, 3) == 0);		/* 2336 */
		g_gap_every = 2336; g_gap_clocks = 6000000;	/* ~0.28 s of nothing between sectors */
		assert(do_read(640, 8, big, sizeof(big), &n) == 0);
		g_gap_every = g_gap_clocks = 0;
		assert(n == 8 * 2336);
		puts("ok  a read whose initiator pauses 0.28 s after every sector still delivers all 8 sectors (read pump catch-up)");
		g_gap_every = 8 * 2336; g_gap_clocks = 60000000;	/* one 2.8 s gap after the whole read has been transferred */
		assert(do_read(640, 8, big, sizeof(big), &n) == 0 && n == 8 * 2336);
		g_gap_every = g_gap_clocks = 0;
		assert(vendor_select(0x00, 15) == 0);
	}

	/* ---------- 12. SEND DIAGNOSTIC (1Dh) is a command the drive runs, not an invalid one ---------- */
	{
		static const uint8_t self_test[6] = { 0x1D, 0x04, 0, 0, 0, 0 }, no_test[6] = { 0x1D, 0, 0, 0, 0, 0 };
		assert(scsi(self_test, 6, NULL, 0, NULL, 0, NULL) == 0);	/* GOOD */
		assert(scsi(no_test, 6, NULL, 0, NULL, 0, NULL) == 0);
		puts("ok  SEND DIAGNOSTIC (1Dh) with SELF=1 and SELF=0 ends GOOD (was INVALID COMMAND)");
	}

	/* ---------- 13. Hardware-measured BSY release hold (149..166 us) and status REQ delay (1110..3185 us) ---------- */
	{
		static const uint8_t tur[6] = { 0 };
		uint8_t cdb[10] = { 0x28, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 1, 0 };
		unsigned ci = 0, got = 0;
		uint32_t t0, us;

		/* 13a: BSY remains asserted 149..166 us after MESSAGE IN ACK falls (hwtest4 Page 8 (c)). */
		SCSICD_SetDB(0x84); SCSICD_SetSEL(true); run(8); SCSICD_SetSEL(false); SCSICD_SetDB(0);
		for(unsigned guard = 0; guard < 100000; guard++)
		{
			run(100);
			if(!SCSICD_GetREQ()) continue;
			const uint32_t ph = cd_bus.signals & PH_MASK;
			if(ph == SCSICD_CD_mask) { SCSICD_SetDB(ci < 6 ? tur[ci++] : 0); }
			SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); SCSICD_SetDB(0); run(8);
			if(ph == PH_MASK) break;	/* MESSAGE IN ACK done */
		}
		assert(SCSICD_GetBSY());
		t0 = ts;
		while(SCSICD_GetBSY() && (ts - t0) < 100000) run(20);
		assert(!SCSICD_GetBSY());
		us = (uint32_t)((uint64_t)(ts - t0) * 1000000ULL / 21477273ULL);
		assert(us >= 145 && us <= 175);
		puts("ok  BSY holds 149..166 us after MESSAGE IN ACK before BUS FREE (hwtest4 Page 8 (c))");

		/* 13b: Real PC-FX two-stage DATA IN -> STATUS transition (DSLogic 50 MHz capture &
		 * uPD78C10 firmware in DOCUMENTATION/PCFX_SCSI_Research/, hwtest4 Page 8 (c), FE_game hwtest2 M7):
		 *   1. After last DATA IN byte ACK falls, bus stays in DATA IN (REQ=0) for ~1040..3115 us.
		 *   2. C/D rises to STATUS with REQ STILL 0 (and NO phantom SCSICD_IRQ_MAGICAL_REQ).
		 *   3. STATUS REQ rises ~70 us after entering STATUS (total 1110..3185 us from last ACK),
		 *      firing SCSICD_IRQ_MAGICAL_REQ exactly once. */
		ci = 0;
		SCSICD_SetDB(0x84); SCSICD_SetSEL(true); run(8); SCSICD_SetSEL(false); SCSICD_SetDB(0);
		for(unsigned guard = 0; guard < 2000000; guard++)
		{
			run(200);
			if(!SCSICD_GetREQ()) continue;
			const uint32_t ph = cd_bus.signals & PH_MASK;
			if(ph == SCSICD_CD_mask) { SCSICD_SetDB(ci < 10 ? cdb[ci++] : 0); }
			else if(ph == SCSICD_IO_mask) { got++; }
			SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); SCSICD_SetDB(0); run(8);
			if(got == 2048) break;
		}
		assert(got == 2048);
		g_magical_req_irqs = 0;
		/* Stage 1: immediately after last DATA IN ACK falls, bus is still in DATA IN with REQ=0. */
		assert((cd_bus.signals & PH_MASK) == SCSICD_IO_mask);
		assert(!SCSICD_GetREQ());
		t0 = ts;
		while((cd_bus.signals & PH_MASK) == SCSICD_IO_mask && (ts - t0) < 200000)
		{
			assert(!SCSICD_GetREQ());
			run(200);
		}
		/* Stage 2: entered STATUS phase with REQ still low and zero phantom REQ IRQs. */
		assert((cd_bus.signals & PH_MASK) == (SCSICD_IO_mask | SCSICD_CD_mask));
		assert(!SCSICD_GetREQ());
		assert(g_magical_req_irqs == 0);
		{
			const uint32_t t_st = ts;
			const uint32_t hold_us = (uint32_t)((uint64_t)(t_st - t0) * 1000000ULL / 21477273ULL);
			assert(hold_us >= 1020 && hold_us <= 3140);
			while(!SCSICD_GetREQ() && (ts - t_st) < 50000) run(100);
			assert(SCSICD_GetREQ());
			assert(g_magical_req_irqs == 1);
			const uint32_t setup_us = (uint32_t)((uint64_t)(ts - t_st) * 1000000ULL / 21477273ULL);
			assert(setup_us >= 60 && setup_us <= 85);
		}
		us = (uint32_t)((uint64_t)(ts - t0) * 1000000ULL / 21477273ULL);
		assert(us >= 1090 && us <= 3220);
		/* Finish status + message in + bus free */
		SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); run(8);
		while(!SCSICD_GetREQ()) run(20);
		SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); run(8);
		while(SCSICD_GetBSY()) run(20);
		puts("ok  DATA IN holds 1040..3115 us -> STATUS (REQ=0, no glitch IRQ) -> +70 us STATUS REQ (1110..3185 us total)");
	}

	/* ---------- 14. Memory-safety / OOB & bounds (PATI 48h, SCAN D2h, Page 2Bh) ---------- */
	{
		load("split.cue");
		uint8_t sbuf[32];
		unsigned sn;
		/* PATI: OOB EndTrack=200 and EndTrack < StartTrack must return CHECK CONDITION (22h) without OOB */
		uint8_t pati_oob[10] = { 0x48, 0, 0, 0, 1, 1, 0, 200, 1, 0 };
		assert(scsi(pati_oob, 10, NULL, 0, NULL, 0, NULL) != 0);
		uint8_t rs18[6] = { 0x03, 0, 0, 0, 18, 0 };
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 18);
		assert((sbuf[2] & 0x0F) == 5 && sbuf[12] == 0x22 && sbuf[8] == 0x10 && sbuf[9] == 0x22 && sbuf[13] == 0x00);

		uint8_t pati_rev[10] = { 0x48, 0, 0, 0, 2, 1, 0, 1, 1, 0 };
		assert(scsi(pati_rev, 10, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x22);

		/* PATI: EndTrack == last_track + 1 (5) is legal */
		uint8_t pati_lo[10] = { 0x48, 0, 0, 0, 1, 1, 0, 5, 1, 0 };
		assert(scsi(pati_lo, 10, NULL, 0, NULL, 0, NULL) == 0);
		/* Stop audio via START/STOP UNIT Start=0 */
		uint8_t stop_unit[6] = { 0x1B, 0, 0, 0, 0, 0 };
		assert(scsi(stop_unit, 6, NULL, 0, NULL, 0, NULL) == 0);

		/* AUDIO SCAN (D2h): stopped -> NOT AUDIO PLAY STATE (2Ch) */
		uint8_t scan_stopped[10] = { 0xD2, 0x00, 0x00, 0, 0, 100, 0, 0, 0, 0x00 };
		assert(scsi(scan_stopped, 10, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x2C);

		/* Start audio at track 1 (paused via D8h), then test D2h OOB TNO=0xFF and valid low-speed fwd scan (cdb[1]=0x00) */
		uint8_t d8_pause[10] = { 0xD8, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x80 };
		assert(scsi(d8_pause, 10, NULL, 0, NULL, 0, NULL) == 0);
		uint8_t scan_oob[10] = { 0xD2, 0x00, 0xFF, 0, 0, 0, 0, 0, 0, 0x80 };
		assert(scsi(scan_oob, 10, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x22);
		uint8_t scan_low_fwd[10] = { 0xD2, 0x00, 0x00, 0, 0, 200, 0, 0, 0, 0x00 };
		assert(scsi(scan_low_fwd, 10, NULL, 0, NULL, 0, NULL) == 0);
		/* Verify DDh reports Playing (0), not Paused (2) */
		uint8_t dd10[10] = { 0xDD, 10, 0, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(dd10, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 10 && sbuf[0] == 0);

		/* Mode Page 2Bh: pitch -100 (0x9C) must be rejected with 2Ah (no div-by-zero); -10/+10 accepted */
		uint8_t p2b_bad[7] = { 0, 0, 0, 0, 0x2B, 0x01, 0x9C };
		assert(mode_select(1, p2b_bad, 7) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x2A);
		uint8_t p2b_ok[7] = { 0, 0, 0, 0, 0x2B, 0x01, 0xF6 };	/* -10 */
		assert(mode_select(1, p2b_ok, 7) == 0);
		p2b_ok[6] = 0x00;
		assert(mode_select(1, p2b_ok, 7) == 0);
		puts("ok  PATI OOB/bounds, AUDIO SCAN OOB & low-speed fwd, Page 2Bh pitch bounds");
	}

	/* ---------- 15. REQUEST SENSE (03h) format, alloc length, clearing, UA ---------- */
	{
		uint8_t sbuf[32];
		unsigned sn;
		/* Media error at LBA 720 sets Valid bit (0xF0) and LBA in bytes 3..6 */
		assert(do_read(720, 1, buf, sizeof(buf), &n) != 0);
		/* 0Dh NOP must NOT clear pending sense */
		uint8_t nop[6] = { 0x0D, 0, 0, 0, 0, 0 };
		assert(scsi(nop, 6, NULL, 0, NULL, 0, NULL) == 0);
		/* Allocation length 0 -> 4 bytes; verify 0xF0 and sense key 3 */
		uint8_t rs0[6] = { 0x03, 0, 0, 0, 0, 0 };
		assert(scsi(rs0, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 4);
		assert(sbuf[0] == 0xF0 && (sbuf[2] & 0x0F) == 3);

		/* Another media error -> check full 18-byte sense (LBA 720 = 0x000002D0, byte 8=0x10, byte 9=0x11, byte 13=0x00) */
		assert(do_read(720, 1, buf, sizeof(buf), &n) != 0);
		uint8_t rs14[6] = { 0x03, 0, 0, 0, 14, 0 };
		assert(scsi(rs14, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 14);
		assert(sbuf[0] == 0xF0 && sbuf[3] == 0 && sbuf[4] == 0 && sbuf[5] == 0x02 && sbuf[6] == 0xD0);
		assert(sbuf[8] == 0x10 && sbuf[9] == 0x11 && sbuf[12] == 0x11 && sbuf[13] == 0x00);

		/* Stale sense cleared after a GOOD command (TUR) */
		assert(do_read(720, 1, buf, sizeof(buf), &n) != 0);
		uint8_t tur[6] = { 0 };
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);
		uint8_t rs18[6] = { 0x03, 0, 0, 0, 18, 0 };
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 18);
		assert(sbuf[2] == 0 && sbuf[12] == 0);

		/* REQUEST SENSE as first command after bus reset reports 06/29h with GOOD and clears UA */
		pulse_rst(RST_BIOS_CLOCKS);
		/* 0Dh NOP must NOT consume UA */
		assert(scsi(nop, 6, NULL, 0, NULL, 0, NULL) == 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 18);
		assert((sbuf[2] & 0x0F) == 6 && sbuf[12] == 0x29 && sbuf[8] == 0x10 && sbuf[9] == 0x29);
		settle();
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) == 0);	/* UA already cleared! */
		puts("ok  REQUEST SENSE alloc len (0->4, 14, 18), NEC fields, GOOD clearing, UA on 03h");
	}

	/* ---------- 16. Selection IDs, RESERVE/RELEASE, ATN/MESSAGES, LUN & Control byte ---------- */
	{
		uint8_t sbuf[64];
		unsigned sn;
		uint8_t rs18[6] = { 0x03, 0, 0, 0, 18, 0 };

		/* Wrong target bit (0x80) and >1 initiator bits (0xC4) must NOT assert BSY */
		SCSICD_SetDB(0x80); SCSICD_SetSEL(true); run(100); assert(!SCSICD_GetBSY()); SCSICD_SetSEL(false); SCSICD_SetDB(0); run(20);
		SCSICD_SetDB(0xC4); SCSICD_SetSEL(true); run(100); assert(!SCSICD_GetBSY()); SCSICD_SetSEL(false); SCSICD_SetDB(0); run(20);

		/* 0 initiator bits (0x04): RESERVE (16h) returns 2Fh INITIATOR'S ID UNDEFINED */
		{
			uint8_t res[6] = { 0x16, 0, 0, 0, 0, 0 };
			unsigned ci = 0; int st = -1;
			SCSICD_SetDB(0x04); SCSICD_SetSEL(true); run(8); SCSICD_SetSEL(false); SCSICD_SetDB(0);
			assert(SCSICD_GetBSY());
			for(unsigned g = 0; g < 1000000; g++) {
				run(400);
				if(!SCSICD_GetBSY() && st >= 0) break;
				if(!SCSICD_GetREQ()) continue;
				uint32_t ph = cd_bus.signals & PH_MASK;
				if(ph == SCSICD_CD_mask) SCSICD_SetDB(ci < 6 ? res[ci++] : 0);
				else if(ph == (SCSICD_IO_mask | SCSICD_CD_mask)) st = SCSICD_GetDB();
				SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); SCSICD_SetDB(0); run(8);
			}
			assert(st != 0);
			assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x2F);
		}
		/* Normal selection (0x84): RESERVE/RELEASE succeed */
		uint8_t res[6] = { 0x16, 0, 0, 0, 0, 0 }, rel[6] = { 0x17, 0, 0, 0, 0, 0 };
		assert(scsi(res, 6, NULL, 0, NULL, 0, NULL) == 0);
		assert(scsi(rel, 6, NULL, 0, NULL, 0, NULL) == 0);

		/* INQUIRY with LUN != 0 returns 0x7F in byte 0 */
		uint8_t inq_lun[6] = { 0x12, 0x20, 0, 0, 36, 0 };
		assert(scsi(inq_lun, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 36 && sbuf[0] == 0x7F);

		/* Other command with LUN != 0 or control byte bits 0..5 != 0 -> 22h */
		uint8_t tur_lun[6] = { 0x00, 0x20, 0, 0, 0, 0 };
		assert(scsi(tur_lun, 6, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x22);
		uint8_t tur_ctrl[6] = { 0x00, 0, 0, 0, 0, 0x01 };
		assert(scsi(tur_ctrl, 6, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x22);

		/* ATN during selection + IDENTIFY (0x80) enters MESSAGE OUT then COMMAND and succeeds */
		{
			uint8_t tur[6] = { 0 };
			unsigned ci = 0; int st = -1; bool saw_msg_out = false;
			SCSICD_SetDB(0x84); SCSICD_SetATN(true); SCSICD_SetSEL(true); run(8); SCSICD_SetSEL(false); SCSICD_SetDB(0);
			assert(SCSICD_GetBSY());
			assert((cd_bus.signals & PH_MASK) == (SCSICD_MSG_mask | SCSICD_CD_mask)); /* MESSAGE OUT */
			saw_msg_out = true;
			SCSICD_SetDB(0x80); SCSICD_SetATN(false);
			SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); SCSICD_SetDB(0); run(8);
			for(unsigned g = 0; g < 1000000; g++) {
				run(400);
				if(!SCSICD_GetBSY() && st >= 0) break;
				if(!SCSICD_GetREQ()) continue;
				uint32_t ph = cd_bus.signals & PH_MASK;
				if(ph == SCSICD_CD_mask) SCSICD_SetDB(ci < 6 ? tur[ci++] : 0);
				else if(ph == (SCSICD_IO_mask | SCSICD_CD_mask)) st = SCSICD_GetDB();
				SCSICD_SetACK(true); run(8); SCSICD_SetACK(false); SCSICD_SetDB(0); run(8);
			}
			assert(saw_msg_out && st == 0);
		}
		puts("ok  Selection IDs, RESERVE 2Fh, LUN/Control validation, ATN+IDENTIFY MESSAGE OUT");
	}

	/* ---------- 17. Density 0x82 raw CD-DA reads, Disc ID 10h, PF=0 EJ=01 dynamic, Page 28h/29h/2Ah ---------- */
	{
		uint8_t sbuf[32];
		unsigned sn;
		uint8_t rs18[6] = { 0x03, 0, 0, 0, 18, 0 };

		/* Density 0x82 / 2352 accepted by MODE SELECT */
		assert(scsi2_select(0x82, 2352) == 0 && read_capacity_bl() == 2352);
		/* Stopped audio -> 24h INVALID COMMAND SEQUENCE */
		assert(do_read(0, 1, buf, sizeof(buf), &n) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x24);
		/* VERIFY and PREFETCH return 24h while density 0x82 active */
		uint8_t vfy[10] = { 0x2F, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 1, 0 };
		assert(scsi(vfy, 10, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x24);
		/* Enter audio pause via D8h, then read 2352 raw CD-DA bytes from LBA 0 (filled with 0x11) */
		uint8_t d8_pause[10] = { 0xD8, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x80 };
		assert(scsi(d8_pause, 10, NULL, 0, NULL, 0, NULL) == 0);
		assert(do_read(0, 1, buf, sizeof(buf), &n) == 0 && n == 2352 && buf[0] == 0x11 && buf[2351] == 0x11);
		/* Restore default mode */
		assert(vendor_select(0x00, 15) == 0);

		/* PF=0 EJ=01 XA=0 dynamic sizing: 2048 on Mode 1 (600), 2336 on Mode 2 (680) */
		assert(vendor_select(0x01, 15) == 0);
		assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x40);
		assert(do_read(680, 1, buf, sizeof(buf), &n) == 0 && n == 2336 && memcmp(buf, "PCFV0001", 8) == 0);
		assert(vendor_select(0x00, 15) == 0);

		/* Page 28h custom offset/length: read 16 bytes starting at offset 16 of LBA 600 */
		uint8_t p28[10] = { 0, 0, 0, 0, 0x28, 0x04, 0x00, 16, 0x00, 16 };
		assert(mode_select(1, p28, 10) == 0);
		assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 16 && buf[0] == 0x40 && buf[1] == 0x41);
		p28[7] = 0; p28[9] = 0;
		assert(mode_select(1, p28, 10) == 0);

		/* Disc ID 10h (CD-i) also selects XA defaults */
		make_split_disc("cdi.cue", "REM PCFX_DISC_ID 10\n");
		load("cdi.cue");
		assert(disc_id() == 0x10);
		assert(do_read(600, 1, buf, sizeof(buf), &n) == 0 && n == 2048 && buf[0] == 0x48);
		load("split.cue");
		puts("ok  Density 82h raw CD-DA read, PF=0 EJ=01 dynamic sizing, Page 28h, Disc ID 10h");
	}

	/* ---------- 18. Per-command fixes (TYPE addr, READ CAP/HEADER/SUBQ, 3Bh/3Ch, VERIFY, PREFETCH, DBh, 1Bh) ---------- */
	{
		uint8_t sbuf[64];
		unsigned sn;
		uint8_t rs18[6] = { 0x03, 0, 0, 0, 18, 0 };

		/* NEC TYPE=10b (BCD TNO=02) on READ(10) reads LBA 600 */
		uint8_t rd_tno[10] = { 0x28, 0, 0x02, 0, 0, 0, 0, 0, 1, 0x80 };
		assert(scsi(rd_tno, 10, NULL, 0, buf, sizeof(buf), &sn) == 0 && sn == 2048 && buf[0] == 0x40);
		/* TYPE=11b rejected with 22h */
		rd_tno[9] = 0xC0;
		assert(scsi(rd_tno, 10, NULL, 0, buf, sizeof(buf), &sn) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x22);

		/* Up-front start + length > leadout rejected with 25h without streaming partial data */
		assert(do_read(715, 20, buf, sizeof(buf), &n) != 0 && n == 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x25);

		/* READ CAPACITY (25h) does NOT stop CD-DA; DDh Still (1) vs Pause (2) and alloc=0 */
		uint8_t d8_pause[10] = { 0xD8, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x80 };
		assert(scsi(d8_pause, 10, NULL, 0, NULL, 0, NULL) == 0);
		assert(read_capacity_bl() == 2048);
		uint8_t dd10[10] = { 0xDD, 10, 0, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(dd10, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[0] == 2);	/* Pause from D8h */
		uint8_t da_still[10] = { 0xDA, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(da_still, 10, NULL, 0, NULL, 0, NULL) == 0);
		assert(scsi(dd10, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[0] == 1);	/* Still from DAh */
		uint8_t dd0[10] = { 0xDD, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(dd0, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 0);

		/* READ HEADER (44h) respects AllocSize=4 */
		uint8_t rh4[10] = { 0x44, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 4, 0 };
		assert(scsi(rh4, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 4 && sbuf[0] == 1);

		/* START/STOP UNIT (1Bh) LoEj=1 -> 27h; SET STOP-TIME (DBh) validation */
		uint8_t loej[6] = { 0x1B, 0, 0, 0, 0x02, 0 };
		assert(scsi(loej, 6, NULL, 0, NULL, 0, NULL) != 0);
		assert(scsi(rs18, 6, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sbuf[12] == 0x27);
		uint8_t sst_bad[10] = { 0xDB, 0x20, 0x00, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(sst_bad, 10, NULL, 0, NULL, 0, NULL) != 0);
		uint8_t sst_ok[10] = { 0xDB, 0x05, 0x30, 0, 0, 0, 0, 0, 0, 0 };
		assert(scsi(sst_ok, 10, NULL, 0, NULL, 0, NULL) == 0);

		/* WRITE BUFFER (3Bh) / READ BUFFER (3Ch): requires Page 29h != 0 and 3Bh before 3Ch */
		uint8_t wbuf_cdb[10] = { 0x3B, 0x01, 0x00, 0, 0, 16, 0, 0, 8, 0 };
		uint8_t rbuf_cdb[10] = { 0x3C, 0x01, 0x00, 0, 0, 16, 0, 0, 8, 0 };
		uint8_t pat[8] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x12, 0x34, 0x56, 0x78 };
		assert(scsi(wbuf_cdb, 10, pat, 8, NULL, 0, NULL) != 0);	/* Page 29h == 0 -> 24h */
		uint8_t p29_1[7] = { 0, 0, 0, 0, 0x29, 0x01, 0x01 };
		assert(mode_select(1, p29_1, 7) == 0);
		assert(scsi(rbuf_cdb, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) != 0);	/* 3Ch before 3Bh -> 24h */
		assert(scsi(wbuf_cdb, 10, pat, 8, NULL, 0, NULL) == 0);
		assert(scsi(rbuf_cdb, 10, NULL, 0, sbuf, sizeof(sbuf), &sn) == 0 && sn == 8 && memcmp(sbuf, pat, 8) == 0);
		p29_1[6] = 0x00;
		assert(mode_select(1, p29_1, 7) == 0);

		/* VERIFY (2Fh) checks sectors on disc (passes on 600, catches bad EDC on 720) */
		uint8_t vfy_ok[10] = { 0x2F, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 2, 0 };
		assert(scsi(vfy_ok, 10, NULL, 0, NULL, 0, NULL) == 0);
		uint8_t vfy_bad[10] = { 0x2F, 0, 0, 0, 720 >> 8, 720 & 0xFF, 0, 0, 1, 0 };
		assert(scsi(vfy_bad, 10, NULL, 0, NULL, 0, NULL) != 0);

		/* PRE-FETCH (34h): CONDITION MET (0x04) for small len, rejects cdb[1] != 0 */
		uint8_t pf_ok[10] = { 0x34, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 4, 0 };
		assert(scsi(pf_ok, 10, NULL, 0, NULL, 0, NULL) == 0x04);
		pf_ok[1] = 0x02;
		assert(scsi(pf_ok, 10, NULL, 0, NULL, 0, NULL) != 0);
		puts("ok  TYPE addressing, up-front EOV, READ CAP/HEADER/SUBQ, 3Bh/3Ch, VERIFY, PREFETCH, 1Bh/DBh");
	}

	/* ---------- a data track behind audio is found by way of the end of its pregap (docs/cd-run-in.md) ---------- */
	{
		const uint8_t head[10] = { 0x44, 0, 0, 0, 600 >> 8, 600 & 0xFF, 0, 0, 8, 0 };
		uint8_t h[8];
		char p[512];
		/* none; the pregap's last sector with a bad EDC, unscrambled; the same far before the end */
		static const struct { int mode, at, ok; } RUN[5] = { { 1, 224, 1 }, { 4, 224, 0 }, { 5, 224, 0 }, { 4, 200, 1 }, { 5, 200, 1 } };
		for(int bad = 0; bad < 5; bad++)
		{
			make_split_disc("runin.cue", "");
			fname(p, "t2.bin");
			FILE *f = fopen(p, "r+b");
			fseek(f, RUN[bad].at * 2352L, SEEK_SET); put_sector(f, RUN[bad].mode, 375 + RUN[bad].at, 0);
			fclose(f);
			load("runin.cue");
			const int want = RUN[bad].ok;
			assert((scsi(head, 10, NULL, 0, h, sizeof(h), &n) == 0) == want);
			if(!want) assert(sense_key() == 3);
			assert((do_read(600, 1, buf, sizeof(buf), &n) == 0) == want);
			if(!want) assert(sense_key() == 3);
			assert(do_read(610, 1, buf, sizeof(buf), &n) == 0);
		}
		make_split_disc("split.cue", "");
		puts("ok  bad end of the pregap -> the data track's first sectors: MEDIUM ERROR");
	}

	/* ---------- the stop time and CD-DA (DOCUMENTATION: SCSICMD.TXT 1-34, drive firmware $13D1..$13F2, $287A) ---------- */
	{
		const double lock = 26 * 16.6667;	/* a stopped motor's lock time; the warm seeks below stay under it */
		SCSICD_SetTransferRate(153600 * 2);	/* seeks are modelled at the console's 2x only */
		MDFN_SetPCFXSeekAudioDelay(1);
		make_long_disc("long.cue");
		for(int cdr = 0; cdr < 2; cdr++)
		{
			PCFX_SetCDMedia(cdr);
			load("long.cue");
			read_ms(0); wait_s(8);		/* (the first read after a load starts the motor) */
			#define PARK() read_ms(0)	/* the head at the start of the disc, the idle count at 0 */
			PARK();
			const double warm = read_ms(LONG_T3 + 200);

			/* the stop time counts from the end of the last operation, and 00:00 is never */
			stop_time(0x00, 0x20);
			PARK(); wait_s(15); assert(read_ms(LONG_T3 + 200) < warm + lock / 2);
			PARK(); wait_s(25); assert(read_ms(LONG_T3 + 200) > warm + lock / 2);
			wait_s(8);
			/* a stopped motor costs CD-DA its spin-up too, and the READ after it nothing more */
			PARK(); wait_s(8);
			const double d8 = d8_ms(LONG_T2 + 8000, 0);
			PARK(); wait_s(25);
			const double cold = d8_ms(LONG_T2 + 8000, 0);
			if(cold <= d8 + lock * 0.9) fprintf(stderr, "D8 warm %.1f cold %.1f ms\n", d8, cold);
			assert(cold > d8 + lock * 0.9);
			wait_s(8);

			/* music is not idle time: the stop time passes while it plays, and while it is paused */
			for(int play = 0; play < 2; play++)
			{
				d8_ms(LONG_T2, play); wait_s(5);
				const double ref = read_ms(LONG_T3 + 200);
				d8_ms(LONG_T2, play); wait_s(45);
				const double t = read_ms(LONG_T3 + 200);
				if(t >= ref + lock / 2) fprintf(stderr, "play %d: %.1f ms, %.1f after 5 s\n", play, t, ref);
				assert(t < ref + lock / 2);
			}
			/* the count starts where the music ends (D8 plays to the lead-out, 10.3 s) */
			d8_ms(LONG_T3 - 5 * 75, 1); wait_s(8);
			const double end = read_ms(LONG_T3 + 200);
			d8_ms(LONG_T3 - 5 * 75, 1); wait_s(22); assert(read_ms(LONG_T3 + 200) < end + lock / 2);
			d8_ms(LONG_T3 - 5 * 75, 1); wait_s(35); assert(read_ms(LONG_T3 + 200) > end + lock / 2);
			wait_s(8);
			stop_time(0x00, 0x00);
			PARK(); wait_s(700); assert(read_ms(LONG_T3 + 200) < warm + lock / 2);

			/* the READ after music seeks from the music, not from the data read before it */
			PARK(); d8_ms(LONG_T3 - 2000, 1); wait_s(5);
			const double near = read_ms(LONG_T3 + 200);
			PARK(); d8_ms(LONG_T2, 1); wait_s(5);
			const double far = read_ms(LONG_T3 + 200);
			if(near + 40 >= far) fprintf(stderr, "near %.1f far %.1f warm %.1f\n", near, far, warm);
			assert(near + 40 < far);
		}
		/* pressed disc, no SET STOP-TIME: the documented 10 minutes */
		PCFX_SetCDMedia(0);
		load("long.cue");
		read_ms(0); wait_s(8);
		PARK();
		const double warm = read_ms(LONG_T3 + 200);
		PARK(); wait_s(590); assert(read_ms(LONG_T3 + 200) < warm + lock / 2);
		PARK(); wait_s(610); assert(read_ms(LONG_T3 + 200) > warm + lock / 2);
		puts("ok  stop time: 10 min by default, DBh, 00:00 = never; CD-DA play and pause are not idle; READ seeks from the music");
	}

	printf("PASS cd_drive_mode_test (%s)\n", dir);
	return 0;
}
