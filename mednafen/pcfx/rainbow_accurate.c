/******************************************************************************/
/* Mednafen NEC PC-FX Emulation Module                                        */
/******************************************************************************/
/* rainbow.cpp:
**  Copyright (C) 2006-2019 Mednafen Team
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

/*
** MJPEG-like decoder based on the algorithm and Huffman data tables provided by David Michel
** of MagicEngine and MagicEngine-FX.
*/

#include "pcfx.h"
#include "rainbow_backend.h"
#include "interrupt.h"
#include "../state_helpers.h"
#include "../clamp.h"
#include <stdlib.h>
#include "idct.h"
#include <stddef.h>
#include <string.h>
#include <stdio.h>
uint8 KING_RB_Fetch(void);
int KING_RB_Peek(void);



static bool ChromaIP;	// Bilinearly interpolate chroma channel

/* Y = luminance/luma, UV = chrominance/chroma */

typedef struct
{
	uint8 val;
	uint8 bitc;	// Bit count for the code.
} HuffmanQuickLUTPair;

static const uint8 zigzag[63] =
{
 0x01, 0x08, 0x10, 0x09, 0x02, 0x03, 0x0A, 0x11,
 0x18, 0x20, 0x19, 0x12, 0x0B, 0x04, 0x05, 0x0C,
 0x13, 0x1A, 0x21, 0x28, 0x30, 0x29, 0x22, 0x1B,
 0x14, 0x0D, 0x06, 0x07, 0x0E, 0x15, 0x1C, 0x23,
 0x2A, 0x31, 0x38, 0x39, 0x32, 0x2B, 0x24, 0x1D,
 0x16, 0x0F, 0x17, 0x1E, 0x25, 0x2C, 0x33, 0x3A,
 0x3B, 0x34, 0x2D, 0x26, 0x1F, 0x27, 0x2E, 0x35,
 0x3C, 0x3D, 0x36, 0x2F, 0x37, 0x3E, 0x3F
};

static const HuffmanQuickLUTPair ac_y_qlut[1 << 12] =
{
 #include "rainbow_acy.inc"
};

static const HuffmanQuickLUTPair ac_uv_qlut[1 << 12] =
{
 #include "rainbow_acuv.inc"
};

static const HuffmanQuickLUTPair dc_y_qlut[1 << 9] =
{
 #include "rainbow_dcy.inc"
};

static const HuffmanQuickLUTPair dc_uv_qlut[1 << 8] =
{
 #include "rainbow_dcuv.inc"
};

static uint8 *DecodeBuffer[2] = { NULL, NULL };
static int32 DecodeFormat[2]; // The format each buffer is in(-1 = invalid, 0 = palettized 8-bit, 1 = YUV)
static uint32 QuantTables[2][64], QuantTablesBase[2][64];	// 0 = Y, 1 = UV

static uint32 DecodeBufferWhichRead;

static int32 RasterReadPos;
static uint16 Control;
static uint16 NullRunY, NullRunU, NullRunV, HSync;
static uint16 HScroll;

/* How far the decoder looks for a block header. The console finds one across 2824 bytes of zero padding
   (page 9 "gone": strip 0 of the next stream shows in the last slot); its real reach is not known. */
#define RAINBOW_HEADER_SCAN 0x4000

static uint32 bits_buffer;
static uint32 bits_buffered_bits;
// GetBits keeps its historical zero-fill on underflow. Only real entropy bits
// may complete a trailing control; a short 11111 prefix plus fake zeros must
// not turn into the nine-bit scale-0 opcode.
static uint32 bits_real_buffered_bits;
static int32 bits_bytes_left;
static int32 rb_starve_bytes;
/* MPCONV's declared data length ends with a two-byte inner dummy (block_size -= 2 below). The chip
 * decodes every byte the size field declares, though, and Return to Zork's opening FMV stores real
 * entropy there: many of its strips end their last Huffman code inside those two bytes (one decodes
 * column 15 with 659 bits where only 657 come before them). Mednafen decodes those strips; counting the
 * dummy out made each one INVALID, a black bar for one video frame. So the column decoder reads them
 * like the rest of the entropy. Only the trailing-rescale drain stays
 * out of them: a short 11111 tail plus the dummy's zeros must not become the scale-0 opcode. */
