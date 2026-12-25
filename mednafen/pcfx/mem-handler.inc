/* EXBRAM_PLUGGED: whether an FX-BMP is in the slot (the includer may define it; plugged when not). */
#ifndef EXBRAM_PLUGGED
#define EXBRAM_PLUGGED 1
#endif
#include "../mednafen-endian.h"

// The PC-FXGA BIOS exposes a small external PIO handshake in this mirrored
// address window.  Bully Off uses the BIOS helpers while starting up.
static uint8 PCFXGA_PIORegs[8];

static uint8 PCFXGA_PIORead8(uint32 A)
{
 return PCFXGA_PIORegs[A & 7];
}

static uint16 PCFXGA_PIORead16(uint32 A)
{
 return (uint16)(PCFXGA_PIORead8(A) | ((uint16)PCFXGA_PIORead8(A + 1) << 8));
}

static void PCFXGA_PIOWrite8(uint32 A, uint8 V)
{
 const uint32 o = A & 7;
 PCFXGA_PIORegs[o] = V;

 if(o == 6)
 {
  switch(V & 0x0F)
  {
   case 0x08: PCFXGA_PIORegs[4] |=  0x08; break;
   case 0x09: PCFXGA_PIORegs[4] &= ~0x08; break;
   case 0x0A: PCFXGA_PIORegs[4] &= ~0x04; break;
   case 0x0B: PCFXGA_PIORegs[4] |=  0x04; break;
  }
 }
}

static void PCFXGA_PIOWrite16(uint32 A, uint16 V)
{
 PCFXGA_PIOWrite8(A, (uint8)V);
 PCFXGA_PIOWrite8(A + 1, (uint8)(V >> 8));
}

static uint8 MDFN_FASTCALL mem_rbyte(v810_timestamp_t *timestamp, uint32 A)
{
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK;
  return(RAM[A]);
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK;
  return(0xFF);
 }
 else if(A >= 0xF8000000 && A <= 0xFFEFFFFF)
 {
  (*timestamp) += 2;
  return(PCFXGA_PIORead8(A));
 }
 else if(A >= 0xF0000000)	// BIOS ROM mirrored throughout 0xF0000000-0xFFFFFFFF, the "official" location
				// is at 0xFFF00000(what about on a PC-FXGA??)
 {
  (*timestamp) += v810_fit_rom_wait;
  return(BIOSROM[A & 0xFFFFF]);
 }
 else if(A >= 0xAC000000 && A <= 0xAFFFFFFF)
 {
  /* DIAG9 K10: LD.B from the KING data-port window returns the low byte of the next KRAM word and consumes the whole word
     (the next read returns the following word), exactly like IN.B from 0x604 / 0x605. */
  return(port_rbyte(timestamp, 0x604 | (A & 1)));
 }
 else if(A >= 0xE0000000 && A <= 0xE7FFFFFF && !(A & 1))
 {

  //printf("%d\n", (A - 0xE0000000) >> 1);
  return(BackupRAM[(A & 0xFFFF) >> 1]);
 }
 else if(A >= 0xE8000000 && A <= 0xE9FFFFFF)
 {
  if(!(BackupControl & 0x2))
  {
   FXDBG("Read8 from external BRAM when not enabled.");
  }
  if(!EXBRAM_PLUGGED)
   return(0xFF);   /* no FX-BMP in the slot: open bus */

  return(ExBackupRAM[(A & 0xFFFF) >> 1]);
 }
 else if(A >= 0x80000000 && A <= 0x807FFFFF)
 {
  //FXDBG("Mem->IO B Read Translation: %08x -> %08x", A, A & 0x7FFFFF);
  return(port_rbyte(timestamp, A & 0x7FFFFF));
 }
 FXDBG("Unknown byte read: %08x", A);
 return(0xFF);
}

