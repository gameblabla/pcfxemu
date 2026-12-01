/*
 * Handler probe for the PC-FX CD drive firmware on the bare uPD78C10 core.
 * Runs one SCSI command handler of the real firmware, with a chosen CDB and a
 * few state bytes, and reports how it ends. Used to take the HLE's answers for
 * commands the firmware handles from the firmware itself (docs/PCFX_CD_MCU.md,
 * "HLE changes made from the firmware"). No SDL, no window, no disc.
 *
 *   cc -std=gnu11 -O2 -Imednafen/cdrom -o upd7810_handler_probe \
 *      tests/upd7810_handler_probe.c mednafen/cdrom/upd7810.c
 *   ./upd7810_handler_probe FIRMWARE.BIN ENTRY_HEX CDB_HEX [options]
 *
 *   ENTRY_HEX  the handler address (dispatch table, DRIVE_MCU_FINDINGS.md 3.2)
 *   CDB_HEX    the CDB bytes as one hex string, e.g. 1600000000000000000 (0-12 bytes)
 *   --cb V     C4CBh (default 00h)
 *   --cc V     C4CCh, the device ID (default 02h, the PC-FX board's ID)
 *   --peri V   value read from 8000h-BFFFh (default 40h)
 *   --cycles N cycle limit for the handler run (default 200000)
 *   --trace N  print the first N program counters of the handler run
 *
 * The image is the 32 KB EPROM dump; it is not in this tree. The firmware is
 * first run from reset to its main loop (0A00h), so the RAM clears and the
 * variable setup are the firmware's own. Then the CDB is written to FF0Ah, the
 * handler entry is run, and the run stops at 62B7h (the command's end: the
 * handler's return to the dispatcher, reached on both the good and the error
 * paths), at 0A00h (the restart), or at the cycle limit.
 *
 * Output: the end point, the 61xx error-block entries hit (with the sub-code the
 * MVI in each one loads), and the 18 bytes of sense data at C970h.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "upd7810.h"

static uint8_t rom[0x8000];
static uint8_t sram[0x2000];          /* C000h-DFFFh */
static upd7810_t *cpu;
static uint8_t peri_value = 0x40;
static long pc_hits_0a00;
static long pc_hits_error;
static long trace_left;
static uint16_t error_hits[16];
static uint8_t error_codes[16];

static uint8_t host_read(void *ctx, uint16_t addr)
{
 (void)ctx;
 if (addr < 0x8000)
  return rom[addr];
 if (addr >= 0xc000 && addr < 0xe000)
  return sram[addr - 0xc000];
 return peri_value;
}

static void host_write(void *ctx, uint16_t addr, uint8_t data)
{
 (void)ctx;
 if (addr >= 0xc000 && addr < 0xe000)
  sram[addr - 0xc000] = data;
}

static uint8_t an_in(void *ctx, int channel)
{
 (void)ctx;
 if (channel == 1)
  return 0x00;
 if (channel < 4)
  return 0xff;
 return 0x00;
}

static int hexval(char c)
{
 if (c >= '0' && c <= '9') return c - '0';
 if (c >= 'a' && c <= 'f') return c - 'a' + 10;
 if (c >= 'A' && c <= 'F') return c - 'A' + 10;
 return -1;
}