#define RAINBOW_INNER_DUMMY_BYTES 2
static bool bits_fetch_dummy;        // the last FetchWidgywabbit() byte was one of the inner dummy's
static uint32 bits_dummy_buffered;   // how many of bits_real_buffered_bits (the newest) are the dummy's
/* Console behaviour (FE_game hardware test disc page 9, RAINBOW_retest 2026-12-01; docs/rainbow-page9.md):
 * bits_overrun: the block consumed more entropy bits than its declared size holds, i.e. its 16 columns
 *               were not all decoded from real data. The chip shows the block as transparent (INVALID).
 * bits_marker:  an FF not followed by 00 inside the entropy is a block header, not stuffing. The chip
 *               abandons the block and decodes the block that header starts, for the same 16 lines. */
static bool bits_overrun, bits_marker;
static bool block_marker;

static void InitBits(int32 bcount)
{
 bits_bytes_left = bcount + RAINBOW_INNER_DUMMY_BYTES;
 bits_fetch_dummy = false;
 bits_dummy_buffered = 0;
 bits_buffer = 0;
 bits_buffered_bits = 0;
 bits_real_buffered_bits = 0;
 rb_starve_bytes = 0;
 bits_overrun = false;
 bits_marker = false;
}

static inline uint8 FetchWidgywabbit(void)
{
 if(bits_bytes_left <= 0)
 {
  if(rb_starve_bytes < 0x7FFFFFFF)
   rb_starve_bytes++;
  bits_fetch_dummy = false;
  return(0);
 }

 bits_fetch_dummy = bits_bytes_left <= RAINBOW_INNER_DUMMY_BYTES;
 uint8 ret = KING_RB_Fetch();
 bits_bytes_left--;

 // An FF followed by anything but 00 is the next block's header: stop here, leave it unread.
 if(ret == 0xFF && bits_bytes_left > 0 && KING_RB_Peek() > 0)
 {
  bits_marker = true;
  bits_bytes_left = 0;
  bits_fetch_dummy = false;
  if(rb_starve_bytes < 0x7FFFFFFF)
   rb_starve_bytes++;
  return(0);
 }

 // The declared block size counts stored bytes, including FF stuffing.
 // A terminal FF must not consume a byte outside the entropy budget.
 if(ret == 0xFF && bits_bytes_left > 0)
 {
  KING_RB_Fetch();
  bits_bytes_left--;
 }

 return(ret);
}

/* For the trailing-rescale drain: buffer bits without reading into the inner dummy, and report
 * whether count bits of real entropy (not the dummy's) are buffered. */
static inline bool EnsureBitsWithinBlock(const unsigned int count)
{
 while(bits_buffered_bits < count && bits_bytes_left > RAINBOW_INNER_DUMMY_BYTES)
 {
  bits_buffer <<= 8;
  bits_buffer |= FetchWidgywabbit();
  bits_buffered_bits += 8;
  bits_real_buffered_bits += 8;
 }
 return bits_real_buffered_bits - bits_dummy_buffered >= count;
}

static inline void DropBits(const unsigned int count)
{
 bits_buffered_bits -= count;
 bits_real_buffered_bits = bits_real_buffered_bits > count
                        ? bits_real_buffered_bits - count : 0;
 if(bits_dummy_buffered > bits_real_buffered_bits)
  bits_dummy_buffered = bits_real_buffered_bits;
}

enum
{
 MDFNBITS_PEEK = 1,
 MDFNBITS_FUNNYSIGN = 2,
};

static inline uint32 GetBits(const unsigned int count, const unsigned int how)
{
 uint32 ret;

 while(bits_buffered_bits < count)
 {
  if(bits_bytes_left > 0)
   bits_real_buffered_bits += 8;
  bits_buffer <<= 8;
  bits_buffer |= FetchWidgywabbit();
  bits_buffered_bits += 8;
  if(bits_fetch_dummy)
   bits_dummy_buffered += 8;
 }

 ret = (bits_buffer >> (bits_buffered_bits - count)) & ((1 << count) - 1);

 if(!(how & MDFNBITS_PEEK))
 {
  if(bits_real_buffered_bits < count)
   bits_overrun = true;
  DropBits(count);
 }

 if((how & MDFNBITS_FUNNYSIGN) && count)
 {
  if(ret < (1U << (count - 1)))
   ret += 1 - (1 << count);
 }

 return(ret);
}

