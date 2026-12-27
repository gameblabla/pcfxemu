#include "../mednafen-endian.h"

static uint8 MDFN_FASTCALL port_rbyte_(v810_timestamp_t *timestamp, uint32 A);
static uint8 MDFN_FASTCALL port_rbyte(v810_timestamp_t *timestamp, uint32 A)
{ uint8 v = port_rbyte_(timestamp, A); KBUS_RDONE return v; }
static uint8 MDFN_FASTCALL port_rbyte_(v810_timestamp_t *timestamp, uint32 A)
{
 BUSHOLD_R
 if(A <= 0x0FF)
  return(FXINPUT_Read8(A, (*timestamp)));
 else if(A >= 0x100 && A <= 0x2FF) // SOUNDBOX dummy
 {
  (*timestamp) += 4;
 }
 else if(A >= 0x300 && A <= 0x3FF) // FXVCE
 {
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KING_Update(*timestamp);        /* the raster counter and blanking flag as of this read */
  return(FXVCE_ReadStatus16(*timestamp, A));
 }
 else if(A >= 0x400 && A <= 0x5FF) // 0x400-0x4FF: VDC-A ; 0x500-0x5FF: VDC-B
 {
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  /* A byte access is a whole one: the odd address has the upper half, and either moves MARR on. pcfxengine's hardware tests
     A43-A46 (console 2026-12-27) */
  return(VDC_Read16(fx_vdc_chips[(A >> 8) & 0x1], (A & 4) >> 2, false) >> ((A & 1) << 3));
 }
 else if(A >= 0x600 && A <= 0x6FF)
 {
  uint8 v;
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  (*timestamp) += KING_KRAMReadWaitCycles(*timestamp, A);
  v = KING_Read8((*timestamp), A);
  (*timestamp) += KING_DMAWedgeStallCycles();
  return(v);
 }
 else if(A >= 0x700 && A <= 0x7FF)
 {
  if(!(A & 1))
  {
   FXDBG("ExBusReset B Read");
   return(ExBusReset);
  }
  return(0);
 }
 else if(A >= 0xc00 && A <= 0xCFF) // Backup memory control
 {
  switch(A & 0xC0)
  {
   case 0x80: return(BackupControl);
   case 0x00: return(Last_VDC_AR[0]);
   case 0x40: return(Last_VDC_AR[1]);
   case 0xC0: return(0x0001);      /* gate array version: a console reads 0001 (FE_game KRAM lab page 3) */
  }
 }
 else if(A >= 0xd00 && A <= 0xDFF) // system board: 0x0D00 DRAM refresh mask (reads 0), 0x0D40 I/O wait states
 {
  if((A & 0xC0) == 0x40) return(KING_SysWaitStatesRead());
  return(0);
 }
 else if(A >= 0xe00 && A <= 0xeff)
 {
  return(PCFXIRQ_Read8(A));
 }
 else if(A >= 0xf00 && A <= 0xfff)
 {
  OBUS (*timestamp) += TimerExtra;
  return(FXTIMER_Read8(A, (*timestamp)));
 }
 #ifdef HAVE_HUC6273
 else if((A & 0x7FFFFFFF) >= 0x500000 && (A & 0x7FFFFFFF) <= 0x53ffff)
 {
  if(WantHuC6273)
   { HuC6273_SetTime(*timestamp); return(HuC6273_Read8(A)); }
 }
 #endif
 FXDBG("Unknown 8-bit port read: %08x", A);

 return(0x00);
}

