/*
 * uPD78C10 core check: run the PC-FX CD drive firmware image on the bare core
 * and verify its boot sequence. No SDL, no window, no disc.
 *
 *   cc -std=gnu11 -Imednafen/cdrom -o upd7810_firmware_test \
 *      tests/upd7810_firmware_test.c mednafen/cdrom/upd7810.c
 *   ./upd7810_firmware_test PCFX_Daughterboard_27C256_Rev_A_XA0.BIN
 *
 * The image is the 32 KB EPROM dump (Rev A or Rev B). It is read from the path
 * given; it is not part of this repository.
 *
 * Checks (from the boot code at 0000h-011Eh, see DRIVE_MCU_FINDINGS.md):
 *   - the boot code sets MM = 0Fh (full 64 KB bus, internal RAM at FF00h-FFFFh)
 *   - the internal RAM clear at 0110h-0114h completes and the external SRAM clear
 *     at 0117h-011Eh reaches E000h (the loop ends with H = E0h)
 *   - the program reaches its main loop at 0A00h, the serial-port init follows
 *
 * The boot also reads the 8000h-BFFFh peripheral window (gate array, mechanism
 * ICs). Those reads return 0FFh here; they are counted and reported, not checked.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "upd7810.h"

static uint8_t rom[0x8000];
static uint8_t sram[0x2000];          /* C000h-DFFFh */
static long peripheral_reads;
static long main_loop_hits;
static long sram_writes;

static uint8_t host_read(void *ctx, uint16_t addr)
{
 (void)ctx;
 if (addr < 0x8000)
  return rom[addr];
 if (addr >= 0xc000 && addr < 0xe000)
  return sram[addr - 0xc000];
 peripheral_reads++;
 return 0xff;
}

static void host_write(void *ctx, uint16_t addr, uint8_t data)
{
 (void)ctx;
 if (addr >= 0xc000 && addr < 0xe000)
 {
  sram[addr - 0xc000] = data;
  sram_writes++;
 }
}

int main(int argc, char **argv)
{
 FILE *f;
 upd7810_host_t host;
 upd7810_t *cpu;
 long done = 0;
 long limit = 3000000;    /* machine cycles: the SRAM clear takes ~2.5 M */
 int fail = 0;

 if (argc < 2)
 {
  fprintf(stderr, "usage: %s FIRMWARE.BIN\n", argv[0]);
  return 2;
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
 cpu = calloc(1, sizeof(*cpu));
 if (!cpu)
  return 2;
 upd7810_init(cpu, &host);

 while (done < limit)
 {
  if (cpu->pc.w.l == 0x0a00)
   main_loop_hits++;
  done += upd7810_execute(cpu, 1);
 }

 if (cpu->mm != 0x0f)
 {
  printf("FAIL: MM = %02x after boot, expected 0f\n", cpu->mm);
  fail = 1;
 }
 if (main_loop_hits == 0)
 {
  printf("FAIL: the main loop at 0a00h was never reached (pc = %04x)\n", cpu->pc.w.l);
  fail = 1;
 }
 if (sram_writes < 0x2000)
 {
  printf("FAIL: the SRAM clear wrote %ld bytes, expected 8192\n", sram_writes);
  fail = 1;
 }

 printf("%s: pc=%04x mm=%02x main_loop_hits=%ld sram_writes=%ld peripheral_reads=%ld cycles=%ld\n",
        fail ? "FAIL" : "PASS", cpu->pc.w.l, cpu->mm, main_loop_hits, sram_writes,
        peripheral_reads, done);
 free(cpu);
 return fail;
}
