/*
 * uPD7810 / uPD78C10 CPU core (the PC-FX CD drive's microcontroller).
 *
 * Plain C (GNU C), no SDL, no emulator globals. The instruction set, the
 * opcode tables and the peripheral timing are ported from MAME's upd7810
 * driver (BSD-3-Clause, copyright Juergen Buchmueller and the MAME team):
 * upd7810_ops.inc and upd7810_tables.inc are generated from it by
 * tools/gen_upd7810.py, and upd7810.c is a hand port of upd7810.cpp for the
 * 7810 family.
 *
 * The 78C10 has no internal ROM. Program memory is the external bus, and the
 * 256 bytes of internal RAM at FF00h-FFFFh overlay it while MM bit 3 is set.
 */
#ifndef PCFX_UPD7810_H
#define PCFX_UPD7810_H

#include <stdint.h>

/* Port numbers for the callbacks (PA, PB, PC, PD, PF). */
enum
{
 UPD7810_PORTA = 0,
 UPD7810_PORTB,
 UPD7810_PORTC,
 UPD7810_PORTD,
 UPD7810_PORTF
};

/* Port T (uPD7807 only). Accepted so the opcode tables link; reads return 0xFF. */
enum
{
 UPD7807_PORTT = 5
};

/* Interrupt input lines for upd7810_set_input(). */
enum
{
 UPD7810_LINE_NMI = 0,
 UPD7810_LINE_INTF1,
 UPD7810_LINE_INTF2
};

/* Opcode table entry (generated tables): handler, length, cycles, cycles when skipped, flags. */
typedef struct upd7810_s upd7810_t;
typedef void (*upd7810_opfunc_t)(upd7810_t *m);

typedef struct
{
 upd7810_opfunc_t fn;
 uint8_t oplen;
 uint8_t cycles;
 uint8_t cycles_skip;
 uint8_t mask_l0_l1;
} upd7810_opcode_t;

/* Little-endian register pair, as MAME's PAIR union. */
typedef union
{
 uint32_t d;
 struct { uint8_t l, h, h2, h3; } b;
 struct { uint16_t l, h; } w;
} upd7810_pair_t;

/*
 * Hooks the host provides. Each receives the context pointer given to
 * upd7810_init(). Everything is optional except read/write.
 */
typedef struct
{
 void *ctx;
 /* External program bus (addresses that are not internal RAM). */
 uint8_t (*read)(void *ctx, uint16_t addr);
 void (*write)(void *ctx, uint16_t addr, uint8_t data);
 /* Ports: port_in returns the pins for the bits set in mask; port_out gets the driven value. */
 uint8_t (*port_in)(void *ctx, int port, uint8_t mask);
 void (*port_out)(void *ctx, int port, uint8_t data);
 /* Serial and timer pins. */
 void (*to_out)(void *ctx, int state);
 void (*co0_out)(void *ctx, int state);
 void (*co1_out)(void *ctx, int state);
 void (*txd_out)(void *ctx, int state);
 int (*rxd_in)(void *ctx);
 /* Analog inputs AN0..AN7: returns an 8-bit conversion result. */
 uint8_t (*an_in)(void *ctx, int channel);
} upd7810_host_t;

struct upd7810_s
{
 upd7810_host_t host;

 upd7810_pair_t ppc, pc, sp;
 uint8_t op, op2;
 uint8_t iff, iff_pending;
 uint8_t psw;
 upd7810_pair_t ea, va, bc, de, hl;
 upd7810_pair_t ea2, va2, bc2, de2, hl2;
 upd7810_pair_t cnt, tm, ecnt, etm;
 uint8_t ma, mb, mcc, mc, mm, mf, mt, tmm, etmm, eom, sml, smh, panm, anm, mkl, mkh, zcm;
 uint8_t pa_in, pb_in, pc_in, pd_in, pf_in;
 uint8_t pa_out, pb_out, pc_out, pd_out, pf_out;
 uint8_t pa_pullups, pb_pullups, pc_pullups, pd_pullups, pf_pullups;
 uint8_t cr[4];
 uint8_t txb, rxb;
 uint8_t txd, rxd, sck, ti, to, ci, lv0, lv1, co0, co1;
 uint16_t irr, itf;
 int nmi, int1, int2;
 uint8_t halt;
 uint16_t txs, rxs;
 uint8_t txcnt, rxcnt, txbuf;
 int32_t ovc0, ovc1, ovce, ovcf, ovcs;
 uint8_t edges;
 uint16_t adcnt;
 uint8_t adtot, tmpcr;
 int shdone, adout, adin, adrange;

 /* Internal RAM FF00h-FFFFh, mapped while ram_view is set (MM bit 3). */
 uint8_t iram[256];
 int ram_view;

 const upd7810_opcode_t *opXX, *op48, *op4C, *op4D, *op60, *op64, *op70, *op74;

 int icount;
};

/* Reset to the power-on state of a 78C10 (internal RAM view on, MM = 8). */
void upd7810_init(upd7810_t *m, const upd7810_host_t *host);
void upd7810_reset(upd7810_t *m);

/* Run for `cycles` machine cycles (3 clocks each on the uPD7810 family). Returns cycles used. */
int upd7810_execute(upd7810_t *m, int cycles);

/* Drive an interrupt input line (UPD7810_LINE_*). */
void upd7810_set_input(upd7810_t *m, int line, int state);

/* Read a register-file byte through the CPU's own view (for hosts and debugging). */
uint8_t upd7810_read_mem(upd7810_t *m, uint16_t addr);

#endif