// Note: SkipBits is intended to be called right after GetBits() with "how" MDFNBITS_PEEK,
// and the count pass to SkipBits must be less than or equal to the count passed to GetBits().
static inline void SkipBits(const unsigned int count)
{
 if(bits_real_buffered_bits < count)
  bits_overrun = true;
 DropBits(count);
}


// The same scale state applies within a strip and across FF F8 strips.
static void RescaleQuantTables(uint32 scale)
{
 for(int i = 0; i < 64; i++)
 {
  uint32 y = (QuantTablesBase[0][i] * scale) >> 2;
  uint32 uv = i ? (QuantTablesBase[1][i] * scale) >> 2
                : QuantTablesBase[1][i] >> 2;

  QuantTables[0][i] = y < 1 ? 1 : (y > 0xFE ? 0xFE : y);
  QuantTables[1][i] = uv < 1 ? 1 : (uv > 0xFE ? 0xFE : uv);
 }
}

static void DrainTrailingRescales(void)
{
 // A complete rescale can already be buffered when bits_bytes_left is zero.
 // Do not synthesize padding or use the inner dummy / external guard words.
 while(EnsureBitsWithinBlock(9))
 {
  uint32 rawbits = (bits_buffer >> (bits_buffered_bits - 9)) & 0x1FF;
  uint32 code = dc_y_qlut[rawbits].val;

  if(code < 0x10 || code > 0x1F)
   break;

  SkipBits(dc_y_qlut[rawbits].bitc);
  RescaleQuantTables(code - 0x10);
 }
}

static uint32 HappyColor; // Cached, calculated from null run yuv registers;
static void CalcHappyColor(void)
{
 uint8 y_c = (int16)NullRunY + 0x80;
 uint8 u_c = (int16)NullRunU + 0x80;
 uint8 v_c = (int16)NullRunV + 0x80;

 HappyColor = (y_c << 16) | (u_c << 8) | (v_c << 0);
}


static uint32 get_ac_coeff(const HuffmanQuickLUTPair *table, int32 *zeroes)
{
 unsigned int numbits;
 uint32 rawbits;
 uint32 code;

 rawbits = GetBits(12, MDFNBITS_PEEK);
 code = table[rawbits].val;
 SkipBits(table[rawbits].bitc);

 numbits = code & 0xF;
 *zeroes = code >> 4;

 return(GetBits(numbits, MDFNBITS_FUNNYSIGN));
}

static uint32 get_dc_coeff(const HuffmanQuickLUTPair *table, int32 *zeroes, int maxbits)
{
 uint32 code;

 for(;;)
 {
  uint32 rawbits;

  rawbits = GetBits(maxbits, MDFNBITS_PEEK);
  code = table[rawbits].val;
  SkipBits(table[rawbits].bitc);

  if(code < 0xF)
  {
   *zeroes = 0;
   return(GetBits(code, MDFNBITS_FUNNYSIGN));
  }
  else if(code == 0xF)
  {
   get_ac_coeff(ac_y_qlut, zeroes);
   (*zeroes)++;
   return(0);
  }
  else if(code >= 0x10)
  {
   RescaleQuantTables(code - 0x10);

  }
 }

}

static inline uint32 get_dc_y_coeff(int32 *zeroes)
{
 return(get_dc_coeff(dc_y_qlut, zeroes, 9));
}

static uint32 get_dc_uv_coeff(void)
{
 const HuffmanQuickLUTPair *table = dc_uv_qlut;
 uint32 code;
 uint32 rawbits = GetBits(8, MDFNBITS_PEEK);

 code = table[rawbits].val;
 SkipBits(table[rawbits].bitc);

 return(GetBits(code, MDFNBITS_FUNNYSIGN));
}


static void decode(int32 *dct, const uint32 *QuantTable, const int32 dc, const HuffmanQuickLUTPair *table)
{
 int32 coeff;
 int zeroes;
 int count;
 int index;

 dct[0] = (int16)(QuantTable[0] * dc);
 count = 0;

 do
 {
  coeff = get_ac_coeff(table, &zeroes);
  if(!coeff)
  {
   if(!zeroes)
   {
    while(count < 63)
    {
     dct[zigzag[count++]] = 0;
    }
    break;
   }
   else if(zeroes == 1)
    zeroes = 0xF;
  }
  
  while(zeroes-- && count < 63)
  {
   dct[zigzag[count++]] = 0;
  }
  zeroes = 0;
  if(count < 63)
  {
   index = zigzag[count++];
   dct[index] = (int16)(QuantTable[index] * coeff);
  }
 } while(count < 63);

}