static uint16 MDFN_FASTCALL port_rhword_(v810_timestamp_t *timestamp, uint32 A);
/* (the bus hold's KING-bus read return, see core.c) */
static uint16 MDFN_FASTCALL port_rhword(v810_timestamp_t *timestamp, uint32 A)
{ uint16 v = port_rhword_(timestamp, A); KBUS_RDONE if(KBUSA(A)) KPOSTHOLD return v; }
static uint16 MDFN_FASTCALL port_rhword_(v810_timestamp_t *timestamp, uint32 A)
{
 BUSHOLD_R
 if(A <= 0x0FF)
  return(FXINPUT_Read16(A, (*timestamp)));
 else if(A >= 0x100 && A <= 0x2FF) // SOUNDBOX dummy
 {
  (*timestamp) += 4;
 }
 else if(A >= 0x300 && A <= 0x3FF) // FXVCE
 {
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  KING_Update(*timestamp);        /* the raster counter and blanking flag as of this read */
  return(FXVCE_ReadStatus16(*timestamp, A));
 }
 else if(A >= 0x400 && A <= 0x5FF) // 0x400-0x4FF: VDC-A ; 0x500-0x5FF: VDC-B
 {
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  return(VDC_Read16(fx_vdc_chips[(A >> 8) & 0x1], (A & 4) >> 2, false));
 }
 else if(A >= 0x600 && A <= 0x6FF)
 {
  uint16 v;
  KBUS_R
  (*timestamp) += KING_IOBusRead(*timestamp, A);
  (*timestamp) += KING_KRAMReadWaitCycles(*timestamp, A);
  v = KING_Read16((*timestamp), A);
  (*timestamp) += KING_DMAWedgeStallCycles();
  return(v);
 }
 else if(A >= 0x700 && A <= 0x7FF)
 {
  FXDBG("ExBusReset H Read");

  return(ExBusReset);
 }
 else if(A >= 0xc00 && A <= 0xCFF) // Backup memory control
 {
  switch(A & 0xC0)
  {
   case 0x80: return(BackupControl);
   case 0x00: return(Last_VDC_AR[0]);
   case 0x40: return(Last_VDC_AR[1]);
   case 0xC0: return(0x0001);      /* gate array version: a console reads 0001 (FE_game KRAM lab page 3) */
  }
 }
 else if(A >= 0xd00 && A <= 0xDFF) // system board: 0x0D00 DRAM refresh mask (reads 0), 0x0D40 I/O wait states
 {
  if((A & 0xC0) == 0x40) return(KING_SysWaitStatesRead());
  return(0);
 }
 else if(A >= 0xe00 && A <= 0xeff)
 {
  return(PCFXIRQ_Read16(A));
 }
 else if(A >= 0xf00 && A <= 0xfff)
 {
  OBUS (*timestamp) += TimerExtra;
  return(FXTIMER_Read16(A, (*timestamp)));
 }
 #ifdef HAVE_HUC6273
 else if((A & 0x7FFFFFFF) >= 0x500000 && (A & 0x7FFFFFFF) <= 0x53ffff)
 {
  if(WantHuC6273)
   { HuC6273_SetTime(*timestamp); return(HuC6273_Read16(A)); }
 }
 #endif
 FXDBG("Unknown 16-bit port read: %08x", A);

 return(0x00);
}

static void MDFN_FASTCALL port_wbyte(v810_timestamp_t *timestamp, uint32 A, uint8 V)
{
 BUSHOLD_W
  if(A <= 0x0FF)
   FXINPUT_Write8(A, V, (*timestamp));
  else if(A >= 0x100 && A <= 0x1FF)
  {
   (*timestamp) += 2;
   SoundBox_Write(A, V, (*timestamp));
  }
  else if(A >= 0x200 && A <= 0x2FF)
  {
   (*timestamp) += 2;
   RAINBOW_Write8(A, V);
  }
  else if(A >= 0x300 && A <= 0x3FF) // FXVCE
  {
   KBUS_W
   (*timestamp) += KING_IOBusWrite(*timestamp, A);
   if(A & 0x4) KING_VCEPaletteWriteAt(*timestamp, KING_IOWriteLandsAt(), V);
   FXVCE_Write16(A, V);
  }
  else if(A >= 0x400 && A <= 0x5FF) // 0x400-0x4FF: VDC-A ; 0x500-0x5FF: VDC-B
  {
   KBUS_W
   (*timestamp) += KING_IOBusWrite(*timestamp, A);

   /* A byte writes a whole word: at the odd address it is the upper half, and the other half is 0 (A43-A46, see port_rbyte_). */
   const uint16 V16 = (A & 1) ? V << 8 : V;
   if(!(A & 4))
    Last_VDC_AR[(A >> 8) & 0x1] = V16;
   { static unsigned n;
     if(pcfx_env.vdc_trace == 1 && (A & 4) && (Last_VDC_AR[(A >> 8) & 0x1] & 0x1F) == 5 && (unsigned)V810_GetPC() < 0xFFF00000u && n++ < 300) fprintf(stderr, "[VDCCR] chip %d CR=%04x pc %08x\n", (A >> 8) & 1, V16, (unsigned)V810_GetPC()); }

   VDC_Write16(fx_vdc_chips[(A >> 8) & 0x1], (A & 4) >> 2, V16);
  }
  else if(A >= 0x600 && A <= 0x6FF)
  {
   /* a KRAM data word goes through the latch; anything else is a plain write cycle (see KING_IOBusWrite) */
   KBUS_W
   if(KING_IsKRAMDataWrite(A))
    (*timestamp) += KING_KRAMWriteWaitCycles(*timestamp, A);
   else
    (*timestamp) += KING_IOBusWrite(*timestamp, A);
   KING_Write8((*timestamp), A, V);
  }
  else if(A >= 0x700 && A <= 0x7FF)
  {
   if(!(A & 1))
   {
    FXDBG("ExBusReset B Write: %02x", V & 1);
    ExBusReset = V & 1;
   }
  }
  else if(A >= 0xc00 && A <= 0xCFF)
  {
   switch(A & 0xC1)
   {
    case 0x80: BackupControl = V & 0x3;
               break;

    default:   FXDBG("Port 8-bit write: %08x %02x", A, V);
               break;
   }
  }
  else if(A >= 0xd00 && A <= 0xdff)
  {
   if((A & 0xC0) == 0x40) KING_SysWaitStatesWrite(V);
  }
  else if(A >= 0xe00 && A <= 0xeff)
  {
   FXDBG("IRQ write8: %08x %02x", A, V);
   PCFXIRQ_Write16(A, V);
  }
  #ifdef HAVE_HUC6273
  else if((A & 0x7FFFFFFF) >= 0x500000 && (A & 0x7FFFFFFF) <= 0x53ffff)
  {
   if(WantHuC6273)
    { HuC6273_SetTime(*timestamp); HuC6273_Write16(A, V); }
  }
  #endif
}

