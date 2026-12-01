/*
 * Bring-up trace for the PC-FX CD drive firmware on the bare uPD78C10 core.
 * No SDL, no window, no disc. Used to find what the firmware waits for before
 * it accepts a SCSI command (docs/PCFX_CD_MCU.md, "Bring-up findings").
 *
 *   cc -std=gnu11 -O2 -Imednafen/cdrom -o upd7810_bringup_trace \
 *      tests/upd7810_bringup_trace.c mednafen/cdrom/upd7810.c
 *   ./upd7810_bringup_trace FIRMWARE.BIN [--cycles N] [--peri V] [--an47 V]
 *                           [--int2 N] [--log-writes]
 *
 * The image is the 32 KB EPROM dump (Rev A or Rev B); it is not in this tree.
 *
 * Model (what the bus must answer; every value is a guess until checked):
 *   - AN0, AN2, AN3 read high and AN1 low: the device-ID pull-ups of the PC-FX
 *     board (the firmware reads C4CCh = 2 from them, see 41C1).
 *   - AN4-AN7 (lid switch, sled end switch, two spares) read --an47 (default FFh).
 *   - Reads of 8000h-BFFFh (the mechanism window 9xxx and the gate array A0xx)
 *     return --peri (default 40h: 9003h bit 6, the ACK that 41F1 waits for, set).
 *   - --int2 N asserts INT2 (falling edge) every N machine cycles.
 *
 * Output: the firmware's mode and sub-state bytes, how often the command path
 * (0A42h, 4704h) ran, and optionally every write to the mode bytes.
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
static uint8_t an47_value = 0xff;
static int log_writes;
static long peri_reads[0x10000];
static long pc_hits[0x10000];

static uint8_t host_read(void *ctx, uint16_t addr)
{
 (void)ctx;
 if (addr < 0x8000)
  return rom[addr];
 if (addr >= 0xc000 && addr < 0xe000)
  return sram[addr - 0xc000];
 peri_reads[addr]++;
 return peri_value;
}

static void host_write(void *ctx, uint16_t addr, uint8_t data)
{
 (void)ctx;
 if (addr >= 0xc000 && addr < 0xe000)
 {
  if (log_writes && (addr == 0xc40e || addr == 0xc403 || addr == 0xc402 || addr == 0xc407))
   printf("write %04x=%02x at pc=%04x\n", addr, data, cpu->ppc.w.l);
  sram[addr - 0xc000] = data;
 }
}

static uint8_t an_in(void *ctx, int channel)
{
 (void)ctx;
 if (channel == 1)
  return 0x00;
 if (channel < 4)
  return 0xff;
 return an47_value;
}

int main(int argc, char **argv)
{
 FILE *f;
 upd7810_host_t host;
 long cycles = 30000000, done = 0, next_int2 = 0, int2_period = 0;
 int i;

 if (argc < 2)
 {
  fprintf(stderr, "usage: %s FIRMWARE.BIN [--cycles N] [--peri V] [--an47 V] [--int2 N] [--log-writes]\n", argv[0]);
  return 2;
 }
 for (i = 2; i < argc; i++)
 {
  if (!strcmp(argv[i], "--cycles") && i + 1 < argc)
   cycles = atol(argv[++i]);
  else if (!strcmp(argv[i], "--peri") && i + 1 < argc)
   peri_value = (uint8_t)strtol(argv[++i], NULL, 0);
  else if (!strcmp(argv[i], "--an47") && i + 1 < argc)
   an47_value = (uint8_t)strtol(argv[++i], NULL, 0);
  else if (!strcmp(argv[i], "--int2") && i + 1 < argc)
   int2_period = atol(argv[++i]);
  else if (!strcmp(argv[i], "--log-writes"))
   log_writes = 1;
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

 while (done < cycles)
 {
  pc_hits[cpu->ppc.w.l]++;
  if (int2_period && done >= next_int2)
  {
   next_int2 = done + int2_period;
   upd7810_set_input(cpu, UPD7810_LINE_INTF2, 1);
   upd7810_set_input(cpu, UPD7810_LINE_INTF2, 0);
  }
  done += upd7810_execute(cpu, 1);
 }

 printf("end pc=%04x cycles=%ld\n", cpu->pc.w.l, done);
 printf("C402=%02x C40E=%02x C403=%02x C407=%02x C4DC=%02x C4DF=%02x C4D0=%02x C4CC=%02x\n",
        sram[0x402], sram[0x40e], sram[0x403], sram[0x407], sram[0x4dc], sram[0x4df],
        sram[0x4d0], sram[0x4cc]);
 printf("hits: restart 0a00=%ld  command-gate 0a42=%ld  receive-cdb 4704=%ld  init 4000=%ld\n",
        pc_hits[0x0a00], pc_hits[0x0a42], pc_hits[0x4704], pc_hits[0x4000]);
 printf("peripheral reads of 9003h=%ld, A08Ch=%ld, A08Bh=%ld\n",
        peri_reads[0x9003], peri_reads[0xa08c], peri_reads[0xa08b]);
 free(cpu);
 return 0;
}