#ifdef WANT_DEBUGGER
uint32 RAINBOW_GetRegister(const unsigned int id, char* special, const uint32 special_len)
{
 uint32 value = 0xDEADBEEF;

 if(id == RAINBOW_GSREG_RSCRLL)
  value = HScroll;
 else if(id == RAINBOW_GSREG_RCTRL)
  value = Control;
 else if(id == RAINBOW_GSREG_RNRY)
  value = NullRunY;
 else if(id == RAINBOW_GSREG_RNRU)
  value = NullRunU;
 else if(id == RAINBOW_GSREG_RNRV)
  value = NullRunV;
 else if(id == RAINBOW_GSREG_RHSYNC)
  value = HSync;

 return(value);
}

void RAINBOW_SetRegister(const unsigned int id, uint32 value)
{
 if(id == RAINBOW_GSREG_RSCRLL)
  HScroll = value & 0x1FF;
 else if(id == RAINBOW_GSREG_RCTRL)
  Control = value;
 else if(id == RAINBOW_GSREG_RNRY)
  NullRunY = value;
 else if(id == RAINBOW_GSREG_RNRU)
  NullRunU = value;
 else if(id == RAINBOW_GSREG_RNRV)
  NullRunV = value;
}
#endif

static uint32 LastLine[256];
static bool FirstDecode;
static bool GarbageData;

static void Cleanup(void)
{
 for(int i = 0; i < 2; i++)
 {
  if(DecodeBuffer[i])
  {
   free(DecodeBuffer[i]);
   DecodeBuffer[i] = NULL;
  }
 }
}

bool RAINBOW_Accurate_Init(bool arg_ChromaIP)
{
 ChromaIP = arg_ChromaIP;

 for(int i = 0; i < 2; i++)
 {
  DecodeBuffer[i] = (uint8*)malloc(0x2000 * 4);
  if(!DecodeBuffer[i])
  {
   Cleanup();
   return false;
  }
  memset(DecodeBuffer[i], 0, 0x2000 * 4);
 }

 DecodeFormat[0] = DecodeFormat[1] = -1;
 DecodeBufferWhichRead = 0;
 GarbageData = false;
 FirstDecode = true;
 RasterReadPos = 0;

 return true;
}

void RAINBOW_Accurate_Close(void)
{
 Cleanup();
}

// RAINBOW base I/O port address: 0x200

#define REGSETBOFW(_reg, _data, _wb) { (_reg) &= ~(0xFF << ((_wb) * 8)); (_reg) |= (_data) << ((_wb) * 8); }
#define REGSETBOFH REGSETBOFW

// The horizontal scroll register is set up kind of weird...D0-D7 of writes to $200 set the lower byte, D0-D7 of writes to $202 set the upper byte

void RAINBOW_Accurate_Write8(uint32 A, uint8 V)
{
 //printf("RAINBOW Wr8: %08x %02x\n", A, V);
 switch(A & 0x1C)
 {
  case 0x00: REGSETBOFH(HScroll, V, (A & 0x2) >> 1); HScroll &= 0x1FF; break;
  case 0x04: REGSETBOFH(Control, V, A & 0x3); break;
  case 0x08: REGSETBOFH(NullRunY, V, A & 0x3); CalcHappyColor(); break;
  case 0x0C: REGSETBOFH(NullRunU, V, A & 0x3); CalcHappyColor(); break;
  case 0x10: REGSETBOFH(NullRunV, V, A & 0x3); CalcHappyColor(); break;
  case 0x14: REGSETBOFH(HSync, V, A & 0x3); break;
 }
}

void RAINBOW_Accurate_Write16(uint32 A, uint16 V)
{
 int msh = A & 0x2;

 //printf("RAINBOW Wr16: %08x %04x\n", A, V);
 switch(A & 0x1C)
 {
  case 0x00: REGSETBOFH(HScroll, V & 0xFF, (A & 0x2) >> 1); HScroll &= 0x1FF; break;
  case 0x04: REGSETHW(Control, V, msh); break;
  case 0x08: REGSETHW(NullRunY, V, msh); CalcHappyColor(); break;
  case 0x0C: REGSETHW(NullRunU, V, msh); CalcHappyColor(); break;
  case 0x10: REGSETHW(NullRunV, V, msh); CalcHappyColor(); break;
  case 0x14: REGSETHW(HSync, V, msh); break;
 }
}