static uint16 MDFN_FASTCALL mem_rhword(v810_timestamp_t *timestamp, uint32 A)
{
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK;
  return(le16toh(*(uint16*)&RAM[A]));
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK;
  return(0xFFFF);
 }
 else if(A >= 0xF8000000 && A <= 0xFFEFFFFF)
 {
  (*timestamp) += 2;
  return(PCFXGA_PIORead16(A));
 }
 else if(A >= 0xF0000000)       // BIOS ROM mirrored throughout 0xF0000000-0xFFFFFFFF, the "official" location
                                // is at 0xFFF00000
 {
  (*timestamp) += v810_fit_rom_wait;
  return(le16toh(*(uint16 *)&BIOSROM[A & 0xFFFFF]));
 }
 else if(A >= 0xA0000000 && A <= 0xA3FFFFFF)
 {
  BUSHOLD_R
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KBUS_RDONE
  return(FXVCE_Read16(0x4));
 }
 else if(A >= 0xA4000000 && A <= 0xA7FFFFFF)
 {
  BUSHOLD_R
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KBUS_RDONE
  return(VDC_Read16(fx_vdc_chips[0], 1, false));
 }
 else if(A >= 0xA8000000 && A <= 0xABFFFFFF)
 {
  BUSHOLD_R
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KBUS_RDONE
  return(VDC_Read16(fx_vdc_chips[1], 1, false));
 }
 else if(A >= 0xAC000000 && A <= 0xAFFFFFFF)
 {
  BUSHOLD_R
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KBUS_RDONE
  (*timestamp) += KING_KRAMReadWaitCycles(*timestamp, 0x604);
  uint16 ret = KING_Read16((*timestamp), 0x604);
  return ret;
 }
 else if(A >= 0xB0000000 && A <= 0xBFFFFFFF) // Write only
 {
  return(0);
 }
 else if(A >= 0xE0000000 && A <= 0xE7FFFFFF)
 {

  //printf("%d\n", (A - 0xE0000000) >> 1);
  return(BackupRAM[(A & 0xFFFF) >> 1]);
 }
 else if(A >= 0xE8000000 && A <= 0xE9FFFFFF)
 {
  if(!(BackupControl & 0x2))
  {
   FXDBG("Read16 from external BRAM when not enabled.");
  }
  if(!EXBRAM_PLUGGED)
   return(0xFFFF);   /* no FX-BMP in the slot: open bus */

  return(ExBackupRAM[(A & 0xFFFF) >> 1]);
 }
 else if(A >= 0x80000000 && A <= 0x807FFFFF)
 {
  //FXDBG("Mem->IO H Read Translation: %08x -> %08x", A, A & 0x7FFFFF);

  return(port_rhword(timestamp, A & 0x7FFFFF));
 }
 FXDBG("Unknown hword read: %08x", A);

 return(0xFFFF);
}

static uint32 MDFN_FASTCALL mem_rword(v810_timestamp_t *timestamp, uint32 A)
{
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK;
  return(le32toh(*(uint32*)&RAM[A]));
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK;
  return(0xFFFFFFFF);
 }
 else if(A >= 0xB0000000 && A <= 0xBFFFFFFF) // Write only
 {
  return(0);
 }
 else
 {
  uint32 ret;

  FXDBG("Warning:  mem_rword() called for 16-bit bus access: %08x", A);

  ret = mem_rhword(timestamp, A);
  ret |= mem_rhword(timestamp, A | 2) << 16;

  return(ret);
 }

 FXDBG("Unknown word read: %08x", A);

 return(0xFFFFFFFF);
}

static void MDFN_FASTCALL mem_wbyte(v810_timestamp_t *timestamp, uint32 A, uint8 V)
{
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK_W;
  RAM[A] = V;
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK_W;
 }
 else if(A >= 0xF8000000 && A <= 0xFFEFFFFF)
 {
  (*timestamp) += 2;
  PCFXGA_PIOWrite8(A, V);
 }
 else if(A >= 0xBC000000 && A <= 0xBFFFFFFF)
 {
  /* DIAG9 K10 on a console: ST.B to the KING data-port window writes ONE KRAM word with the byte in its lane and zero in
     the other (ST.B 0xCC -> 0x00CC, at an odd address 0x99 -> 0x9900) and advances the KRAM pointer, i.e. it is OUT.B to
     0x604 / 0x605.  The window offset only picks the lane. */
  port_wbyte(timestamp, 0x604 | (A & 1), V);
 }
 else if(A >= 0xE0000000 && A <= 0xE7FFFFFF && !(A & 1))
 {
  if(BackupControl & 0x1)
  {
   BackupRAM[(A & 0xFFFF) >> 1] = V;
  }
 }
 else if(A >= 0xE8000000 && A <= 0xE9FFFFFF)
 {
  //printf("ExWrite: %08x", A);
  if((BackupControl & 0x2) && EXBRAM_PLUGGED)
  {
   ExBackupRAM[(A & 0xFFFF) >> 1] = V;
  }
 }
 else if(A >= 0x80000000 && A <= 0x807FFFFF)
 {
  //FXDBG("Mem->IO B Write Translation: %08x %02x -> %08x", A, V, A & 0x7FFFFF);
  port_wbyte(timestamp, A & 0x7FFFFF, V);
 }
}

