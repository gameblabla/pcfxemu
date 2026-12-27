/* A PC-FX CD drive that stops answering (docs/cd-hang.md), driven over the SCSI bus; the helpers are cd_drive_mode_test.c's. */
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
#include "../mednafen/pcfx/pcfx_env.h"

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
	}
	fwrite(s, 1, 2352, f);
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
static double d8_ms(unsigned lba, int play)
{
	const uint8_t cdb[10] = { 0xD8, play, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 0, 0 };
	return cmd_ms(cdb, 10, 0);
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

/* The command is not answered, whatever is waited; the bus stays taken, and a reset frees it. */
static void hangs(const uint8_t *cdb, unsigned len, unsigned bytes)
{
	uint8_t in[4096];
	unsigned n = 0;
	assert(scsi(cdb, len, NULL, 0, in, sizeof(in), &n) == -1);
	assert(SCSICD_GetBSY() && !SCSICD_GetREQ() && n == bytes);
	reset_bus();
}

static void song(unsigned from, unsigned to)
{
	const uint8_t d9[10] = { 0xD9, 3, to >> 24, to >> 16, to >> 8, to, 0, 0, 0, 0 };
	d8_ms(from, 0);
	assert(scsi(d9, 10, NULL, 0, NULL, 0, NULL) == 0);
}

int main(void)
{
	static const uint8_t dd[10] = { 0xDD, 10 }, rd[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
	uint8_t q[10];
	unsigned n;
	snprintf(dir, sizeof(dir), "/tmp/cd_hang_test.%d", (int)getpid());
	mkdir(dir, 0700);
	unsetenv("PCFX_CD_SUBQ_HANG");
	unsetenv("PCFX_CD_HANG");
	SCSICD_Init(SCSICD_PCFX, 3, NULL, 153600, 21477273, irq_cb, ssc_cb);
	make_long_disc("long.cue");
	load("long.cue");

	/* the default: GET DIR INFO while the drive starts up after a reset, once it has told of the reset */
	{
		static const uint8_t de[10] = { 0xDE }, tur[6] = { 0 };
		assert(pcfx_env.cd_subq_hang == 0 && pcfx_env.cd_hang_starting == 1 && pcfx_env.cd_hang_count == 0);
		assert(scsi(de, 10, NULL, 0, NULL, 0, NULL) == 0);
		pulse_rst(RST_BIOS_CLOCKS);
		assert(scsi(de, 10, NULL, 0, NULL, 0, NULL) > 0 && sense_key() == 6);
		hangs(de, 10, 0);
		assert(scsi(de, 10, NULL, 0, NULL, 0, NULL) == 0);
		pcfx_env.cd_hang_starting = 0;
		pulse_rst(RST_BIOS_CLOCKS);
		assert(scsi(tur, 6, NULL, 0, NULL, 0, NULL) > 0);
		assert(scsi(de, 10, NULL, 0, NULL, 0, NULL) > 0 && sense_key() == 2);
		settle();
		puts("ok  default: GET DIR INFO hangs while the drive starts up, and not when it is ready; off: NOT READY");
	}

	assert(scsi(dd, 10, NULL, 0, q, 10, &n) == 0 && n == 10 && q[0] == 3);
	song(LONG_T2, LONG_T2 + 150);
	assert(scsi(dd, 10, NULL, 0, q, 10, &n) == 0 && n == 10 && q[0] == 0);
	wait_s(6);
	for(int mode = 0; mode < 4; mode++)
	{
		pcfx_env.cd_subq_hang = mode;
		song(LONG_T2, LONG_T2 + 150);
		wait_s(6);
		if(mode) hangs(dd, 10, mode == 1 ? 0 : mode == 2 ? 5 : 0);
		else assert(scsi(dd, 10, NULL, 0, q, 10, &n) == 0 && n == 10 && q[0] == 3);
	}
	puts("ok  off, command, data, status");

	setenv("PCFX_CD_HANG", "28:2,@3", 1);
	PCFXEnv_Reload();
	assert(pcfx_env.cd_hang_count == 2);
	load("long.cue");
	assert(scsi(rd, 10, NULL, 0, NULL, 0, NULL) == 0);
	hangs(rd, 10, 0);
	assert(scsi(rd, 10, NULL, 0, NULL, 0, NULL) == 0);
	{
		const uint8_t r4[10] = { 0x28, 0, 0, 0, 0, 2, 0, 0, 2, 0 };
		hangs(r4, 10, 2048);
		assert(scsi(r4, 10, NULL, 0, NULL, 0, &n) == 0);
	}
	puts("ok  PCFX_CD_HANG: the second READ, and a read at LBA 3, once each");
	setenv("PCFX_CD_HANG", "28", 1); PCFXEnv_Reload(); assert(pcfx_env.cd_hang_count == 0);
	setenv("PCFX_CD_HANG", "zz:1", 1); PCFXEnv_Reload(); assert(pcfx_env.cd_hang_count == 0);
	setenv("PCFX_CD_HANG", "off", 1); PCFXEnv_Reload(); assert(pcfx_env.cd_hang_count == 0 && !pcfx_env.cd_hang_starting);
	setenv("PCFX_CD_HANG", "starting,dd:2", 1); PCFXEnv_Reload(); assert(pcfx_env.cd_hang_count == 1 && pcfx_env.cd_hang_starting);
	setenv("PCFX_CD_HANG", "dd:2", 1); PCFXEnv_Reload(); assert(pcfx_env.cd_hang_count == 1 && !pcfx_env.cd_hang_starting);
	printf("PASS cd_hang_test (%s)\n", dir);
	return 0;
}