void RAINBOW_Accurate_ForceTransferReset(void)
{
 RasterReadPos = 0;
 DecodeFormat[0] = DecodeFormat[1] = -1;
}

void RAINBOW_Accurate_SwapBuffers(void)
{
 DecodeBufferWhichRead ^= 1;
 RasterReadPos = 0;
}

bool RAINBOW_Accurate_IsEnabled(void)
{
 return (Control & 0x01) != 0;
}

/* RLE tokens are committed as soon as their complete compressed bytes have
 * arrived through K-BUS.  This uses the same output format and buffer as the
 * original block-atomic RLE decoder; no KRAM reads occur in this backend. */
void RAINBOW_Accurate_RLEBegin(bool first)
{
 if(!(Control & 0x01))
  return;
 if(first)
 {
  FirstDecode = true;
  GarbageData = false;
 }
}
void RAINBOW_Accurate_RLEEmit(unsigned x, unsigned count, uint8 color)
{
 if(!(Control & 0x01))
  return;
 if(x>=0x2000u) return;
 if(count>0x2000u-x) count=0x2000u-x;
 memset(DecodeBuffer[DecodeBufferWhichRead ^ 1]+x,color,count);
}
void RAINBOW_Accurate_RLEEnd(void)
{
 if(!(Control & 0x01))
  return;
 DecodeFormat[DecodeBufferWhichRead ^ 1] = 0;
}