static void MDFN_FASTCALL mem_whword(v810_timestamp_t *timestamp, uint32 A, uint16 V)
{
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK_W;
  *(uint16*)&RAM[A] = htole16(V);
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK_W;
 }
 else if(A >= 0xF8000000 && A <= 0xFFEFFFFF)
 {
  (*timestamp) += 2;
  PCFXGA_PIOWrite16(A, V);
 }
 else if(A >= 0xE0000000 && A <= 0xE7FFFFFF)
 {

  if(BackupControl & 0x1)
  {
   BackupRAM[(A & 0xFFFF) >> 1] = (uint8)V;
  }
 }
 else if(A >= 0xE8000000 && A <= 0xE9FFFFFF)
 {
  //printf("ExWrite16: %08x", A);
  if((BackupControl & 0x2) && EXBRAM_PLUGGED)
  {
   ExBackupRAM[(A & 0xFFFF) >> 1] = (uint8)V;
  }
 }
 else if(A >= 0xA4000000 && A <= 0xABFFFFFF)
 {
  /* a write into a VDC's read window changes nothing (FE_game hwtest4 page 1 (c), console: 0/128 words landed) but
     takes as long as a read through it (MOVBSU ->0xA4000000 3180..3210 clk, <-0xA4000000 3180..3195): time only */
  BUSHOLD_R
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KBUS_RDONE
 }
 else if(A >= 0xB0000000 && A <= 0xB3FFFFFF)
 {
  BUSHOLD_W
  KBUS_W
  (*timestamp) += KING_IOBusWrite(*timestamp, A);
  FXVCE_Write16(0x4, V);
 }
 else if(A >= 0xB4000000 && A <= 0xB7FFFFFF)
 {
  BUSHOLD_W
  KBUS_W
  (*timestamp) += KING_IOBusWrite(*timestamp, A);
  VDC_Write16(fx_vdc_chips[0], 1, V);
 }
 else if(A >= 0xB8000000 && A <= 0xBBFFFFFF)
 {
  BUSHOLD_W
  KBUS_W
  (*timestamp) += KING_IOBusWrite(*timestamp, A);
  VDC_Write16(fx_vdc_chips[1], 1, V);
 }
 else if(A >= 0xBC000000 && A <= 0xBFFFFFFF)
 {
  uint32 wait;
  BUSHOLD_W
  KBUS_W
  wait = KING_KRAMWriteWaitCycles(*timestamp, 0x604);
  (*timestamp) += wait;
  KING_Write16((*timestamp), 0x604, V);
 }
 else if(A >= 0x80000000 && A <= 0x807FFFFF)
 {
  //FXDBG("Mem->IO H Write Translation: %08x %04x -> %08x", A, V, A & 0x7FFFFF);

  port_whword(timestamp, A & 0x7FFFFF, V);
 }
}

static void MDFN_FASTCALL mem_wword(v810_timestamp_t *timestamp, uint32 A, uint32 V)
{
#ifdef HAVE_HUC6273
 if(A >= 0x80500000 && A <= 0x8053FFFF)
 {
  if(WantHuC6273)
  {
   (*timestamp) += 4;
   HuC6273_SetTime(*timestamp);
   HuC6273_Write32(A & 0x7FFFFF, V);
   return;
  }
 }
#endif
 if(A <= 0x001FFFFF)
 {
  RAMLPCHECK_W_SZ(1);
  *(uint32*)&RAM[A] = htole32(V);
 }
 else if(A <= 0x00FFFFFF)
 {
  RAMLPCHECK_W_SZ(1);
 }
 else if(A >= 0xA4000000 && A <= 0xABFFFFFF) // Read only: timed as two reads (see mem_whword)
 {
  mem_whword(timestamp, A, V);
  mem_whword(timestamp, A | 2, V >> 16);
 }
 else if(A >= 0xA0000000 && A <= 0xAFFFFFFF) // Read only
 {

 }
 else
 {
  FXDBG("Warning:  mem_wword() called for 16-bit bus access: %08x", A);
  mem_whword(timestamp, A, V);
  mem_whword(timestamp, A | 2, V >> 16);
 }
}