static void MDFN_FASTCALL port_whword(v810_timestamp_t *timestamp, uint32 A, uint16 V)
{
 BUSHOLD_W
  if(A <= 0x0FF)
   FXINPUT_Write16(A, V, (*timestamp));
  else if(A >= 0x100 && A <= 0x1FF)
  {
   (*timestamp) += 2;
   SoundBox_Write(A, V, (*timestamp));
  }
  else if(A >= 0x200 && A <= 0x2FF)
  {
   (*timestamp) += 2;
   RAINBOW_Write16(A, V);
  }
  else if(A >= 0x300 && A <= 0x3FF)
  {
   KBUS_W
   (*timestamp) += KING_IOBusWrite(*timestamp, A);
   if(A & 0x4) KING_VCEPaletteWriteAt(*timestamp, KING_IOWriteLandsAt(), V);
   FXVCE_Write16(A, V);
  }
  else if(A >= 0x400 && A <= 0x5FF) // 0x400-0x4FF: VDC-A ; 0x500-0x5FF: VDC-B
  {
   KBUS_W
   (*timestamp) += KING_IOBusWrite(*timestamp, A);

   if(!(A & 4))
    Last_VDC_AR[(A >> 8) & 0x1] = V;
   { static unsigned n;
     if(pcfx_env.vdc_trace == 1 && (A & 4) && (Last_VDC_AR[(A >> 8) & 0x1] & 0x1F) == 5 && (unsigned)V810_GetPC() < 0xFFF00000u && n++ < 300) fprintf(stderr, "[VDCCR] chip %d CR=%04x pc %08x\n", (A >> 8) & 1, V, (unsigned)V810_GetPC()); }

   VDC_Write16(fx_vdc_chips[(A >> 8) & 0x1], (A & 4) >> 2, V);
  }
  else if(A >= 0x600 && A <= 0x6FF)
  {
   /* a KRAM data word goes through the latch; anything else is a plain write cycle (see KING_IOBusWrite) */
   KBUS_W
   if(KING_IsKRAMDataWrite(A))
    (*timestamp) += KING_KRAMWriteWaitCycles(*timestamp, A);
   else
    (*timestamp) += KING_IOBusWrite(*timestamp, A);
   KING_Write16((*timestamp), A, V);
  }
  else if(A >= 0x700 && A <= 0x7FF)
  {
   ExBusReset = V & 1;
   FXDBG("ExBusReset H Write: %04x", V);
  }
  else if(A >= 0xc00 && A <= 0xCFF)
  {
   switch(A & 0xC0)
   {
    case 0x80: BackupControl = V & 0x3; 
	       break;

    default:   FXDBG("Port 16-bit write: %08x %04x", A, V);
	       break;
   }
  }
  else if(A >= 0xd00 && A <= 0xdff)
  {
   if((A & 0xC0) == 0x40) KING_SysWaitStatesWrite(V);
  }
  else if(A >= 0xe00 && A <= 0xeff)
  { 
   PCFXIRQ_Write16(A, V);
  }
  else if(A >= 0xF00 && A <= 0xFFF)
  {
   FXTIMER_Write16(A, V, (*timestamp));
  }
  #ifdef HAVE_HUC6273
  else if((A & 0x7FFFFFFF) >= 0x500000 && (A & 0x7FFFFFFF) <= 0x53ffff)
  {
   if(WantHuC6273)
    { HuC6273_SetTime(*timestamp); HuC6273_Write16(A, V); }
  }
  #endif
}