void RAINBOW_Accurate_DecodeBlock(bool arg_FirstDecode, bool Skip)
{
   uint8 block_type;
   int32 block_size;
   int icount;
   int which_buffer = DecodeBufferWhichRead ^ 1;

   if(!(Control & 0x01))
   {
    puts("Rainbow decode when disabled!!");
    return;
   }

   if(arg_FirstDecode)
   {
    FirstDecode = true;
    GarbageData = false;
   }

   block_marker = false;
   if(GarbageData)
    icount = 0;
   else
    icount = RAINBOW_HEADER_SCAN;

   do
   {
    do
    {
     while(KING_RB_Fetch() != 0xFF && icount > 0)
      icount--;

     block_type = KING_RB_Fetch();
     //if(icount > 0 && block_type != 0xF0 && block_type != 0xF1 && block_type != 0xF2 && block_type != 0xF3 && block_type != 0xF8 && block_type != 0xFF)
     //if(icount > 0 && block_type == 0x11)
     // printf("%02x\n", block_type);
     icount--;
    } while(block_type != 0xF0 && block_type != 0xF1 && block_type != 0xF2 && block_type != 0xF3 && block_type != 0xF8 && block_type != 0xFF && icount > 0);

    {
     uint16 tmp;
     
     tmp = KING_RB_Fetch() << 8;
     tmp |= KING_RB_Fetch() << 0;

     block_size = (int16)tmp;
    }

    // MPCONV stores a two-byte inner dummy in the declared data length.
    // Keep it out of the entropy budget (the header itself is not counted).
    block_size -= 2;
    if(block_type == 0xFF && block_size <= 0)
     for(int i = 0; i < 128; i++,icount--) KING_RB_Fetch();

    //fprintf(stderr, "Block: %d\n", block_size);
   } while(block_size <= 0 && icount > 0);

   //if(!GarbageData && icount < 500)
   //{
   // FXDBG("Partial garbage data. %d", icount);
   //}

   //printf("%d\n", icount);
   if(icount <= 0)
   {
    FXDBG("Garbage data.");
    GarbageData = true;
    //printf("Dooom: %d\n");
    DecodeFormat[which_buffer] = 0;
    memset(DecodeBuffer[which_buffer], 0, 0x2000);
    goto BufferNoDecode;
   }

   if(block_type == 0xf8 || block_type == 0xff)
    DecodeFormat[which_buffer] = 1;
   else
    DecodeFormat[which_buffer] = 0;

   if(block_type == 0xF8 || block_type == 0xFF)
   {
    if(block_type == 0xFF)
    {
     for(int q = 0; q < 2; q++)
      for(int i = 0; i < 64; i++)
      {
       uint8 meow = KING_RB_Fetch();

       QuantTables[q][i] = meow; 
       QuantTablesBase[q][i] = meow;
      }
     block_size -= 128;
    }

    InitBits(block_size);

    int32 dc_y = 0, dc_u = 0, dc_v = 0;
    uint32 *dest_base = (uint32 *)DecodeBuffer[which_buffer];
    for(int column = 0; column < 16; column++)
    {
     uint32 *dest_base_column = &dest_base[column * 16];
     int zeroes = 0;

     dc_y += get_dc_y_coeff(&zeroes);

     if(zeroes) // If set, clear the number of columns
     {
      do
      {
       if(column < 16)
       {
	dest_base_column = &dest_base[column * 16];

        for(int y = 0; y < 16; y++)
         for(int x = 0; x < 16; x++)
          dest_base_column[y * 256 + x] = HappyColor;
       }
       column++;
       zeroes--;
      } while(zeroes);
      column--; // Fix for the column autoincrement in the while(zeroes) loop
      dc_y = dc_u = dc_v = 0;
     }
     else
     {
      int32 dct_y[256];
      int32 dct_u[64];
      int32 dct_v[64];

      // Y/Luma, 16x16 components
      // ---------
      // | A | C |
      // |-------|
      // | B | D |
      // ---------
      // A (0, 0)
      decode(&dct_y[0x00], QuantTables[0], dc_y, ac_y_qlut);

      // B (0, 1)
      dc_y += get_dc_y_coeff(&zeroes);
      decode(&dct_y[0x40], QuantTables[0], dc_y, ac_y_qlut);

      // C (1, 0)
      dc_y += get_dc_y_coeff(&zeroes);
      decode(&dct_y[0x80], QuantTables[0], dc_y, ac_y_qlut);

      // D (1, 1)
      dc_y += get_dc_y_coeff(&zeroes);
      decode(&dct_y[0xC0], QuantTables[0], dc_y, ac_y_qlut);

      // U, 8x8 components
      dc_u += get_dc_uv_coeff();
      decode(&dct_u[0x00], QuantTables[1], dc_u, ac_uv_qlut);

      // V, 8x8 components
      dc_v += get_dc_uv_coeff();
      decode(&dct_v[0x00], QuantTables[1], dc_v, ac_uv_qlut);

      if(Skip)
       continue;

      IDCT(&dct_y[0x00]);
      IDCT(&dct_y[0x40]);
      IDCT(&dct_y[0x80]);
      IDCT(&dct_y[0xC0]);
      IDCT(&dct_u[0x00]);
      IDCT(&dct_v[0x00]);
      for(int y = 0; y < 16; y++)
       for(int x = 0; x < 16; x++)
        dest_base_column[y * 256 + x] = clamp_to_u8(dct_y[y * 8 + (x & 0x7) + ((x & 0x8) << 4)] + 0x80) << 16;

      if(!ChromaIP)
      {
       for(int y = 0; y < 8; y++)
       {
        for(int x = 0; x < 8; x++)
        {
         uint32 component_uv = (clamp_to_u8(dct_u[y * 8 + x] + 0x80) << 8) | clamp_to_u8(dct_v[y * 8 + x] + 0x80);
         dest_base_column[y * 512 + (256 * 0) + x * 2 + 0] |= component_uv;
         dest_base_column[y * 512 + (256 * 0) + x * 2 + 1] |= component_uv;
         dest_base_column[y * 512 + (256 * 1) + x * 2 + 0] |= component_uv;
         dest_base_column[y * 512 + (256 * 1) + x * 2 + 1] |= component_uv;
        }
       }
      }
      else
      {
       for(int y = 0; y < 8; y++)
       {
        for(int x = 0; x < 8; x++)
        {
         uint32 component_uv = (clamp_to_u8(dct_u[y * 8 + x] + 0x80) << 8) | clamp_to_u8(dct_v[y * 8 + x] + 0x80);
 	 dest_base_column[y * 512 + (256 * 1) + x * 2 + 0] |= component_uv;
        }
       }
      }
     }
    }

    // Retail streams can set up the next strip's quantizer after column 15.
    DrainTrailingRescales();

    if(bits_marker)
    {
     // King.c restarts the decode at the header (the FF that was fetched is handed back).
     block_marker = true;
     DecodeFormat[which_buffer] = -1;
     goto BufferNoDecode;
    }
    if(bits_overrun)
     DecodeFormat[which_buffer] = -1;	// INVALID: transparent for these 16 lines
    // The rest of the declared block is not entropy the decoder needs: step over it.
    while(bits_bytes_left > 0)
    {
     KING_RB_Fetch();
     bits_bytes_left--;
    }

    // Do bilinear interpolation on the chroma channels:
    if(!Skip && ChromaIP)
    {
     for(int y = 0; y < 16; y+= 2)
     {
      uint32 *linebase = &dest_base[y * 256];
      uint32 *linebase1 = &dest_base[(y + 1) * 256];

      for(int x = 0; x < 254; x += 2)
      {
       unsigned int u, v;

       u = (((linebase1[x] >> 8) & 0xFF) + ((linebase1[x + 2] >> 8) & 0xFF)) >> 1;
       v = (((linebase1[x] >> 0) & 0xFF) + ((linebase1[x + 2] >> 0) & 0xFF)) >> 1;

       linebase1[x + 1] = (linebase1[x + 1] & ~ 0xFFFF) | (u << 8) | v;
      }

      linebase1[0xFF] = (linebase1[0xFF] & ~ 0xFFFF) | (linebase1[0xFE] & 0xFFFF);

      if(FirstDecode)
      {
       for(int x = 0; x < 256; x++) linebase[x] = (linebase[x] & ~ 0xFFFF) | (linebase1[x] & 0xFFFF);
       FirstDecode = 0;
      }
      else
       for(int x = 0; x < 256; x++)
       {
        unsigned int u, v;
 
        u = (((LastLine[x] >> 8) & 0xFF) + ((linebase1[x] >> 8) & 0xFF)) >> 1;
        v = (((LastLine[x] >> 0) & 0xFF) + ((linebase1[x] >> 0) & 0xFF)) >> 1;

        linebase[x] = (linebase[x] & ~ 0xFFFF) | (u << 8) | v;
       }

      memcpy(LastLine, linebase1, 256 * 4);
     }
    } // End chroma interpolation

   } // end jpeg-like decoding
   else 
   {
    // Earlier code confines the set to F0,F1,F2, and F3.
    // F0 = (4, 0xF), F1 = (3, 0x7), F2 = (0x2, 0x3), F3 = 0x1, 0x1)
    const unsigned int plt_shift = 4 - (block_type & 0x3);
    const unsigned int crl_mask = (1 << plt_shift) - 1;
    int x = 0;
    
    while(block_size > 0)
    {
     uint8 boot;
     unsigned int rle_count;

     boot = KING_RB_Fetch();
     block_size--;

     if(boot == 0xFF)
     {
      KING_RB_Fetch();
      block_size--;
     }

     if(!(boot & crl_mask)) // Expand mode?
     {
      rle_count = KING_RB_Fetch();
      block_size--;
      if(rle_count == 0xFF) 
      {
       KING_RB_Fetch();
       block_size--;
      }
      rle_count++;
     }
     else
      rle_count = boot & crl_mask;

     for(unsigned int i = 0; i < rle_count; i++)
     {
      if(x >= 0x2000) 
      {
       //puts("Oops");
       break; // Don't overflow our decode buffer!
      }
      DecodeBuffer[which_buffer][x] = (boot >> plt_shift);
      x++;
     }
    }
   } // end RLE decoding

   //for(int i = 0; i < 8 + block_size; i++)
   // KING_RB_Fetch();

  BufferNoDecode: ;
}