int main(int argc, char **argv)
{
 FILE *f;
 upd7810_host_t host;
 uint16_t entry;
 uint8_t cdb[12];
 int ncdb = 0, i, n_err = 0;
 long done = 0, cycles = 200000, boot = 0;
 uint8_t cb = 0x00, cc = 0x02;
 const char *end = "cycle limit";
 char *p;

 if (argc < 4)
 {
  fprintf(stderr, "usage: %s FIRMWARE.BIN ENTRY_HEX CDB_HEX [--cb V] [--cc V] [--peri V] [--cycles N]\n", argv[0]);
  return 2;
 }
 entry = (uint16_t)strtol(argv[2], NULL, 16);
 p = argv[3];
 while (p[0] && p[1] && ncdb < 12)
 {
  int hi = hexval(p[0]), lo = hexval(p[1]);
  if (hi < 0 || lo < 0)
   break;
  cdb[ncdb++] = (uint8_t)(hi << 4 | lo);
  p += 2;
 }
 for (i = 4; i < argc; i++)
 {
  if (!strcmp(argv[i], "--cb") && i + 1 < argc)
   cb = (uint8_t)strtol(argv[++i], NULL, 16);
  else if (!strcmp(argv[i], "--cc") && i + 1 < argc)
   cc = (uint8_t)strtol(argv[++i], NULL, 16);
  else if (!strcmp(argv[i], "--peri") && i + 1 < argc)
   peri_value = (uint8_t)strtol(argv[++i], NULL, 16);
  else if (!strcmp(argv[i], "--cycles") && i + 1 < argc)
   cycles = atol(argv[++i]);
  else if (!strcmp(argv[i], "--trace") && i + 1 < argc)
   trace_left = atol(argv[++i]);
  else
  {
   fprintf(stderr, "unknown option %s\n", argv[i]);
   return 2;
  }
 }

 f = fopen(argv[1], "rb");
 if (!f || fread(rom, 1, sizeof(rom), f) != sizeof(rom))
 {
  fprintf(stderr, "cannot read a 32 KB image from %s\n", argv[1]);
  return 2;
 }
 fclose(f);

 memset(&host, 0, sizeof(host));
 host.read = host_read;
 host.write = host_write;
 host.an_in = an_in;
 cpu = calloc(1, sizeof(*cpu));
 if (!cpu)
  return 2;
 host.ctx = cpu;
 upd7810_init(cpu, &host);

 /* Boot to the main loop (0A00h) with the firmware's own init. */
 while (boot < 2000000 && pc_hits_0a00 < 2)
 {
  if (cpu->ppc.w.l == 0x0a00)
   pc_hits_0a00++;
  boot += upd7810_execute(cpu, 1);
 }
 if (pc_hits_0a00 < 2)
 {
  fprintf(stderr, "firmware did not reach its main loop\n");
  return 1;
 }

 /* Set up the command: the CDB at FF0Ah, the state bytes, and the entry. */
 for (i = 0; i < 12; i++)
  cpu->iram[0x0a + i] = i < ncdb ? cdb[i] : 0x00;
 sram[0x4cb] = cb;
 sram[0x4cc] = cc;
 /* The dispatcher sets the 12-byte flag (C4A1h bit 2) for opcodes A0h-BFh. */
 sram[0x4a1] = (uint8_t)((sram[0x4a1] & ~0x04) | (ncdb && cdb[0] >= 0xa0 ? 0x04 : 0x00));
 cpu->sp.w.l = 0x0000;
 cpu->pc.w.l = entry;
 cpu->iff = 0;

 /* Run the handler. */
 while (done < cycles)
 {
  uint16_t pc = cpu->ppc.w.l;
  if (trace_left > 0)
  {
   printf("  pc %04x\n", pc);
   trace_left--;
  }
  if (pc == 0x62b7)
  {
   end = "62B7 (command end)";
   break;
  }
  if (pc == 0x0a00)
  {
   end = "0A00 (restarted the main loop)";
   break;
  }
  if (pc >= 0x61d0 && pc < 0x6260)
  {
   pc_hits_error++;
   if (n_err < 16 && (n_err == 0 || error_hits[n_err - 1] != pc))
   {
    error_hits[n_err] = pc;
    error_codes[n_err] = rom[pc + 1];   /* the MVI L immediate */
    n_err++;
   }
  }
  done += upd7810_execute(cpu, 1);
 }

 printf("entry=%04x cdb=", entry);
 for (i = 0; i < ncdb; i++)
  printf("%02x", cdb[i]);
 printf(" cb=%02x cc=%02x peri=%02x\n", cb, cc, peri_value);
 printf("end: %s, pc=%04x, cycles=%ld\n", end, cpu->pc.w.l, done);
 printf("error block:");
 for (i = 0; i < n_err; i++)
  printf(" %04x(%02x)", error_hits[i], error_codes[i]);
 if (!n_err)
  printf(" none");
 printf("\n");
 printf("sense C970h:");
 for (i = 0; i < 18; i++)
  printf(" %02x", sram[0x970 + i]);
 printf("\n");
 free(cpu);
 return 0;
}
