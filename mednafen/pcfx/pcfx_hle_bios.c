/*
 * Native High-Level Emulation (HLE) PC-FX BIOS.
 *
 * Based on the reverse-engineered PC-FX BIOS v1.01 contract
 * (entry vectors, SYSWORK layout, BootInfo, interrupt vector wrapping,
 * ROM font tables, and the 27-call FAT12 backup-memory filesystem API).
 *
 * Contains NO copyrighted NEC/Hudson BIOS bytes, images, or font data.
 * All code runs natively in C via V810 TRAP stubs placed at the documented
 * ROM entry points (0xFFF00000..0xFFF0000C and 0xFFFFFFF0).
 */

#include "pcfx_hle_bios.h"
#include "pcfx_hle_font.h"
#include <zlib.h>
#include "../hw_cpu/v810/v810_cpu.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Fixed addresses from include/syswork.h, include/sysboard.h, asm/boot/romhead.s */
#define HLE_BIOS_BASE          0xFFF00000u
#define HLE_BIOS_SIZE          0x00100000u
#define HLE_RAM_SIZE_DEFAULT   0x00200000u

#define HLE_ENTRY_RESET        0xFFF00000u
#define HLE_ENTRY_SOFT_RESET   0xFFF00004u
#define HLE_ENTRY_SYSFUNC      0xFFF00008u
#define HLE_ENTRY_FONT_ADRS    0xFFF0000Cu
#define HLE_PROG_TBL           0xFFF00010u
#define HLE_WAIT_1US_CNT       0xFFF0001Cu
#define HLE_IPL_70PORT_TBL     0xFFF00020u
#define HLE_ROM_FONT_TBL       0xFFF00030u

/* Clean-room font tables placed inside the HLE BIOS ROM image. */
#define HLE_FONT_ANK8X16_OFF   0x00010200u /* 256 * 16 = 0x1000 */
#define HLE_FONT_ANK6X12_OFF   0x00011200u /* 256 * 12 = 0x0C00 */
#define HLE_FONT_ANK8X8_OFF    0x00011E00u /* 256 * 8  = 0x0800 */
#define HLE_FONT_ANK8X12_OFF   0x00012600u /* 256 * 12 = 0x0C00 */
#define HLE_FONT_KANJI16_OFF   0x00020000u /* ~215 KB: 0x20000..0x55D42 */
#define HLE_FONT_KANJI12_OFF   0x00060000u /* ~121 KB: 0x60000..0x7E510 */

/* Zero-page system work area (0x00007F00..0x00007FFF) */
#define HLE_IPL_70A_AR         0x00007F00u
#define HLE_IPL_70A_DR         0x00007F04u
#define HLE_IPL_70B_AR         0x00007F08u
#define HLE_IPL_70B_DR         0x00007F0Cu
#define HLE_ROM_FONTS          0x00007F20u /* 6 * uint32 */
#define HLE_BOOT_INFO          0x00007F40u
#define HLE_BOOT_INFO_SCSIID   0x00007F40u
#define HLE_BOOT_INFO_TRACK    0x00007F44u
#define HLE_BOOT_INFO_BLOCK    0x00007F48u
#define HLE_BOOT_INFO_EXEC     0x00007F4Cu
#define HLE_BOOT_INFO_ERRNO    0x00007F50u
#define HLE_BMP_BATT_LOW       0x00007F58u
#define HLE_MEMEND             0x00007F5Cu
#define HLE_IRQVEC_TOP         0x00007FC0u
#define HLE_IRQVEC_SOFT_RESET  0x00007FE4u /* slot 9 */

/* Hardware I/O port addresses */
#define HLE_IO_70A_AR          0x00000400u
#define HLE_IO_70A_DR          0x00000404u
#define HLE_IO_70B_AR          0x00000500u
#define HLE_IO_70B_DR          0x00000504u

/* V810 instruction encodings */
#define V810_OP_TRAP(imm5)     ((uint16_t)(0x6000u | ((imm5) & 0x1Fu)))
#define V810_OP_JMP_LP         ((uint16_t)0x181Fu)
#define V810_OP_RETI           ((uint16_t)0x6400u)
#define V810_OP_NOP            ((uint16_t)0x0000u)
#define V810_OP_JR_HI          ((uint16_t)0xA800u)

#define V810_PSW_ID            0x00001000u

/* Internal CD-ROM drive SCSI ID (src/boot/title.c:55) */
#define HLE_CD_SCSI_ID         2u

/* Filesystem constants from include/fsys.h and include/fsysint.h */
#define FS_CTRL_VEC_RD         0
#define FS_CTRL_VEC_WT         1
#define FS_CTRL_NAME_RD        2
#define FS_CTRL_NAME_WT        3
#define FS_CTRL_OPT_JOB        4
#define FS_CTRL_IPLREAD        5
#define FS_CTRL_IPLWRITE       6
#define FS_CTRL_BPBGET         7
#define FS_CTRL_BPBSET         8
#define FS_CTRL_GETSTAT        9

#define FS_O_READ              0x0001
#define FS_O_WRITE             0x0002
#define FS_O_APPEND            0x0008
#define FS_O_CREAT             0x0200
#define FS_O_TRUNC             0x0400
#define FS_O_EXCL              0x0800

#define FS_SEEK_SET            0
#define FS_SEEK_CUR            1
#define FS_SEEK_END            2

#define FS_ATR_ARC             0x20
#define FS_ATR_DIR             0x10
#define FS_ATR_VOL             0x08
#define FS_ATR_SYS             0x04
#define FS_ATR_HID             0x02
#define FS_ATR_RDO             0x01

#define FS_ERR_BAD_PARA        (-1)
#define FS_ERR_BAD_DRIVE       (-10)
#define FS_ERR_PATH_OVER       (-11)
#define FS_ERR_NAME_OVER       (-12)
#define FS_ERR_EXT_OVER        (-13)
#define FS_ERR_BAD_DEVICE      (-14)
#define FS_ERR_NO_FILES        (-15)
#define FS_ERR_BAD_PATH        (-16)
#define FS_ERR_BAD_NAME        (-17)
#define FS_ERR_MOUNTED         (-18)
#define FS_ERR_UMOUNTED        (-19)
#define FS_ERR_MOUNTBUSY       (-20)
#define FS_ERR_FCB_EMPTY       (-21)
#define FS_ERR_HND_EMPTY       (-22)
#define FS_ERR_BAD_HND         (-23)
#define FS_ERR_BAD_MODE        (-24)
#define FS_ERR_SEEK_OVER       (-25)
#define FS_ERR_FSYS_DIFF       (-26)
#define FS_ERR_CUR_DIR         (-27)
#define FS_ERR_BAD_CMD         (-28)
#define FS_ERR_NOT_FMT         (-29)
#define FS_ERR_NO_MEM          (-30)
#define FS_ERR_IO_BUSY         (-31)
#define FS_ERR_FILE_EXIST      (-32)
#define FS_ERR_BAD_FAT         (-33)
#define FS_ERR_DIR_FULL        (-34)
#define FS_ERR_DISK_FULL       (-35)
#define FS_ERR_WRITE_PRO       (-38)
#define FS_ERR_SEC_NFND        (-40)

#define FS_NFILES              8
#define FS_ST_WRITTEN          1
#define FS_ST_TIMESET          2
#define FS_DIR_DELETED         0xE5

#define FS_MB_HDR              16u
#define FS_MB_MIN              20u
#define FS_TAG_FREE            0x65657246u /* "Free" */
#define FS_TAG_USED            0x64657355u /* "Used" */

#define FS_START               0
#define FS_MOUNTS              1
#define FS_FILES               2

/* Minimal 32-bit guest-space FSYS struct base for fsys_getfsys / FILESBF.fsysp */
#define HLE_FAKE_FSYS_DOS      0xFFF14000u
#define HLE_FAKE_FSYS_SRAM     0xFFF14100u
#define HLE_FAKE_FSYS_CARD     0xFFF14200u

/* ============================================================================
 * Little-endian helpers
 * ============================================================================ */

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_jr(uint8_t *buf, uint32_t pc, uint32_t target)
{
    const uint32_t off = pc & (HLE_BIOS_SIZE - 1u);
    const int32_t disp = (int32_t)(target - pc);
    wr_le16(buf + off + 0, (uint16_t)(V810_OP_JR_HI | (((uint32_t)disp >> 16) & 0x03FFu)));
    wr_le16(buf + off + 2, (uint16_t)((uint32_t)disp & 0xFFFFu));
}

static void write_jr_ram(uint8_t *ram, uint32_t pc, uint32_t target)
{
    const int32_t disp = (int32_t)(target - pc);
    wr_le16(ram + pc + 0, (uint16_t)(V810_OP_JR_HI | (((uint32_t)disp >> 16) & 0x03FFu)));
    wr_le16(ram + pc + 2, (uint16_t)((uint32_t)disp & 0xFFFFu));
}

/* ============================================================================
 * Clean-room 8x8 ASCII bitmap font (0x20..0x7E)
 * ============================================================================ */