bool RAINBOW_Accurate_TookMarker(void)
{
 return block_marker;
}

void KING_Moo(void);

// NOTE:  layer_or and palette_ptr are optimizations, the real RAINBOW chip knows not of such things.
int RAINBOW_Accurate_FetchRaster(uint32 *linebuffer, uint32 layer_or, uint32 *palette_ptr)
{
 int ret;

 ret = DecodeFormat[DecodeBufferWhichRead];

 if(linebuffer)
 {
  linebuffer = linebuffer;
  //
  if(DecodeFormat[DecodeBufferWhichRead] == -1) // None
  {
   MDFN_FastU32MemsetM8(linebuffer, 0, 256);
  }
  else if(DecodeFormat[DecodeBufferWhichRead] == 1)	// YUV
  {
   uint32 *in_ptr = (uint32*)&DecodeBuffer[DecodeBufferWhichRead][RasterReadPos * 256 * 4];

   if(Control & 0x2)	// Endless scroll mode:
   {
    uint8 tmpss = HScroll;

    for(int x = 0; x < 256; x++)
    {
     linebuffer[x] = in_ptr[tmpss] | layer_or;
     tmpss++;
    }
   }
   else // Non-endless
   {
    uint16 tmpss = HScroll & 0x1FF;

    for(int x = 0; x < 256; x++)
    {
     linebuffer[x] = (tmpss < 256) ? (in_ptr[tmpss] | layer_or) : 0;
     tmpss = (tmpss + 1) & 0x1FF;
    }
   }
   MDFN_FastU32MemsetM8(in_ptr, 0, 256);
  }
  else if(DecodeFormat[DecodeBufferWhichRead] == 0)	// Palette
  {
   uint8 *in_ptr = &DecodeBuffer[DecodeBufferWhichRead][RasterReadPos * 256];

   if(Control & 0x2)    // Endless scroll mode:
   {
    uint8 tmpss = HScroll;

    for(int x = 0; x < 256; x++)
    {
     linebuffer[x] = in_ptr[tmpss] ? (palette_ptr[in_ptr[tmpss]] | layer_or) : 0;
     tmpss++;
    }
   }
   else // Non-endless
   {
    uint16 tmpss = HScroll & 0x1FF;

    for(int x = 0; x < 256; x++)
    {
     linebuffer[x] = (tmpss < 256 && in_ptr[tmpss]) ? (palette_ptr[in_ptr[tmpss]] | layer_or) : 0;
     tmpss = (tmpss + 1) & 0x1FF;
    }
   }
   //MDFN_FastU32MemsetM8((uint32 *)in_ptr, 0, 256 / 4);
  }
 }

 RasterReadPos = (RasterReadPos + 1) & 0xF;

 if(!RasterReadPos)
  DecodeFormat[DecodeBufferWhichRead] = -1;     // Invalidate this buffer.

 //printf("Fetch: %d, buffer: %d\n", RasterReadPos, DecodeBufferWhichRead);
 return(ret);
}