static const uint8_t hle_font8x8_ascii[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /*   */
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* ! */
    {0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00}, /* " */
    {0x6C,0xFE,0x6C,0x6C,0xFE,0x6C,0x00,0x00}, /* # */
    {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00}, /* $ */
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, /* % */
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, /* & */
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* ' */
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, /* ( */
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, /* ) */
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* * */
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, /* + */
    {0x00,0x00,0x00,0x00,0x18,0x18,0x30,0x00}, /* , */
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, /* - */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* . */
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, /* / */
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, /* 0 */
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, /* 1 */
    {0x7C,0xC6,0x06,0x1C,0x30,0x66,0xFE,0x00}, /* 2 */
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, /* 3 */
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00}, /* 4 */
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, /* 5 */
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, /* 6 */
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, /* 7 */
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, /* 8 */
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, /* 9 */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, /* : */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x30,0x00}, /* ; */
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, /* < */
    {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00}, /* = */
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, /* > */
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, /* ? */
    {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00}, /* @ */
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* A */
    {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00}, /* B */
    {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00}, /* C */
    {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00}, /* D */
    {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00}, /* E */
    {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00}, /* F */
    {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00}, /* G */
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* H */
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* I */
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, /* J */
    {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00}, /* K */
    {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00}, /* L */
    {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00}, /* M */
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, /* N */
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* O */
    {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, /* P */
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x06}, /* Q */
    {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00}, /* R */
    {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00}, /* S */
    {0x7E,0x5A,0x18,0x18,0x18,0x18,0x3C,0x00}, /* T */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* U */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* V */
    {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00}, /* W */
    {0xC6,0xC6,0x6C,0x38,0x6C,0xC6,0xC6,0x00}, /* X */
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00}, /* Y */
    {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00}, /* Z */
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, /* [ */
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, /* \ */
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, /* ] */
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, /* ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* _ */
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* ` */
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, /* a */
    {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00}, /* b */
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, /* c */
    {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00}, /* d */
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, /* e */
    {0x38,0x6C,0x60,0xF0,0x60,0x60,0xF0,0x00}, /* f */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0xF8}, /* g */
    {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00}, /* h */
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, /* i */
    {0x06,0x00,0x0E,0x06,0x06,0x66,0x66,0x3C}, /* j */
    {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00}, /* k */
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* l */
    {0x00,0x00,0xEC,0xFE,0xD6,0xD6,0xC6,0x00}, /* m */
    {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00}, /* n */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, /* o */
    {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0}, /* p */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E}, /* q */
    {0x00,0x00,0xDC,0x76,0x60,0x60,0xF0,0x00}, /* r */
    {0x00,0x00,0x7C,0xC0,0x7C,0x06,0xFC,0x00}, /* s */
    {0x30,0x30,0xFC,0x30,0x30,0x36,0x1C,0x00}, /* t */
    {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00}, /* u */
    {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* v */
    {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00}, /* w */
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, /* x */
    {0x00,0x00,0xC6,0xC6,0xCE,0x76,0x06,0x7C}, /* y */
    {0x00,0x00,0xFE,0x0C,0x38,0x60,0xFE,0x00}, /* z */
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, /* { */
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* | */
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, /* } */
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, /* ~ */
};

static const uint8_t hle_font_glyph_bytes[6] = { 32, 18, 16, 12, 8, 12 };

static const uint32_t hle_font_offsets[6] = {
    HLE_FONT_KANJI16_OFF,
    HLE_FONT_KANJI12_OFF,
    HLE_FONT_ANK8X16_OFF,
    HLE_FONT_ANK6X12_OFF,
    HLE_FONT_ANK8X8_OFF,
    HLE_FONT_ANK8X12_OFF
};

static void build_fonts(uint8_t *rom)
{
    /* Clean-room Shift-JIS Kanji/Kana tables generated from Noto Sans CJK JP (SIL OFL 1.1). */
    uLongf dst16_len = (uLongf)PCFX_HLE_KANJI16_RAW_SIZE;
    if (uncompress(rom + HLE_FONT_KANJI16_OFF, &dst16_len,
                   pcfx_hle_kanji16_z, (uLong)PCFX_HLE_KANJI16_Z_SIZE) != Z_OK)
    {
        rom[HLE_FONT_KANJI16_OFF + 0] = 16;
        rom[HLE_FONT_KANJI16_OFF + 1] = 0;
    }

    uLongf dst12_len = (uLongf)PCFX_HLE_KANJI12_RAW_SIZE;
    if (uncompress(rom + HLE_FONT_KANJI12_OFF, &dst12_len,
                   pcfx_hle_kanji12_z, (uLong)PCFX_HLE_KANJI12_Z_SIZE) != Z_OK)
    {
        rom[HLE_FONT_KANJI12_OFF + 0] = 12;
        rom[HLE_FONT_KANJI12_OFF + 1] = 0;
    }

    for (unsigned ch = 0x20; ch <= 0x7E; ch++)
    {
        const uint8_t *g = hle_font8x8_ascii[ch - 0x20];
        uint8_t *d8x8  = rom + HLE_FONT_ANK8X8_OFF  + ch * 8u;
        uint8_t *d8x12 = rom + HLE_FONT_ANK8X12_OFF + ch * 12u;
        uint8_t *d6x12 = rom + HLE_FONT_ANK6X12_OFF + ch * 12u;
        uint8_t *d8x16 = rom + HLE_FONT_ANK8X16_OFF + ch * 16u;

        for (unsigned r = 0; r < 8; r++)
        {
            d8x8[r] = g[r];
            d8x12[2 + r] = g[r];
            d6x12[2 + r] = g[r];
            d8x16[r * 2 + 0] = g[r];
            d8x16[r * 2 + 1] = g[r];
        }
    }

    /* Halfwidth Katakana (0xA1..0xDF) in ANK font tables. */
    memcpy(rom + HLE_FONT_ANK8X16_OFF + PCFX_HLE_HKANA_FIRST * 16u,
           pcfx_hle_hkana_8x16, sizeof(pcfx_hle_hkana_8x16));
    memcpy(rom + HLE_FONT_ANK8X12_OFF + PCFX_HLE_HKANA_FIRST * 12u,
           pcfx_hle_hkana_8x12, sizeof(pcfx_hle_hkana_8x12));
    memcpy(rom + HLE_FONT_ANK6X12_OFF + PCFX_HLE_HKANA_FIRST * 12u,
           pcfx_hle_hkana_6x12, sizeof(pcfx_hle_hkana_6x12));
    memcpy(rom + HLE_FONT_ANK8X8_OFF  + PCFX_HLE_HKANA_FIRST * 8u,
           pcfx_hle_hkana_8x8,  sizeof(pcfx_hle_hkana_8x8));
}

static void build_fake_fsys_structs(uint8_t *rom)
{
    /* Populate minimal FSYS structs in ROM so games reading fsys->name/path don't crash. */
    static const struct { uint32_t off; const char *name; const char *path; } devs[3] = {
        { HLE_FAKE_FSYS_DOS  - HLE_BIOS_BASE, "/DOS",      "DOS"  },
        { HLE_FAKE_FSYS_SRAM - HLE_BIOS_BASE, "/DOS/SRAM", "SRAM" },
        { HLE_FAKE_FSYS_CARD - HLE_BIOS_BASE, "/DOS/CARD", "CARD" },
    };
    for (int i = 0; i < 3; i++)
    {
        uint8_t *s = rom + devs[i].off;
        strncpy((char *)(s + 0x00), devs[i].name, 15);
        wr_le32(s + 0x24, (uint32_t)strlen(devs[i].path));
        strncpy((char *)(s + 0x28), devs[i].path, 127);
    }
}

void PCFX_HLEBIOS_BuildROM(uint8_t *bios_rom)
{
    if (!bios_rom)
        return;

    memset(bios_rom, 0x00, HLE_BIOS_SIZE);

    /* Entry table at 0xFFF00000 (asm/boot/romhead.s) */
    wr_le16(bios_rom + 0x00, V810_OP_TRAP(PCFX_HLE_TRAP_RESET));
    wr_le16(bios_rom + 0x02, V810_OP_JMP_LP);
    wr_le16(bios_rom + 0x04, V810_OP_TRAP(PCFX_HLE_TRAP_SOFT_RESET));
    wr_le16(bios_rom + 0x06, V810_OP_JMP_LP);
    wr_le16(bios_rom + 0x08, V810_OP_TRAP(PCFX_HLE_TRAP_SYSFUNC));
    wr_le16(bios_rom + 0x0A, V810_OP_JMP_LP);
    wr_le16(bios_rom + 0x0C, V810_OP_TRAP(PCFX_HLE_TRAP_FONT_ADRS));
    wr_le16(bios_rom + 0x0E, V810_OP_JMP_LP);

    /* wait_1us_cnt (0xFFF0001C): cache off=2, cache on=3 */
    wr_le16(bios_rom + (HLE_WAIT_1US_CNT - HLE_BIOS_BASE) + 0, 2);
    wr_le16(bios_rom + (HLE_WAIT_1US_CNT - HLE_BIOS_BASE) + 2, 3);

    /* ipl_70port_tbl (0xFFF00020) */
    wr_le32(bios_rom + (HLE_IPL_70PORT_TBL - HLE_BIOS_BASE) +  0, HLE_IO_70A_AR);
    wr_le32(bios_rom + (HLE_IPL_70PORT_TBL - HLE_BIOS_BASE) +  4, HLE_IO_70A_DR);
    wr_le32(bios_rom + (HLE_IPL_70PORT_TBL - HLE_BIOS_BASE) +  8, HLE_IO_70B_AR);
    wr_le32(bios_rom + (HLE_IPL_70PORT_TBL - HLE_BIOS_BASE) + 12, HLE_IO_70B_DR);

    /* rom_font_tbl (0xFFF00030) */
    for (int i = 0; i < 6; i++)
        wr_le32(bios_rom + (HLE_ROM_FONT_TBL - HLE_BIOS_BASE) + (uint32_t)i * 4u,
                HLE_BIOS_BASE + hle_font_offsets[i]);

    build_fonts(bios_rom);
    build_fake_fsys_structs(bios_rom);

    /* Interrupt vectors 0-7 (0xFFFFFE00..0xFFFFFE70): immediate RETI */
    for (uint32_t lvl = 0; lvl < 8; lvl++)
    {
        const uint32_t addr = 0xFFFFFE00u + lvl * 0x10u;
        wr_le16(bios_rom + (addr - HLE_BIOS_BASE), V810_OP_RETI);
    }

    /* Interrupt vectors 8-15 (0xFFFFFE80..0xFFFFFEF0): wrap into RAM slot 15 - lvl */
    for (uint32_t lvl = 8; lvl < 16; lvl++)
    {
        const uint32_t addr = 0xFFFFFE00u + lvl * 0x10u;
        const uint32_t slot = HLE_IRQVEC_TOP + (15u - lvl) * 4u;
        write_jr(bios_rom, addr, slot);
    }

    /* Exception vectors (asm/dbg/vector.s) */
    write_jr(bios_rom, 0xFFFFFF60u, HLE_IRQVEC_TOP + 12u * 4u); /* FPU -> slot 12 */
    write_jr(bios_rom, 0xFFFFFF80u, HLE_IRQVEC_TOP + 11u * 4u); /* Zero divide -> slot 11 */
    write_jr(bios_rom, 0xFFFFFF90u, HLE_IRQVEC_TOP + 15u * 4u); /* Illegal opcode -> slot 15 */
    write_jr(bios_rom, 0xFFFFFFA0u, HLE_IRQVEC_TOP +  8u * 4u); /* TRAP 00-0F -> slot 8 */
    write_jr(bios_rom, 0xFFFFFFB0u, HLE_IRQVEC_TOP + 14u * 4u); /* TRAP 10-1F -> slot 14 */
    write_jr(bios_rom, 0xFFFFFFC0u, HLE_IRQVEC_TOP + 15u * 4u); /* Address trap -> slot 15 */
    write_jr(bios_rom, 0xFFFFFFD0u, HLE_IRQVEC_TOP + 13u * 4u); /* NMI -> slot 13 */

    /* Reset vector (0xFFFFFFF0) */
    wr_le16(bios_rom + (0xFFFFFFF0u - HLE_BIOS_BASE) + 0, V810_OP_TRAP(PCFX_HLE_TRAP_RESET));
    wr_le16(bios_rom + (0xFFFFFFF0u - HLE_BIOS_BASE) + 2, V810_OP_NOP);

    memset(bios_rom + (0xFFFFFFFCu - HLE_BIOS_BASE), 0xFF, 4);
}

/* ============================================================================
 * Runtime state
 * ============================================================================ */

typedef struct
{
    uint8_t *buf;       /* BackupRAM or ExBackupRAM */
    uint32_t buf_size;  /* 0x8000 */
    const char *oem_id; /* "PCFXSram" or "PCFXCard" */
    const char *mount_path; /* "DOS/SRAM" or "DOS/CARD" */
    uint32_t fake_fsys_addr;
    bool mounted;
    bool is_card;
    bool dirty_bpb;

    /* Parsed BPB/DPB */
    uint16_t secsiz;
    uint8_t  clsiz;
    uint8_t  nfat;
    uint16_t nrsvsect;
    uint16_t dirents;
    uint16_t maxsect;
    uint8_t  mid;
    uint8_t  fatlen;
    uint32_t fattop;
    uint32_t dirtop;
    uint32_t dirlen;
    uint32_t datatop;
    uint32_t fat_max; /* highest cluster index + 1 (2..fat_max-1 usable) */
} HLEFatVol;

typedef struct
{
    bool used;
    HLEFatVol *vol;
    int mode;
    int stat;
    uint32_t fptr;
    uint32_t fsize;
    uint32_t ftime;
    uint16_t start_cluster;
    uint16_t cur_cluster;
    uint32_t cur_cluster_idx; /* cluster index matching cur_cluster */
    uint32_t dir_sector;
    uint32_t dir_offset;
    uint8_t  atr;
    char name[32];
} HLEFile;

typedef struct
{
    uint16_t secsiz;
    uint8_t  clsiz;
    uint8_t  nfat;
    uint16_t nrsvsect;
    uint16_t dirents;
    uint16_t maxsect;
    uint8_t  mid;
    uint8_t  fatlen;
    uint32_t bigsect;
    uint16_t nsect;
    uint16_t nheads;
    uint32_t nhs;
} HLEBPB;

static PCFX_HLEBIOSCallbacks g_cb;
static bool g_active = false;

static HLEFatVol g_sram;
static HLEFatVol g_card;
static HLEFile g_files[FS_NFILES];
static char g_cur_path[128];
static uint32_t g_datetime = 0;
static uint32_t g_heap_free = 0;
static uint32_t g_heap_used = 0;
static uint32_t g_heap_start = 0;
static uint32_t g_heap_end = 0;

/* ============================================================================
 * Guest memory helpers (RAM & BIOSROM)
 * ============================================================================ */

static uint8_t *guest_ptr(uint32_t addr, uint32_t len, bool write)
{
    if (len == 0)
        len = 1;
    if (g_cb.ram && addr < g_cb.ram_size && len <= g_cb.ram_size - addr)
        return g_cb.ram + addr;
    if (!write && g_cb.bios_rom && addr >= HLE_BIOS_BASE && (addr - HLE_BIOS_BASE) < HLE_BIOS_SIZE)
    {
        uint32_t off = addr - HLE_BIOS_BASE;
        if (len <= HLE_BIOS_SIZE - off)
            return g_cb.bios_rom + off;
    }
    return NULL;
}

static bool guest_read_str(uint32_t addr, char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return false;
    out[0] = '\0';
    for (size_t i = 0; i + 1 < out_size; i++)
    {
        const uint8_t *p = guest_ptr(addr + (uint32_t)i, 1, false);
        if (!p)
        {
            out[i] = '\0';
            return i > 0;
        }
        out[i] = (char)*p;
        if (*p == '\0')
            return true;
    }
    out[out_size - 1] = '\0';
    return true;
}

static void guest_write_str(uint32_t addr, const char *str)
{
    if (!str)
        str = "";
    size_t len = strlen(str) + 1;
    uint8_t *dst = guest_ptr(addr, (uint32_t)len, true);
    if (dst)
        memcpy(dst, str, len);
}

static bool guest_read_u32(uint32_t addr, uint32_t *out)
{
    const uint8_t *p = guest_ptr(addr, 4, false);
    if (!p)
        return false;
    *out = rd_le32(p);
    return true;
}

static bool guest_write_u32(uint32_t addr, uint32_t val)
{
    uint8_t *p = guest_ptr(addr, 4, true);
    if (!p)
        return false;
    wr_le32(p, val);
    return true;
}

static void guest_return(uint32_t val)
{
    V810_SetPR(10, val);
    V810_SetPC(V810_GetPR(31) & ~1u);
}

/* ============================================================================
 * Public lifecycle
 * ============================================================================ */

void PCFX_HLEBIOS_Init(const PCFX_HLEBIOSCallbacks *cb)
{
    if (!cb)
    {
        PCFX_HLEBIOS_Shutdown();
        return;
    }
    g_cb = *cb;
    g_active = true;
    PCFX_HLEBIOS_Reset();
}

void PCFX_HLEBIOS_Shutdown(void)
{
    memset(&g_cb, 0, sizeof(g_cb));
    g_active = false;
    memset(&g_sram, 0, sizeof(g_sram));
    memset(&g_card, 0, sizeof(g_card));
    memset(g_files, 0, sizeof(g_files));
    g_cur_path[0] = '\0';
}

bool PCFX_HLEBIOS_IsActive(void)
{
    return g_active;
}

void PCFX_HLEBIOS_Reset(void)
{
    memset(&g_sram, 0, sizeof(g_sram));
    memset(&g_card, 0, sizeof(g_card));
    memset(g_files, 0, sizeof(g_files));
    g_cur_path[0] = '\0';
    g_datetime = 0;
    g_heap_free = 0;
    g_heap_used = 0;
    g_heap_start = 0;
    g_heap_end = 0;

    g_sram.buf = g_cb.backup_ram;
    g_sram.buf_size = g_cb.backup_ram_size;
    g_sram.oem_id = "PCFXSram";
    g_sram.mount_path = "SRAM";
    g_sram.fake_fsys_addr = HLE_FAKE_FSYS_SRAM;
    g_sram.is_card = false;

    g_card.buf = g_cb.ex_backup_ram;
    g_card.buf_size = g_cb.ex_backup_ram_size;
    g_card.oem_id = "PCFXCard";
    g_card.mount_path = "CARD";
    g_card.fake_fsys_addr = HLE_FAKE_FSYS_CARD;
    g_card.is_card = true;
}

/* ============================================================================
 * FAT12 Backup Memory implementation (compatible with real PC-FX BIOS v1.01)
 * ============================================================================ */

static bool bkup_check_id(const HLEFatVol *v)
{
    if (!v || !v->buf || v->buf_size < 128)
        return false;
    return memcmp(v->buf + 3, v->oem_id, 8) == 0;
}

static bool vol_load_bpb(HLEFatVol *v)
{
    if (!v || !v->buf || v->buf_size < 128)
        return false;
    if (v->is_card && g_cb.fxbmp_plugged && !g_cb.fxbmp_plugged())
        return false;

    if (bkup_check_id(v))
    {
        v->secsiz   = rd_le16(v->buf + 11);
        v->clsiz    = v->buf[13];
        v->nrsvsect = rd_le16(v->buf + 14);
        v->nfat     = v->buf[16];
        v->dirents  = rd_le16(v->buf + 17);
        v->maxsect  = rd_le16(v->buf + 19);
        v->mid      = v->buf[21];
        v->fatlen   = (uint8_t)rd_le16(v->buf + 22);
    }
    else
    {
        /* Default 32 KiB backup RAM BPB (bkup_bpb_tbl[0]). */
        v->secsiz   = 128;
        v->clsiz    = 1;
        v->nfat     = 1;
        v->nrsvsect = 1;
        v->dirents  = 64;
        v->maxsect  = (uint16_t)(v->buf_size / 128u);
        v->mid      = 0xF9;
        v->fatlen   = 3;
    }

    if (v->secsiz == 0 || v->clsiz == 0 || v->nfat == 0)
        return false;
    if ((uint32_t)v->maxsect * v->secsiz > v->buf_size)
        v->maxsect = (uint16_t)(v->buf_size / v->secsiz);

    v->fattop  = v->nrsvsect;
    v->dirtop  = v->fattop + (uint32_t)v->nfat * v->fatlen;
    v->dirlen  = ((uint32_t)v->dirents * 32u + v->secsiz - 1u) / v->secsiz;
    v->datatop = v->dirtop + v->dirlen;
    if (v->maxsect <= v->datatop)
        return false;
    v->fat_max = ((uint32_t)(v->maxsect - v->datatop) / v->clsiz) + 2u;
    v->dirty_bpb = false;
    return true;
}

static uint8_t *vol_sector_ptr(HLEFatVol *v, uint32_t sector)
{
    uint32_t off = sector * v->secsiz;
    if (off + v->secsiz > v->buf_size)
        return NULL;
    return v->buf + off;
}

static uint32_t vol_cluster_sector(const HLEFatVol *v, uint16_t cluster)
{
    return v->datatop + (uint32_t)(cluster - 2u) * v->clsiz;
}

static uint16_t fat_get_entry(HLEFatVol *v, uint16_t cluster)
{
    if (cluster >= v->fat_max)
        return 0xFFFFu;
    uint8_t *fat = v->buf + v->fattop * v->secsiz;
    uint32_t fat_bytes = (uint32_t)v->fatlen * v->secsiz;
    if (v->fat_max > 0xFF6u)
    {
        uint32_t off = (uint32_t)cluster * 2u;
        if (off + 2u > fat_bytes)
            return 0xFFFFu;
        uint16_t val = rd_le16(fat + off);
        return (val >= 0xFFF8u) ? 0xFFFFu : val;
    }
    uint32_t off = ((uint32_t)cluster * 3u) / 2u;
    if (off + 2u > fat_bytes)
        return 0xFFFFu;
    uint16_t raw = (uint16_t)fat[off] | ((uint16_t)fat[off + 1] << 8);
    uint16_t val = (cluster & 1u) ? (raw >> 4) : (raw & 0x0FFFu);
    return (val >= 0x0FF8u) ? 0xFFFFu : val;
}

static void fat_set_entry(HLEFatVol *v, uint16_t cluster, uint16_t val)
{
    if (cluster >= v->fat_max)
        return;
    for (uint32_t f = 0; f < v->nfat; f++)
    {
        uint8_t *fat = v->buf + (v->fattop + f * v->fatlen) * v->secsiz;
        uint32_t fat_bytes = (uint32_t)v->fatlen * v->secsiz;
        if (v->fat_max > 0xFF6u)
        {
            uint32_t off = (uint32_t)cluster * 2u;
            if (off + 2u <= fat_bytes)
                wr_le16(fat + off, val);
        }
        else
        {
            uint32_t off = ((uint32_t)cluster * 3u) / 2u;
            if (off + 2u <= fat_bytes)
            {
                uint16_t v12 = val & 0x0FFFu;
                if (cluster & 1u)
                {
                    fat[off]     = (uint8_t)((fat[off] & 0x0Fu) | ((v12 << 4) & 0xF0u));
                    fat[off + 1] = (uint8_t)((v12 >> 4) & 0xFFu);
                }
                else
                {
                    fat[off]     = (uint8_t)(v12 & 0xFFu);
                    fat[off + 1] = (uint8_t)((fat[off + 1] & 0xF0u) | ((v12 >> 8) & 0x0Fu));
                }
            }
        }
    }
}

static int fat_alloc_cluster(HLEFatVol *v)
{
    for (uint16_t c = 2; c < v->fat_max; c++)
    {
        if (fat_get_entry(v, c) == 0)
        {
            fat_set_entry(v, c, 0xFFFFu);
            return (int)c;
        }
    }
    return FS_ERR_DISK_FULL;
}

static void fat_free_chain(HLEFatVol *v, uint16_t start)
{
    uint16_t c = start;
    unsigned guard = 0;
    while (c >= 2 && c < v->fat_max && guard++ < v->fat_max)
    {
        uint16_t next = fat_get_entry(v, c);
        fat_set_entry(v, c, 0);
        if (next == 0xFFFFu || next == 0)
            break;
        c = next;
    }
}

static uint32_t fat_free_bytes(HLEFatVol *v)
{
    uint32_t free_cnt = 0;
    for (uint16_t c = 2; c < v->fat_max; c++)
    {
        if (fat_get_entry(v, c) == 0)
            free_cnt++;
    }
    return free_cnt * v->clsiz * v->secsiz;
}

static int fat_format_vol(HLEFatVol *v)
{
    if (!v || !v->buf || v->buf_size < 128)
        return FS_ERR_BAD_DRIVE;
    if (v->is_card && g_cb.fxbmp_plugged && !g_cb.fxbmp_plugged())
        return FS_ERR_BAD_DRIVE;

    memset(v->buf, 0, v->buf_size);

    /* Boot record matching BRInit00 / ExBRInit00 in shell/emu/core.c */
    v->buf[0] = 0x24;
    v->buf[1] = 0x8A;
    v->buf[2] = 0xDF;
    memcpy(v->buf + 3, v->oem_id, 8);
    wr_le16(v->buf + 11, 128);                                  /* secsiz */
    v->buf[13] = 1;                                             /* clsiz */
    wr_le16(v->buf + 14, 1);                                    /* nrsvsect */
    v->buf[16] = 1;                                             /* nfat */
    wr_le16(v->buf + 17, 64);                                   /* dirents */
    wr_le16(v->buf + 19, (uint16_t)(v->buf_size / 128u));       /* maxsect */
    v->buf[21] = 0xF9;                                          /* mid */
    wr_le16(v->buf + 22, 3);                                    /* fatlen */
    wr_le16(v->buf + 24, 1);                                    /* nsect */
    wr_le16(v->buf + 26, 1);                                    /* nheads */

    /* FAT reserved clusters 0 and 1: F9 FF FF */
    v->buf[0x80] = 0xF9;
    v->buf[0x81] = 0xFF;
    v->buf[0x82] = 0xFF;

    vol_load_bpb(v);
    return 0;
}

/* ============================================================================
 * PC-FX 18.3 directory entry name helpers (src/fsys/fatname.c, fatdir.c)
 * ============================================================================ */

static int fat_parse_name(const char *path, uint8_t ent_name[22], int *wild_out)
{
    int wild = 0;
    const unsigned char *p = (const unsigned char *)path;
    memset(ent_name, ' ', 11);
    ent_name[11] = 0;
    memset(ent_name + 12, 0, 10);

    if (p[0] == '.' && (p[1] == '\0' || (p[1] == '.' && p[2] == '\0')))
    {
        for (int i = 0; i < 8 && p[i]; i++)
            ent_name[i] = p[i];
        if (wild_out)
            *wild_out = 0;
        return 0;
    }

    int n = 8;
    uint8_t *dst = ent_name;
    unsigned char c = 0;
    while (n--)
    {
        c = *p;
        if (c && c != '.' && c != ';')
        {
            if (c == '*')
            {
                wild++;
                *dst++ = '?';
                while (n--) *dst++ = '?';
                p++;
                break;
            }
            if (c == '?') wild++;
            *dst++ = c;
            p++;
        }
        else
        {
            *dst++ = ' ';
        }
    }

    n = 10;
    dst = ent_name + 12;
    if (c == '*')
    {
        while (n--) *dst++ = '?';
    }
    else
    {
        while (n--)
        {
            c = *p;
            if (c && c != '.' && c != ';')
            {
                if (c == '*')
                {
                    wild++;
                    *dst++ = '?';
                    while (n--) *dst++ = '?';
                    p++;
                    break;
                }
                if (c == '?') wild++;
                *dst++ = c;
                p++;
            }
            else
            {
                *dst++ = 0;
            }
        }
    }

    c = *p;
    if (c && c != ';')
    {
        if (c != '.')
            return FS_ERR_NAME_OVER;
        p++;
    }

    n = 3;
    dst = ent_name + 8;
    while (n--)
    {
        c = *p;
        if (c && c != ';')
        {
            if (c == '*')
            {
                wild++;
                *dst++ = '?';
                while (n--) *dst++ = '?';
                p++;
                break;
            }
            if (c == '?') wild++;
            *dst++ = c;
            p++;
        }
        else
        {
            *dst++ = ' ';
        }
    }

    if (*p && *p != ';')
        return FS_ERR_EXT_OVER;

    if (wild_out)
        *wild_out = wild;
    return 0;
}

static bool fat_match_name(const uint8_t *ent, const uint8_t *pat)
{
    for (int i = 0; i < 11; i++)
    {
        uint8_t c = ent[i];
        if (i == 0 && c == 0x05)
            c = 0xE5;
        if (pat[i] != '?' && c != pat[i])
            return false;
    }
    for (int i = 12; i < 22; i++)
    {
        if (pat[i] != '?' && ent[i] != pat[i])
            return false;
    }
    return true;
}

static void fat_entry_name(char *dst, const uint8_t *de)
{
    int o = 0;
    for (int i = 0; i < 8; i++)
    {
        uint8_t c = de[i];
        if (i == 0 && c == 0x05)
            c = 0xE5;
        if (c == ' ')
            break;
        dst[o++] = (char)c;
    }
    for (int i = 12; i < 22; i++)
    {
        uint8_t c = de[i];
        if (c == 0)
            break;
        dst[o++] = (char)c;
    }
    if (de[8] != ' ')
    {
        dst[o++] = '.';
        for (int i = 8; i < 11; i++)
        {
            uint8_t c = de[i];
            if (c == ' ')
                break;
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

/* ============================================================================
 * Path resolution
 * ============================================================================ */

static int fsys_fullpath(const char *path, char *out, size_t out_size)
{
    char tmp[256];
    if (!path)
        path = "";

    if (path[0] == '/')
        snprintf(tmp, sizeof(tmp), "%s", path);
    else if (g_cur_path[0])
        snprintf(tmp, sizeof(tmp), "/%s/%s", g_cur_path, path);
    else
        snprintf(tmp, sizeof(tmp), "/%s", path);

    char *parts[32];
    int nparts = 0;
    char *p = tmp;
    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        char *start = p;
        while (*p && *p != '/')
            p++;
        if (*p)
            *p++ = '\0';
        if (strcmp(start, ".") == 0)
            continue;
        if (strcmp(start, "..") == 0)
        {
            if (nparts > 0)
                nparts--;
            continue;
        }
        if (nparts < 32)
            parts[nparts++] = start;
    }

    size_t pos = 0;
    if (nparts == 0)
    {
        out[0] = '/';
        out[1] = '\0';
        return 1;
    }
    for (int i = 0; i < nparts; i++)
    {
        size_t plen = strlen(parts[i]);
        if (pos + 1 + plen + 1 >= out_size)
            return FS_ERR_PATH_OVER;
        out[pos++] = '/';
        memcpy(out + pos, parts[i], plen);
        pos += plen;
    }
    out[pos] = '\0';
    return (int)pos;
}

static HLEFatVol *match_volume(const char *fullpath, const char **rel_out)
{
    const char *p = fullpath;
    if (*p == '/')
        p++;

    if (g_sram.mounted)
    {
        size_t mlen = strlen(g_sram.mount_path);
        if (strncmp(p, g_sram.mount_path, mlen) == 0 && (p[mlen] == '\0' || p[mlen] == '/'))
        {
            if (rel_out)
                *rel_out = (p[mlen] == '/') ? p + mlen + 1 : p + mlen;
            return &g_sram;
        }
    }
    if (g_card.mounted)
    {
        size_t mlen = strlen(g_card.mount_path);
        if (strncmp(p, g_card.mount_path, mlen) == 0 && (p[mlen] == '\0' || p[mlen] == '/'))
        {
            if (rel_out)
                *rel_out = (p[mlen] == '/') ? p + mlen + 1 : p + mlen;
            return &g_card;
        }
    }
    return NULL;
}

typedef struct
{
    HLEFatVol *vol;
    uint16_t dir_cluster; /* 0 = root */
    uint32_t sector;
    uint32_t offset;
    uint32_t left; /* sectors remaining in current cluster / root dir */
} HLEDirPos;

static int dir_init_root(HLEFatVol *v, HLEDirPos *dp)
{
    dp->vol = v;
    dp->dir_cluster = 0;
    dp->sector = v->dirtop;
    dp->offset = 0;
    dp->left = v->dirlen;
    return 0;
}

static int dir_init_cluster(HLEFatVol *v, uint16_t cluster, HLEDirPos *dp)
{
    dp->vol = v;
    dp->dir_cluster = cluster;
    dp->sector = vol_cluster_sector(v, cluster);
    dp->offset = 0;
    dp->left = v->clsiz;
    return 0;
}

static int dir_find(HLEDirPos *dp, const uint8_t pat[22], uint8_t atr_mask,
                    uint8_t *out_entry, char *out_name)
{
    HLEFatVol *v = dp->vol;
    while (1)
    {
        while (dp->left > 0)
        {
            uint8_t *sec = vol_sector_ptr(v, dp->sector);
            if (!sec)
                return FS_ERR_BAD_DEVICE;
            while (dp->offset < v->secsiz)
            {
                uint8_t *de = sec + dp->offset;
                if (de[0] == 0x00)
                {
                    dp->left = 0;
                    dp->dir_cluster = 0;
                    return FS_ERR_NO_FILES;
                }
                if (de[0] != FS_DIR_DELETED)
                {
                    uint8_t atr = de[11] & (FS_ATR_ARC | FS_ATR_DIR | FS_ATR_VOL);
                    if (atr == 0)
                        atr = FS_ATR_ARC;
                    if (fat_match_name(de, pat))
                    {
                        if (atr & atr_mask)
                        {
                            if (out_entry)
                                memcpy(out_entry, de, 32);
                            if (out_name)
                                fat_entry_name(out_name, de);
                            return 0;
                        }
                        return FS_ERR_BAD_NAME;
                    }
                }
                dp->offset += 32;
            }
            dp->offset = 0;
            dp->sector++;
            dp->left--;
        }
        if (dp->dir_cluster == 0)
            break;
        uint16_t next = fat_get_entry(v, dp->dir_cluster);
        if (next == 0xFFFFu || next == 0)
            break;
        dir_init_cluster(v, next, dp);
    }
    return FS_ERR_NO_FILES;
}

static int dir_advance(HLEDirPos *dp)
{
    HLEFatVol *v = dp->vol;
    dp->offset += 32;
    if (dp->offset >= v->secsiz)
    {
        dp->offset = 0;
        dp->sector++;
        if (dp->left > 0)
            dp->left--;
        if (dp->left == 0)
        {
            if (dp->dir_cluster == 0)
                return FS_ERR_NO_FILES;
            uint16_t next = fat_get_entry(v, dp->dir_cluster);
            if (next == 0xFFFFu || next == 0)
                return FS_ERR_NO_FILES;
            dir_init_cluster(v, next, dp);
        }
    }
    return 0;
}

static int dir_walk(HLEFatVol *v, const char *dir_rel, HLEDirPos *dp)
{
    dir_init_root(v, dp);
    if (!dir_rel || !*dir_rel)
        return 0;

    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", dir_rel);
    char *p = tmp;
    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        char *elem = p;
        while (*p && *p != '/')
            p++;
        if (*p)
            *p++ = '\0';

        uint8_t pat[22];
        int wild = 0;
        int r = fat_parse_name(elem, pat, &wild);
        if (r != 0)
            return r;
        if (wild)
            return FS_ERR_BAD_PATH;

        uint8_t de[32];
        r = dir_find(dp, pat, FS_ATR_DIR, de, NULL);
        if (r != 0)
            return r;
        uint16_t cluster = rd_le16(de + 0x1A);
        if (cluster == 0)
            dir_init_root(v, dp);
        else
            dir_init_cluster(v, cluster, dp);
    }
    return 0;
}

static int split_parent_and_leaf(const char *rel, char *parent, size_t parent_sz,
                                 char *leaf, size_t leaf_sz)
{
    if (!rel || !*rel)
    {
        parent[0] = '\0';
        leaf[0] = '\0';
        return 0;
    }
    const char *slash = strrchr(rel, '/');
    if (!slash)
    {
        parent[0] = '\0';
        snprintf(leaf, leaf_sz, "%s", rel);
        return 0;
    }
    size_t plen = (size_t)(slash - rel);
    if (plen >= parent_sz)
        return FS_ERR_PATH_OVER;
    memcpy(parent, rel, plen);
    parent[plen] = '\0';
    snprintf(leaf, leaf_sz, "%s", slash + 1);
    return 0;
}

static int dir_alloc_entry(HLEDirPos *dp, const uint8_t name_tpl[22], uint8_t atr,
                           uint32_t *out_sector, uint32_t *out_offset, uint16_t *out_cluster)
{
    HLEFatVol *v = dp->vol;
    while (1)
    {
        while (dp->left > 0)
        {
            uint8_t *sec = vol_sector_ptr(v, dp->sector);
            if (!sec)
                return FS_ERR_BAD_DEVICE;
            while (dp->offset < v->secsiz)
            {
                uint8_t *de = sec + dp->offset;
                if (de[0] == 0x00 || de[0] == FS_DIR_DELETED)
                {
                    int cl = fat_alloc_cluster(v);
                    if (cl < 0)
                        return cl;
                    memset(de, 0, 32);
                    memcpy(de, name_tpl, 22);
                    if (de[0] == 0xE5)
                        de[0] = 0x05;
                    de[11] = atr;
                    wr_le16(de + 0x16, (uint16_t)(g_datetime & 0xFFFFu));
                    wr_le16(de + 0x18, (uint16_t)(g_datetime >> 16));
                    wr_le16(de + 0x1A, (uint16_t)cl);
                    wr_le32(de + 0x1C, 0);

                    /* Zero first allocated cluster */
                    uint32_t s0 = vol_cluster_sector(v, (uint16_t)cl);
                    for (uint32_t s = 0; s < v->clsiz; s++)
                    {
                        uint8_t *cs = vol_sector_ptr(v, s0 + s);
                        if (cs)
                            memset(cs, 0, v->secsiz);
                    }

                    *out_sector = dp->sector;
                    *out_offset = dp->offset;
                    *out_cluster = (uint16_t)cl;
                    return 0;
                }
                dp->offset += 32;
            }
            dp->offset = 0;
            dp->sector++;
            dp->left--;
        }
        if (dp->dir_cluster == 0)
            break;
        uint16_t next = fat_get_entry(v, dp->dir_cluster);
        if (next == 0xFFFFu || next == 0)
        {
            int cl = fat_alloc_cluster(v);
            if (cl < 0)
                return cl;
            fat_set_entry(v, dp->dir_cluster, (uint16_t)cl);
            uint32_t s0 = vol_cluster_sector(v, (uint16_t)cl);
            for (uint32_t s = 0; s < v->clsiz; s++)
            {
                uint8_t *cs = vol_sector_ptr(v, s0 + s);
                if (cs)
                    memset(cs, 0, v->secsiz);
            }
            next = (uint16_t)cl;
        }
        dir_init_cluster(v, next, dp);
    }
    return FS_ERR_DIR_FULL;
}

static bool fat_ensure_ready(HLEFatVol *v)
{
    if (!v || !v->mounted)
        return false;
    if (v->is_card && g_cb.fxbmp_plugged && !g_cb.fxbmp_plugged())
        return false;
    if (v->dirty_bpb || !bkup_check_id(v))
    {
        if (!vol_load_bpb(v))
            return false;
    }
    return bkup_check_id(v);
}

/* ============================================================================
 * Guest-RAM heap allocator (matches asm/fsys/heap.s)
 * ============================================================================ */

static void hle_heap_init(uint32_t sptr, uint32_t eptr)
{
    sptr = (sptr + 3u) & ~3u;
    eptr &= ~3u;
    if (eptr <= sptr + FS_MB_HDR)
    {
        g_heap_free = 0;
        g_heap_used = 0;
        g_heap_start = g_heap_end = 0;
        return;
    }
    g_heap_start = sptr;
    g_heap_end = eptr;
    g_heap_free = sptr;
    g_heap_used = 0;
    guest_write_u32(sptr + 0x0, 0);
    guest_write_u32(sptr + 0x4, eptr);
    guest_write_u32(sptr + 0x8, 0);
    guest_write_u32(sptr + 0xC, FS_TAG_FREE);
}

static void heap_unlink(uint32_t *head, uint32_t node)
{
    uint32_t prev = 0, next = 0;
    guest_read_u32(node + 0x0, &prev);
    guest_read_u32(node + 0x8, &next);
    if (prev)
        guest_write_u32(prev + 0x8, next);
    else
        *head = next;
    if (next)
        guest_write_u32(next + 0x0, prev);
}

static void heap_push(uint32_t *head, uint32_t node)
{
    uint32_t old = *head;
    if (old)
        guest_write_u32(old + 0x0, node);
    guest_write_u32(node + 0x8, old);
    guest_write_u32(node + 0x0, 0);
    *head = node;
}

static void heap_compact(void)
{
    /* Simple address-order merge of free blocks. */
    uint32_t sorted = 0;
    while (g_heap_free)
    {
        uint32_t lowest = 0xFFFFFFFFu;
        uint32_t cur = g_heap_free;
        while (cur)
        {
            if (cur < lowest)
                lowest = cur;
            uint32_t next = 0;
            guest_read_u32(cur + 0x8, &next);
            cur = next;
        }
        if (lowest == 0xFFFFFFFFu)
            break;
        heap_unlink(&g_heap_free, lowest);
        if (sorted)
        {
            uint32_t end = 0;
            guest_read_u32(sorted + 0x4, &end);
            if (end == lowest)
            {
                uint32_t lend = 0;
                guest_read_u32(lowest + 0x4, &lend);
                guest_write_u32(sorted + 0x4, lend);
                continue;
            }
        }
        heap_push(&sorted, lowest);
    }
    g_heap_free = sorted;
}

static uint32_t hle_fsys_malloc(uint32_t len)
{
    uint32_t need = (len + FS_MB_HDR + 3u) & ~3u;
    for (int pass = 0; pass < 2; pass++)
    {
        uint32_t blk = g_heap_free;
        while (blk)
        {
            uint32_t end = 0, next = 0;
            guest_read_u32(blk + 0x4, &end);
            guest_read_u32(blk + 0x8, &next);
            uint32_t sz = end - blk;
            if (sz >= need)
            {
                heap_unlink(&g_heap_free, blk);
                uint32_t rem = sz - need;
                if (rem >= FS_MB_MIN)
                {
                    uint32_t split = blk + need;
                    guest_write_u32(split + 0x4, end);
                    guest_write_u32(split + 0xC, FS_TAG_FREE);
                    heap_push(&g_heap_free, split);
                    guest_write_u32(blk + 0x4, split);
                }
                guest_write_u32(blk + 0xC, FS_TAG_USED);
                heap_push(&g_heap_used, blk);
                return blk + FS_MB_HDR;
            }
            blk = next;
        }
        heap_compact();
    }
    return 0;
}

static int hle_fsys_free(uint32_t ptr)
{
    if (ptr < FS_MB_HDR)
        return -1;
    uint32_t blk = ptr - FS_MB_HDR;
    uint32_t tag = 0;
    if (!guest_read_u32(blk + 0xC, &tag) || tag != FS_TAG_USED)
        return -1;
    heap_unlink(&g_heap_used, blk);
    guest_write_u32(blk + 0xC, FS_TAG_FREE);
    heap_push(&g_heap_free, blk);
    return 0;
}

static int hle_fsys_setblock(uint32_t ptr, uint32_t new_len)
{
    if (ptr < FS_MB_HDR)
        return -1;
    uint32_t blk = ptr - FS_MB_HDR;
    uint32_t tag = 0, end = 0;
    if (!guest_read_u32(blk + 0xC, &tag) || tag != FS_TAG_USED)
        return -1;
    guest_read_u32(blk + 0x4, &end);
    uint32_t need = (new_len + FS_MB_HDR + 3u) & ~3u;
    uint32_t cur_sz = end - blk;
    if (need <= cur_sz)
    {
        uint32_t rem = cur_sz - need;
        if (rem >= FS_MB_MIN)
        {
            uint32_t split = blk + need;
            guest_write_u32(split + 0x4, end);
            guest_write_u32(split + 0xC, FS_TAG_FREE);
            heap_push(&g_heap_free, split);
            guest_write_u32(blk + 0x4, split);
        }
        return 0;
    }
    /* Try extending into adjacent free block */
    uint32_t f = g_heap_free;
    while (f)
    {
        uint32_t fend = 0, fnext = 0;
        guest_read_u32(f + 0x4, &fend);
        guest_read_u32(f + 0x8, &fnext);
        if (f == end && (fend - blk) >= need)
        {
            heap_unlink(&g_heap_free, f);
            uint32_t rem = (fend - blk) - need;
            if (rem >= FS_MB_MIN)
            {
                uint32_t split = blk + need;
                guest_write_u32(split + 0x4, fend);
                guest_write_u32(split + 0xC, FS_TAG_FREE);
                heap_push(&g_heap_free, split);
                guest_write_u32(blk + 0x4, split);
            }
            else
            {
                guest_write_u32(blk + 0x4, fend);
            }
            return 0;
        }
        f = fnext;
    }
    return -1;
}

/* ============================================================================
 * fsys_dispatch (27 BIOS calls)
 * ============================================================================ */

static int hle_fsys_init(uint32_t sptr, uint32_t eptr)
{
    memset(g_files, 0, sizeof(g_files));
    g_cur_path[0] = '\0';
    g_datetime = 0;
    hle_heap_init(sptr, eptr);

    g_sram.mounted = vol_load_bpb(&g_sram);
    g_card.mounted = vol_load_bpb(&g_card);
    return g_sram.mounted ? 0 : FS_ERR_BAD_DRIVE;
}

static int hle_fsys_open(uint32_t path_addr, int mode)
{
    char raw[128], full[128];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;

    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;
    if (!fat_ensure_ready(v))
        return FS_ERR_NOT_FMT;

    int hnd = -1;
    for (int i = 0; i < FS_NFILES; i++)
    {
        if (!g_files[i].used)
        {
            hnd = i;
            break;
        }
    }
    if (hnd < 0)
        return FS_ERR_HND_EMPTY;

    char parent[128], leaf[64];
    r = split_parent_and_leaf(rel, parent, sizeof(parent), leaf, sizeof(leaf));
    if (r < 0)
        return r;
    if (!leaf[0])
        return FS_ERR_BAD_NAME;

    uint8_t pat[22];
    int wild = 0;
    r = fat_parse_name(leaf, pat, &wild);
    if (r != 0)
        return r;
    if (wild)
        return FS_ERR_BAD_NAME;

    HLEDirPos dp;
    r = dir_walk(v, parent, &dp);
    if (r != 0)
        return r;

    uint8_t de[32];
    r = dir_find(&dp, pat, FS_ATR_ARC, de, NULL);
    HLEFile *f = &g_files[hnd];
    memset(f, 0, sizeof(*f));
    f->vol = v;
    f->mode = mode;

    if (r == 0)
    {
        if ((mode & (FS_O_CREAT | FS_O_EXCL)) == (FS_O_CREAT | FS_O_EXCL))
            return FS_ERR_FILE_EXIST;
        f->start_cluster = rd_le16(de + 0x1A);
        f->fsize = rd_le32(de + 0x1C);
        f->ftime = (uint32_t)rd_le16(de + 0x16) | ((uint32_t)rd_le16(de + 0x18) << 16);
        f->atr = de[11];
        f->dir_sector = dp.sector;
        f->dir_offset = dp.offset;
        if (mode & FS_O_TRUNC)
        {
            if (f->start_cluster >= 2)
            {
                uint16_t next = fat_get_entry(v, f->start_cluster);
                if (next != 0xFFFFu && next != 0)
                    fat_free_chain(v, next);
                fat_set_entry(v, f->start_cluster, 0xFFFFu);
            }
            f->fsize = 0;
            f->stat |= FS_ST_WRITTEN;
        }
        if (mode & FS_O_APPEND)
            f->fptr = f->fsize;
    }
    else if (r == FS_ERR_NO_FILES && (mode & FS_O_CREAT))
    {
        dir_walk(v, parent, &dp);
        uint32_t dsec = 0, doff = 0;
        uint16_t cl = 0;
        r = dir_alloc_entry(&dp, pat, FS_ATR_ARC, &dsec, &doff, &cl);
        if (r != 0)
            return r;
        f->start_cluster = cl;
        f->fsize = 0;
        f->ftime = g_datetime;
        f->atr = FS_ATR_ARC;
        f->dir_sector = dsec;
        f->dir_offset = doff;
        f->stat |= FS_ST_WRITTEN;
    }
    else
    {
        return r;
    }

    f->used = true;
    f->cur_cluster = f->start_cluster;
    f->cur_cluster_idx = 0;
    snprintf(f->name, sizeof(f->name), "%.31s", leaf);
    return hnd;
}

static uint16_t file_seek_cluster(HLEFile *f, uint32_t target_idx, bool allocate)
{
    HLEFatVol *v = f->vol;
    if (f->start_cluster < 2)
    {
        if (!allocate)
            return 0xFFFFu;
        int cl = fat_alloc_cluster(v);
        if (cl < 0)
            return 0xFFFFu;
        f->start_cluster = (uint16_t)cl;
        f->cur_cluster = (uint16_t)cl;
        f->cur_cluster_idx = 0;
    }

    uint16_t c;
    uint32_t idx;
    if (target_idx >= f->cur_cluster_idx && f->cur_cluster >= 2)
    {
        c = f->cur_cluster;
        idx = f->cur_cluster_idx;
    }
    else
    {
        c = f->start_cluster;
        idx = 0;
    }

    while (idx < target_idx)
    {
        uint16_t next = fat_get_entry(v, c);
        if (next == 0xFFFFu || next == 0)
        {
            if (!allocate)
                return 0xFFFFu;
            int cl = fat_alloc_cluster(v);
            if (cl < 0)
                return 0xFFFFu;
            fat_set_entry(v, c, (uint16_t)cl);
            next = (uint16_t)cl;
        }
        c = next;
        idx++;
    }
    f->cur_cluster = c;
    f->cur_cluster_idx = idx;
    return c;
}

static int hle_fsys_read(int hnd, uint32_t buf_addr, int length)
{
    if (hnd < 0 || hnd >= FS_NFILES || !g_files[hnd].used)
        return FS_ERR_BAD_HND;
    HLEFile *f = &g_files[hnd];
    if ((f->mode & FS_O_READ) == 0)
        return FS_ERR_BAD_MODE;
    if (length <= 0 || f->fptr >= f->fsize)
        return 0;

    uint32_t rem = f->fsize - f->fptr;
    if ((uint32_t)length < rem)
        rem = (uint32_t)length;

    HLEFatVol *v = f->vol;
    uint32_t cl_bytes = (uint32_t)v->clsiz * v->secsiz;
    uint32_t done = 0;

    while (done < rem)
    {
        uint32_t cl_idx = f->fptr / cl_bytes;
        uint32_t cl_off = f->fptr % cl_bytes;
        uint16_t cl = file_seek_cluster(f, cl_idx, false);
        if (cl == 0xFFFFu || cl < 2)
            break;

        uint32_t chunk = cl_bytes - cl_off;
        if (chunk > rem - done)
            chunk = rem - done;

        uint8_t *dst = guest_ptr(buf_addr + done, chunk, true);
        if (!dst)
            break;
        uint32_t sec_base = vol_cluster_sector(v, cl);
        uint32_t off_in_cl = cl_off;
        uint32_t left = chunk;
        while (left > 0)
        {
            uint32_t s = off_in_cl / v->secsiz;
            uint32_t so = off_in_cl % v->secsiz;
            uint32_t n = v->secsiz - so;
            if (n > left)
                n = left;
            uint8_t *src = vol_sector_ptr(v, sec_base + s);
            if (!src)
                break;
            memcpy(dst, src + so, n);
            dst += n;
            off_in_cl += n;
            left -= n;
        }
        f->fptr += chunk;
        done += chunk;
    }
    return (int)done;
}

static int hle_fsys_write(int hnd, uint32_t buf_addr, int length)
{
    if (hnd < 0 || hnd >= FS_NFILES || !g_files[hnd].used)
        return FS_ERR_BAD_HND;
    HLEFile *f = &g_files[hnd];
    if ((f->mode & FS_O_WRITE) == 0)
        return FS_ERR_BAD_MODE;
    if (length <= 0)
        return 0;

    HLEFatVol *v = f->vol;
    uint32_t cl_bytes = (uint32_t)v->clsiz * v->secsiz;
    uint32_t done = 0;

    while (done < (uint32_t)length)
    {
        uint32_t cl_idx = f->fptr / cl_bytes;
        uint32_t cl_off = f->fptr % cl_bytes;
        uint16_t cl = file_seek_cluster(f, cl_idx, true);
        if (cl == 0xFFFFu || cl < 2)
            return done > 0 ? (int)done : FS_ERR_DISK_FULL;

        uint32_t chunk = cl_bytes - cl_off;
        if (chunk > (uint32_t)length - done)
            chunk = (uint32_t)length - done;

        const uint8_t *src = guest_ptr(buf_addr + done, chunk, false);
        if (!src)
            break;
        uint32_t sec_base = vol_cluster_sector(v, cl);
        uint32_t off_in_cl = cl_off;
        uint32_t left = chunk;
        while (left > 0)
        {
            uint32_t s = off_in_cl / v->secsiz;
            uint32_t so = off_in_cl % v->secsiz;
            uint32_t n = v->secsiz - so;
            if (n > left)
                n = left;
            uint8_t *dst = vol_sector_ptr(v, sec_base + s);
            if (!dst)
                break;
            memcpy(dst + so, src, n);
            src += n;
            off_in_cl += n;
            left -= n;
        }
        f->fptr += chunk;
        done += chunk;
        if (f->fptr > f->fsize)
            f->fsize = f->fptr;
    }
    f->stat |= FS_ST_WRITTEN;
    return (int)done;
}

static int hle_fsys_seek(int hnd, int32_t offset, int mode)
{
    if (hnd < 0 || hnd >= FS_NFILES || !g_files[hnd].used)
        return FS_ERR_BAD_HND;
    HLEFile *f = &g_files[hnd];
    int64_t pos;
    switch (mode)
    {
    case FS_SEEK_SET: pos = (int64_t)offset; break;
    case FS_SEEK_CUR: pos = (int64_t)f->fptr + offset; break;
    case FS_SEEK_END: pos = (int64_t)f->fsize + offset; break;
    default: return FS_ERR_BAD_PARA;
    }
    if (pos < 0 || pos > (int64_t)f->fsize)
        return FS_ERR_SEEK_OVER;
    f->fptr = (uint32_t)pos;
    return (int)f->fptr;
}

static int hle_fsys_close(int hnd)
{
    if (hnd < 0 || hnd >= FS_NFILES || !g_files[hnd].used)
        return FS_ERR_BAD_HND;
    HLEFile *f = &g_files[hnd];
    if (f->stat & (FS_ST_WRITTEN | FS_ST_TIMESET))
    {
        uint8_t *sec = vol_sector_ptr(f->vol, f->dir_sector);
        if (sec)
        {
            uint8_t *de = sec + f->dir_offset;
            uint32_t t = (f->stat & FS_ST_TIMESET) ? f->ftime : g_datetime;
            wr_le16(de + 0x16, (uint16_t)(t & 0xFFFFu));
            wr_le16(de + 0x18, (uint16_t)(t >> 16));
            wr_le16(de + 0x1A, f->start_cluster);
            wr_le32(de + 0x1C, f->fsize);
        }
    }
    f->used = false;
    return 0;
}

static int hle_fsys_delete(uint32_t path_addr)
{
    char raw[128], full[128], parent[128], leaf[64];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;
    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;
    if (!fat_ensure_ready(v))
        return FS_ERR_NOT_FMT;
    split_parent_and_leaf(rel, parent, sizeof(parent), leaf, sizeof(leaf));

    uint8_t pat[22];
    int wild = 0;
    r = fat_parse_name(leaf, pat, &wild);
    if (r != 0)
        return r;
    if (wild)
        return FS_ERR_BAD_NAME;

    HLEDirPos dp;
    r = dir_walk(v, parent, &dp);
    if (r != 0)
        return r;
    uint8_t de[32];
    r = dir_find(&dp, pat, FS_ATR_ARC, de, NULL);
    if (r != 0)
        return r;
    uint16_t cl = rd_le16(de + 0x1A);
    if (cl >= 2)
        fat_free_chain(v, cl);
    uint8_t *sec = vol_sector_ptr(v, dp.sector);
    if (sec)
        sec[dp.offset] = FS_DIR_DELETED;
    return 0;
}

static int hle_fsys_rename(uint32_t old_addr, uint32_t new_addr)
{
    char raw[128], full[128], parent[128], leaf[64], new_name[64];
    if (!guest_read_str(old_addr, raw, sizeof(raw)) ||
        !guest_read_str(new_addr, new_name, sizeof(new_name)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;
    if (strcmp(full + 1, g_cur_path) == 0)
        return FS_ERR_CUR_DIR;
    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;
    if (!fat_ensure_ready(v))
        return FS_ERR_NOT_FMT;
    split_parent_and_leaf(rel, parent, sizeof(parent), leaf, sizeof(leaf));

    uint8_t old_pat[22], new_pat[22];
    int wild = 0;
    if ((r = fat_parse_name(leaf, old_pat, &wild)) != 0 || wild)
        return r ? r : FS_ERR_BAD_NAME;
    if ((r = fat_parse_name(new_name, new_pat, &wild)) != 0 || wild)
        return r ? r : FS_ERR_BAD_NAME;

    HLEDirPos dp;
    r = dir_walk(v, parent, &dp);
    if (r != 0)
        return r;
    uint8_t de[32];
    r = dir_find(&dp, old_pat, FS_ATR_ARC | FS_ATR_DIR, de, NULL);
    if (r != 0)
        return r;
    uint8_t *sec = vol_sector_ptr(v, dp.sector);
    if (!sec)
        return FS_ERR_BAD_DEVICE;
    uint8_t *dst = sec + dp.offset;
    memcpy(dst, new_pat, 11);
    memcpy(dst + 12, new_pat + 12, 10);
    if (dst[0] == 0xE5)
        dst[0] = 0x05;
    return 0;
}

static int hle_fsys_mkdir(uint32_t path_addr)
{
    char raw[128], full[128], parent[128], leaf[64];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;
    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;
    if (!fat_ensure_ready(v))
        return FS_ERR_NOT_FMT;
    split_parent_and_leaf(rel, parent, sizeof(parent), leaf, sizeof(leaf));

    uint8_t pat[22];
    int wild = 0;
    if ((r = fat_parse_name(leaf, pat, &wild)) != 0 || wild)
        return r ? r : FS_ERR_BAD_NAME;

    HLEDirPos dp;
    r = dir_walk(v, parent, &dp);
    if (r != 0)
        return r;
    uint16_t parent_cl = dp.dir_cluster;
    uint8_t de[32];
    if (dir_find(&dp, pat, FS_ATR_ARC | FS_ATR_DIR, de, NULL) == 0)
        return FS_ERR_FILE_EXIST;

    dir_walk(v, parent, &dp);
    uint32_t dsec = 0, doff = 0;
    uint16_t cl = 0;
    r = dir_alloc_entry(&dp, pat, FS_ATR_DIR, &dsec, &doff, &cl);
    if (r != 0)
        return r;

    uint8_t *cs = vol_sector_ptr(v, vol_cluster_sector(v, cl));
    if (cs)
    {
        uint8_t dot[22];
        fat_parse_name(".", dot, NULL);
        memcpy(cs + 0x00, dot, 22);
        cs[0x0B] = FS_ATR_DIR;
        wr_le16(cs + 0x1A, cl);

        fat_parse_name("..", dot, NULL);
        memcpy(cs + 0x20, dot, 22);
        cs[0x2B] = FS_ATR_DIR;
        wr_le16(cs + 0x3A, parent_cl);
    }
    return 0;
}

static int hle_fsys_rmdir(uint32_t path_addr)
{
    char raw[128], full[128], parent[128], leaf[64];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;
    if (strcmp(full + 1, g_cur_path) == 0)
        return FS_ERR_CUR_DIR;
    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;
    if (!fat_ensure_ready(v))
        return FS_ERR_NOT_FMT;
    split_parent_and_leaf(rel, parent, sizeof(parent), leaf, sizeof(leaf));

    uint8_t pat[22];
    int wild = 0;
    if ((r = fat_parse_name(leaf, pat, &wild)) != 0 || wild)
        return r ? r : FS_ERR_BAD_NAME;

    HLEDirPos dp;
    r = dir_walk(v, parent, &dp);
    if (r != 0)
        return r;
    uint8_t de[32];
    r = dir_find(&dp, pat, FS_ATR_DIR, de, NULL);
    if (r != 0)
        return r;
    uint16_t cl = rd_le16(de + 0x1A);
    if (cl >= 2)
        fat_free_chain(v, cl);
    uint8_t *sec = vol_sector_ptr(v, dp.sector);
    if (sec)
        sec[dp.offset] = FS_DIR_DELETED;
    return 0;
}

/* FILESBF guest offsets (include/fsys.h) */
#define FBF_FLG      0x00u
#define FBF_FSYSP    0x04u
#define FBF_TEMP     0x08u
#define FBF_FSIZE    0x48u
#define FBF_FTIME    0x4Cu
#define FBF_ATR      0x50u
#define FBF_PATH     0x54u
#define FBF_NAME     0xD4u
#define FBF_UPATH    0xD8u
#define FBF_NAME_MAX 0xDCu

static int hle_fsys_nfiles(uint32_t bf_addr)
{
    uint8_t *bf = guest_ptr(bf_addr, 0xE0, true);
    if (!bf)
        return FS_ERR_NO_FILES;

    uint32_t flg = rd_le32(bf + FBF_FLG);
    char pattern[64];
    memcpy(pattern, bf + FBF_TEMP, 63);
    pattern[63] = '\0';

    if (flg == FS_START)
    {
        char dir_path[128];
        memcpy(dir_path, bf + FBF_PATH, 127);
        dir_path[127] = '\0';

        const char *rel = NULL;
        HLEFatVol *v = match_volume(dir_path, &rel);
        if (!v)
        {
            /* Virtual mount listing for "/". */
            if (dir_path[0] == '\0')
            {
                if (g_sram.mounted)
                {
                    strcpy((char *)(bf + FBF_PATH), "SRAM");
                    wr_le32(bf + FBF_FLG, FS_MOUNTS);
                    wr_le32(bf + FBF_FSYSP, g_sram.fake_fsys_addr);
                    wr_le32(bf + FBF_FSIZE, 0);
                    wr_le32(bf + FBF_FTIME, 0);
                    wr_le32(bf + FBF_ATR, FS_ATR_DIR);
                    wr_le32(bf + FBF_NAME, bf_addr + FBF_PATH);
                    return 0;
                }
                if (g_card.mounted)
                {
                    strcpy((char *)(bf + FBF_PATH), "CARD");
                    wr_le32(bf + FBF_FLG, FS_MOUNTS);
                    wr_le32(bf + FBF_FSYSP, g_card.fake_fsys_addr);
                    wr_le32(bf + FBF_FSIZE, 0);
                    wr_le32(bf + FBF_FTIME, 0);
                    wr_le32(bf + FBF_ATR, FS_ATR_DIR);
                    wr_le32(bf + FBF_NAME, bf_addr + FBF_PATH);
                    return 0;
                }
            }
            return FS_ERR_NO_FILES;
        }
        if (!fat_ensure_ready(v))
            return FS_ERR_NOT_FMT;

        HLEDirPos dp;
        int r = dir_walk(v, rel, &dp);
        if (r != 0)
            return r;

        wr_le32(bf + FBF_FLG, FS_FILES);
        wr_le32(bf + FBF_FSYSP, v->fake_fsys_addr);
        /* Store search cursor inside bf->temp[32..47] */
        wr_le32(bf + FBF_TEMP + 32, dp.dir_cluster);
        wr_le32(bf + FBF_TEMP + 36, dp.sector);
        wr_le32(bf + FBF_TEMP + 40, dp.offset);
        wr_le32(bf + FBF_TEMP + 44, dp.left);
        flg = FS_FILES;
    }

    if (flg == FS_MOUNTS)
    {
        uint32_t fsysp = rd_le32(bf + FBF_FSYSP);
        if (fsysp == g_sram.fake_fsys_addr && g_card.mounted)
        {
            wr_le32(bf + FBF_FSYSP, g_card.fake_fsys_addr);
            strcpy((char *)(bf + FBF_PATH), "CARD");
            wr_le32(bf + FBF_NAME, bf_addr + FBF_PATH);
            return 0;
        }
        return FS_ERR_NO_FILES;
    }

    if (flg == FS_FILES)
    {
        uint32_t fsysp = rd_le32(bf + FBF_FSYSP);
        HLEFatVol *v = (fsysp == g_card.fake_fsys_addr) ? &g_card : &g_sram;
        if (!fat_ensure_ready(v))
            return FS_ERR_NO_FILES;

        uint8_t pat[22];
        if (fat_parse_name(pattern, pat, NULL) != 0)
            return FS_ERR_NO_FILES;

        HLEDirPos dp;
        dp.vol = v;
        dp.dir_cluster = (uint16_t)rd_le32(bf + FBF_TEMP + 32);
        dp.sector = rd_le32(bf + FBF_TEMP + 36);
        dp.offset = rd_le32(bf + FBF_TEMP + 40);
        dp.left = rd_le32(bf + FBF_TEMP + 44);

        uint8_t de[32];
        char found_name[64];
        int r = dir_find(&dp, pat, FS_ATR_ARC | FS_ATR_DIR, de, found_name);
        if (r != 0)
            return FS_ERR_NO_FILES;

        uint32_t name_ptr = rd_le32(bf + FBF_NAME);
        uint32_t name_off = name_ptr - (bf_addr + FBF_PATH);
        if (name_off < 128)
        {
            uint32_t max_len = 128 - name_off;
            strncpy((char *)(bf + FBF_PATH + name_off), found_name, max_len - 1);
            bf[FBF_PATH + 127] = '\0';
        }
        wr_le32(bf + FBF_FSIZE, rd_le32(de + 0x1C));
        wr_le32(bf + FBF_FTIME, (uint32_t)rd_le16(de + 0x16) | ((uint32_t)rd_le16(de + 0x18) << 16));
        wr_le32(bf + FBF_ATR, de[11]);

        if (dir_advance(&dp) != 0)
            dp.left = 0;
        wr_le32(bf + FBF_TEMP + 32, dp.dir_cluster);
        wr_le32(bf + FBF_TEMP + 36, dp.sector);
        wr_le32(bf + FBF_TEMP + 40, dp.offset);
        wr_le32(bf + FBF_TEMP + 44, dp.left);
        return 0;
    }

    return FS_ERR_NO_FILES;
}

static int hle_fsys_ffiles(uint32_t bf_addr, uint32_t path_addr)
{
    char raw[128], full[128];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int n = fsys_fullpath(raw, full, sizeof(full));
    if (n < 0)
        return n;

    uint8_t *bf = guest_ptr(bf_addr, 0xE0, true);
    if (!bf)
        return FS_ERR_BAD_PARA;
    memset(bf, 0, 0xE0);

    char *slash = strrchr(full, '/');
    const char *pat = slash ? slash + 1 : full;
    if (slash)
        *slash = '\0';
    const char *dir = full[0] == '/' ? full + 1 : full;
    size_t dlen = strlen(dir);

    size_t plen = strlen(pat);
    if (plen > 31) plen = 31;
    memcpy(bf + FBF_TEMP, pat, plen);
    bf[FBF_TEMP + plen] = '\0';
    strcpy((char *)(bf + FBF_PATH), dir);
    wr_le32(bf + FBF_NAME, bf_addr + FBF_PATH + (uint32_t)dlen + 1u);
    wr_le32(bf + FBF_NAME_MAX, 128u - ((uint32_t)dlen + 1u));
    wr_le32(bf + FBF_FLG, FS_START);
    return hle_fsys_nfiles(bf_addr);
}

static int hle_fsys_ctrl(uint32_t path_addr, int no, uint32_t buf_addr, int len)
{
    char raw[128], full[128];
    if (!guest_read_str(path_addr, raw, sizeof(raw)))
        return FS_ERR_BAD_PATH;
    int r = fsys_fullpath(raw, full, sizeof(full));
    if (r < 0)
        return r;
    const char *rel = NULL;
    HLEFatVol *v = match_volume(full, &rel);
    if (!v)
        return FS_ERR_UMOUNTED;

    switch (no)
    {
    case FS_CTRL_IPLREAD:
    {
        if (!v->buf)
            return FS_ERR_BAD_DRIVE;
        int n = len > (int)v->secsiz ? (int)v->secsiz : len;
        uint8_t *dst = guest_ptr(buf_addr, (uint32_t)(n > 0 ? n : 1), true);
        if (dst && n > 0)
            memcpy(dst, v->buf, (size_t)n);
        return (int)v->secsiz;
    }
    case FS_CTRL_IPLWRITE:
    {
        if (!v->buf)
            return FS_ERR_BAD_DRIVE;
        int n = len > (int)v->secsiz ? (int)v->secsiz : len;
        const uint8_t *src = guest_ptr(buf_addr, (uint32_t)(n > 0 ? n : 1), false);
        if (src && n > 0)
            memcpy(v->buf, src, (size_t)n);
        v->dirty_bpb = true;
        return n;
    }
    case FS_CTRL_BPBGET:
    {
        int ret = bkup_check_id(v) ? 0 : FS_ERR_NOT_FMT;
        vol_load_bpb(v);
        uint8_t *dst = guest_ptr(buf_addr, 24, true);
        if (dst)
        {
            memset(dst, 0, 24);
            wr_le16(dst + 0x00, v->secsiz);
            dst[0x02] = v->clsiz;
            dst[0x03] = v->nfat;
            wr_le16(dst + 0x04, v->nrsvsect);
            wr_le16(dst + 0x06, v->dirents);
            wr_le16(dst + 0x08, v->maxsect);
            dst[0x0A] = v->mid;
            dst[0x0B] = v->fatlen;
            wr_le16(dst + 0x10, 1);
            wr_le16(dst + 0x12, 1);
        }
        return ret;
    }
    case FS_CTRL_BPBSET:
    {
        const uint8_t *src = guest_ptr(buf_addr, 24, false);
        if (src && v->buf)
        {
            memcpy(v->buf + 3, v->oem_id, 8);
            memcpy(v->buf + 11, src + 0x00, 2); /* secsiz */
            v->buf[13] = src[0x02];             /* clsiz */
            memcpy(v->buf + 14, src + 0x04, 2); /* nrsvsect */
            v->buf[16] = src[0x03];             /* nfat */
            memcpy(v->buf + 17, src + 0x06, 2); /* dirents */
            memcpy(v->buf + 19, src + 0x08, 2); /* maxsect */
            v->buf[21] = src[0x0A];             /* mid */
            wr_le16(v->buf + 22, src[0x0B]);    /* fatlen */
            v->dirty_bpb = true;
        }
        return 0;
    }
    case FS_CTRL_GETSTAT:
    {
        /* bit 0: battery good (card), bit 1: formatted, bit 2: present */
        int st = v->is_card ? 5 : 4;
        if (v->is_card && g_cb.fxbmp_plugged && !g_cb.fxbmp_plugged())
            return 0;
        if (bkup_check_id(v))
            st |= 2;
        return st;
    }
    default:
        return FS_ERR_BAD_CMD;
    }
}

static void handle_sysfunc(void)
{
    uint32_t fn = V810_GetPR(10);
    uint32_t a0 = V810_GetPR(6);
    uint32_t a1 = V810_GetPR(7);
    uint32_t a2 = V810_GetPR(8);
    uint32_t a3 = V810_GetPR(9);
    int32_t ret = -1;

    switch (fn)
    {
    case 0:  ret = hle_fsys_init(a0, a1); break;
    case 1:  ret = 0; break; /* fsys_mount */
    case 2:  ret = hle_fsys_ctrl(a0, (int)a1, a2, (int)a3); break;
    case 3:  /* fsys_getfsys */
    {
        char raw[128], full[128];
        ret = 0;
        if (guest_read_str(a0, raw, sizeof(raw)) && fsys_fullpath(raw, full, sizeof(full)) >= 0)
        {
            HLEFatVol *v = match_volume(full, NULL);
            if (v)
                ret = (int32_t)v->fake_fsys_addr;
        }
        break;
    }
    case 4:  /* fsys_format */
    {
        char raw[128], full[128], id[32];
        if (!guest_read_str(a1, id, sizeof(id)) || strcmp(id, "FSYS_FORMAT_OK") != 0)
        {
            ret = FS_ERR_BAD_CMD;
            break;
        }
        if (!guest_read_str(a0, raw, sizeof(raw)))
        {
            ret = FS_ERR_BAD_PATH;
            break;
        }
        int r = fsys_fullpath(raw, full, sizeof(full));
        if (r < 0) { ret = r; break; }
        HLEFatVol *v = match_volume(full, NULL);
        ret = v ? fat_format_vol(v) : FS_ERR_UMOUNTED;
        break;
    }
    case 5:  /* fsys_diskfree */
    {
        char raw[128], full[128];
        if (!guest_read_str(a0, raw, sizeof(raw))) { ret = FS_ERR_BAD_PATH; break; }
        int r = fsys_fullpath(raw, full, sizeof(full));
        if (r < 0) { ret = r; break; }
        HLEFatVol *v = match_volume(full, NULL);
        if (!v) { ret = FS_ERR_UMOUNTED; break; }
        if (!fat_ensure_ready(v)) { ret = FS_ERR_NOT_FMT; break; }
        ret = (int32_t)fat_free_bytes(v);
        break;
    }
    case 6:  /* fsys_getblocks */
    {
        char raw[128], full[128];
        if (!guest_read_str(a0, raw, sizeof(raw))) { ret = FS_ERR_BAD_PATH; break; }
        int r = fsys_fullpath(raw, full, sizeof(full));
        if (r < 0) { ret = r; break; }
        HLEFatVol *v = match_volume(full, NULL);
        if (!v) { ret = FS_ERR_UMOUNTED; break; }
        if (!fat_ensure_ready(v)) { ret = FS_ERR_NOT_FMT; break; }
        ret = (int32_t)((uint32_t)v->secsiz * v->clsiz);
        break;
    }
    case 7:  ret = hle_fsys_open(a0, (int)a1); break;
    case 8:  ret = hle_fsys_read((int)a0, a1, (int)a2); break;
    case 9:  ret = hle_fsys_write((int)a0, a1, (int)a2); break;
    case 10: ret = hle_fsys_seek((int)a0, (int32_t)a1, (int)a2); break;
    case 11: /* fsys_htime */
        if ((int)a0 < 0 || (int)a0 >= FS_NFILES || !g_files[a0].used)
            ret = FS_ERR_BAD_HND;
        else if ((int32_t)a1 == -1)
            ret = (int32_t)g_files[a0].ftime;
        else if ((g_files[a0].mode & FS_O_WRITE) == 0)
            ret = FS_ERR_BAD_MODE;
        else { g_files[a0].ftime = a1; g_files[a0].stat |= FS_ST_TIMESET; ret = 0; }
        break;
    case 12: ret = hle_fsys_close((int)a0); break;
    case 13: ret = hle_fsys_delete(a0); break;
    case 14: ret = hle_fsys_rename(a0, a1); break;
    case 15: ret = hle_fsys_mkdir(a0); break;
    case 16: ret = hle_fsys_rmdir(a0); break;
    case 17: /* fsys_chdir */
    {
        char raw[128], full[128];
        if (!guest_read_str(a0, raw, sizeof(raw))) { ret = FS_ERR_BAD_PATH; break; }
        int r = fsys_fullpath(raw, full, sizeof(full));
        if (r < 0) { ret = r; break; }
        snprintf(g_cur_path, sizeof(g_cur_path), "%s", full + 1);
        ret = 0;
        break;
    }
    case 18: /* fsys_curdir */
    {
        char full[128];
        snprintf(full, sizeof(full), "/%s", g_cur_path);
        guest_write_str(a0, full);
        ret = 0;
        break;
    }
    case 19: ret = hle_fsys_ffiles(a0, a1); break;
    case 20: ret = hle_fsys_nfiles(a0); break;
    case 21: ret = 0; break; /* fsys_efiles */
    case 22: /* fsys_datetime */
        ret = (int32_t)g_datetime;
        if ((int32_t)a0 != -1)
            g_datetime = a0;
        break;
    case 23: /* fsys_m_init */
        memset(g_files, 0, sizeof(g_files));
        g_cur_path[0] = '\0';
        ret = 0;
        break;
    case 24: ret = (int32_t)hle_fsys_malloc(a0); break;
    case 25: ret = hle_fsys_free(a0); break;
    case 26: ret = hle_fsys_setblock(a0, a1); break;
    default: ret = -1; break;
    }

    guest_return((uint32_t)ret);
}

/* ============================================================================
 * ROM font lookup (TRAP 0x1F)
 * ============================================================================ */

static void handle_font_adrs(void)
{
    uint32_t code = V810_GetPR(6) & 0xFFFFu;
    uint32_t font = V810_GetPR(7);
    uint32_t addr = 0;

    if (font >= 2 && font <= 5 && code <= 0xFFu)
    {
        addr = HLE_BIOS_BASE + hle_font_offsets[font] + code * hle_font_glyph_bytes[font];
    }
    else if ((font == 0 || font == 1) && g_cb.bios_rom)
    {
        const uint32_t base_off = hle_font_offsets[font];
        const uint8_t *tbl = g_cb.bios_rom + base_off;
        const uint32_t num_ranges = tbl[1];
        const uint32_t glyph_bytes = hle_font_glyph_bytes[font];
        const uint32_t glyph_base = base_off + 2u + num_ranges * 4u;
        uint32_t index = 0;

        for (uint32_t r = 0; r < num_ranges; r++)
        {
            const uint32_t start = rd_le16(tbl + 2u + r * 4u);
            const uint32_t end   = rd_le16(tbl + 4u + r * 4u);
            if (code >= start && code <= end)
            {
                const uint32_t off = glyph_base + (index + (code - start)) * glyph_bytes;
                if (off + glyph_bytes <= HLE_BIOS_SIZE)
                    addr = HLE_BIOS_BASE + off;
                break;
            }
            index += (end - start + 1u);
        }
    }
    guest_return(addr);
}

/* ============================================================================
 * Native boot sequence (TRAP 0x1C / 0x1D)
 * ============================================================================ */

static bool boot_cd_image(uint32_t *exec_out)
{
    if (!g_cb.get_cd)
        return false;
    CDIF *cd = g_cb.get_cd();
    if (!cd)
        return false;

    TOC toc;
    CDIF_ReadTOC_C(cd, &toc);

    int32_t boot_lba = -1;
    int32_t boot_track = -1;
    uint8_t sec[2048];

    for (int32_t trk = toc.first_track; trk <= toc.last_track; trk++)
    {
        if (!(toc.tracks[trk].control & 0x04))
            continue; /* audio track */
        int32_t lba = toc.tracks[trk].lba;
        if (CDIF_ReadSector_C(cd, sec, lba, 1, true) != 1)
            continue;
        if (memcmp(sec, "PC-FX:", 6) == 0)
        {
            boot_lba = lba;
            boot_track = trk;
            break;
        }
    }

    if (boot_lba < 0)
    {
        fprintf(stderr, "[HLE BIOS] No PC-FX data track found on disc.\n");
        return false;
    }

    /* Read program header from boot_lba + 1 into RAM 0x6000 (src/boot/cdboot.c) */
    uint8_t hdr[2048];
    if (CDIF_ReadSector_C(cd, hdr, boot_lba + 1, 1, false) != 1)
    {
        fprintf(stderr, "[HLE BIOS] Failed to read PC-FX boot header sector.\n");
        return false;
    }
    if (g_cb.ram && g_cb.ram_size >= 0x6800u)
        memcpy(g_cb.ram + 0x6000u, hdr, sizeof(hdr));

    uint32_t first_sector = rd_le32(hdr + 0x20);
    uint32_t sector_count = rd_le32(hdr + 0x24);
    uint32_t load_addr    = rd_le32(hdr + 0x28);
    uint32_t exec_addr    = rd_le32(hdr + 0x2C);
    uint32_t ram_load     = load_addr & 0x001FFFFFu;

    if (sector_count == 0 || ram_load >= g_cb.ram_size ||
        sector_count * 2048u > g_cb.ram_size - ram_load)
    {
        fprintf(stderr, "[HLE BIOS] Invalid boot header: load=0x%08X sectors=%u exec=0x%08X\n",
                load_addr, sector_count, exec_addr);
        return false;
    }

    for (uint32_t i = 0; i < sector_count; i++)
    {
        if (CDIF_ReadSector_C(cd, g_cb.ram + ram_load + i * 2048u,
                              boot_lba + (int32_t)first_sector + (int32_t)i, 1, false) != 1)
        {
            fprintf(stderr, "[HLE BIOS] Failed reading boot sector %u/%u (LBA %u).\n",
                    i, sector_count, (uint32_t)boot_lba + first_sector + i);
            return false;
        }
    }

    /* Fill BootInfo at 0x00007F40 (include/syswork.h, src/boot/cdboot.c) */
    guest_write_u32(HLE_BOOT_INFO_SCSIID, HLE_CD_SCSI_ID);
    guest_write_u32(HLE_BOOT_INFO_TRACK,  (uint32_t)boot_track);
    guest_write_u32(HLE_BOOT_INFO_BLOCK,  (uint32_t)boot_lba);
    guest_write_u32(HLE_BOOT_INFO_EXEC,   exec_addr);
    guest_write_u32(HLE_BOOT_INFO_ERRNO,  0);

    fprintf(stderr, "[HLE BIOS] Booted PC-FX track %d LBA %d -> load=0x%08X (%u sectors) exec=0x%08X\n",
            boot_track, boot_lba, load_addr, sector_count, exec_addr);

    if (exec_out)
        *exec_out = exec_addr;
    return true;
}

static void handle_reset(bool soft_reset)
{
    (void)soft_reset;
    PCFX_HLEBIOS_Reset();

    /* V810 initial state matching asm/boot/start.s */
    V810_SetSR(PSW, V810_PSW_ID);
    V810_SetPR(3, HLE_RAM_SIZE_DEFAULT); /* sp = 0x00200000 */
    V810_SetPR(4, 0x001F8000u);          /* gp */
    V810_SetSR(CHCW, 0);                 /* cache cleared and left off */

    /* Populate SYSWORK area at 0x00007F00..0x00007FFF */
    if (g_cb.ram && g_cb.ram_size >= 0x8000u)
    {
        guest_write_u32(HLE_IPL_70A_AR, HLE_IO_70A_AR);
        guest_write_u32(HLE_IPL_70A_DR, HLE_IO_70A_DR);
        guest_write_u32(HLE_IPL_70B_AR, HLE_IO_70B_AR);
        guest_write_u32(HLE_IPL_70B_DR, HLE_IO_70B_DR);
        for (int i = 0; i < 6; i++)
            guest_write_u32(HLE_ROM_FONTS + (uint32_t)i * 4u,
                            HLE_BIOS_BASE + hle_font_offsets[i]);
        guest_write_u32(HLE_BMP_BATT_LOW, 0);
        guest_write_u32(HLE_MEMEND, g_cb.ram_size - 1u);

        /* Default RAM interrupt vectors: RETI everywhere, soft reset at slot 9 (0x7FE4) */
        for (uint32_t slot = 0; slot < 16; slot++)
        {
            uint32_t addr = HLE_IRQVEC_TOP + slot * 4u;
            wr_le16(g_cb.ram + addr + 0, V810_OP_RETI);
            wr_le16(g_cb.ram + addr + 2, V810_OP_NOP);
        }
        write_jr_ram(g_cb.ram, HLE_IRQVEC_SOFT_RESET, HLE_ENTRY_SOFT_RESET);
    }

    if (g_cb.init_hardware)
        g_cb.init_hardware();

    uint32_t exec_addr = 0;
    if (boot_cd_image(&exec_addr))
    {
        V810_SetSR(PSW, V810_PSW_ID);
        V810_SetSR(CHCW, 0);
        V810_SetPC(exec_addr & ~1u);
    }
    else
    {
        /* No bootable PC-FX CD: park CPU cleanly at reset trap */
        V810_SetPC(0xFFFFFFF0u);
    }
}

/* ============================================================================
 * Trap entry
 * ============================================================================ */

bool PCFX_HLEBIOS_HandleTrap(uint32_t trap_id)
{
    if (!g_active)
        return false;

    switch (trap_id)
    {
    case PCFX_HLE_TRAP_RESET:
        handle_reset(false);
        return true;
    case PCFX_HLE_TRAP_SOFT_RESET:
        handle_reset(true);
        return true;
    case PCFX_HLE_TRAP_SYSFUNC:
        handle_sysfunc();
        return true;
    case PCFX_HLE_TRAP_FONT_ADRS:
        handle_font_adrs();
        return true;
    default:
        return false;
    }
}