void RAINBOW_Accurate_Reset(void)
{
 Control = 0;
 NullRunY = NullRunU = NullRunV = 0;
 HScroll = 0;
 RasterReadPos = 0;
 DecodeBufferWhichRead = 0;

 memset(QuantTables, 0, sizeof(QuantTables));
 memset(QuantTablesBase, 0, sizeof(QuantTablesBase));
 DecodeFormat[0] = DecodeFormat[1] = -1;

 CalcHappyColor();
}


int RAINBOW_Accurate_StateAction(StateMem *sm, int load, int data_only)
{
 SFORMAT StateRegs[] =
 {
   SFVAR(HScroll),
   SFVAR(Control),
   SFVAR(RasterReadPos),
   SFVAR(DecodeBufferWhichRead),
   SFVAR(NullRunY),
   SFVAR(NullRunU),
   SFVAR(NullRunV),
   SFVAR(HSync),
   SFARRAY32(DecodeFormat, 2),
   SFARRAY(DecodeBuffer[0], 0x2000 * 4),
   SFARRAY(DecodeBuffer[1], 0x2000 * 4),
   SFEND
 };

 int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, "RBOW", false);

 if(load)
 {
  RasterReadPos &= 0xF;
  DecodeBufferWhichRead &= 0x1;

  CalcHappyColor();
 }

 return ret;
}

/* v23: compare complete, K-BUS-fed MCU luma against the existing pixel
 * renderer without allowing the diagnostic path to affect the picture. */
void RAINBOW_Accurate_CompareLuma(const uint8 *luma, const uint8 *valid, uint32 *count, uint32 *diff)
{
 const uint32 *actual=(const uint32*)DecodeBuffer[DecodeBufferWhichRead^1];
 for(unsigned col=0;col<16;col++)
 {
  if(!valid[col]) continue;
  for(unsigned y=0;y<16;y++)
   for(unsigned x=0;x<16;x++)
   {
    unsigned index=y*256+col*16+x;
    ++*count;
    if(((actual[index]>>16)&255)!=luma[index]) ++*diff;
   }
 }
}
