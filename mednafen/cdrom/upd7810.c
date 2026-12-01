/*
 * uPD7810 / uPD78C10 CPU core: hand port of MAME's upd7810.cpp (7810 family
 * only) and macros from upd7810_macros.h. See upd7810.h.
 *
 * MAME license (BSD-3-Clause), copyright-holders: Juergen Buchmueller.
 *
 * Portable uPD7810/11, 7810H/11H, 78C10/C11/C14 emulator V0.3
 *
 * Built from the NEC "uPD7810 User's Manual" as MAME implements it. Quirks
 * are kept as MAME has them (the SIO framing, the timer prescalers, the
 * ADC sequencing) because the drive firmware depends on the timing.
 */
#include <stdint.h>
#include <string.h>

#include "upd7810.h"

/* ---- flags, interrupt bits, and register aliases (from MAME upd7810.h and upd7810_macros.h) ---- */

enum
{
 CY = 0x01,
 F1 = 0x02,
 UPD7810_L0 = 0x04,
 UPD7810_L1 = 0x08,
 HC = 0x10,
 SK = 0x20,
 Z  = 0x40,
 F7 = 0x80
};

enum
{
 INTAN4  = 0x0001,
 INTAN5  = 0x0002,
 INTAN6  = 0x0004,
 INTAN7  = 0x0008,
 INTSB   = 0x0010
};

enum
{
 INTFNMI = 0x0001,
 INTFT0  = 0x0002,
 INTFT1  = 0x0004,
 INTF1   = 0x0008,
 INTF2   = 0x0010,
 INTFE0  = 0x0020,
 INTFE1  = 0x0040,
 INTFEIN = 0x0080,
 INTFAD  = 0x0100,
 INTFSR  = 0x0200,
 INTFST  = 0x0400,
 INTER   = 0x0800,
 INTOV   = 0x1000,
 INTF0   = 0x2000
};

#define CLEAR_LINE  0
#define ASSERT_LINE 1

#define L0 UPD7810_L0
#define L1 UPD7810_L1

#define PPC     (cpu->ppc.w.l)
#define PC      (cpu->pc.w.l)
#define PCL     (cpu->pc.b.l)
#define PCH     (cpu->pc.b.h)
#define PCD     (cpu->pc.d)
#define SP      (cpu->sp.w.l)
#define SPL     (cpu->sp.b.l)
#define SPH     (cpu->sp.b.h)
#define SPD     (cpu->sp.d)
#define PSW     (cpu->psw)
#define OP      (cpu->op)
#define OP2     (cpu->op2)
#define IFF     (cpu->iff)
#define EA      (cpu->ea.w.l)
#define EAL     (cpu->ea.b.l)
#define EAH     (cpu->ea.b.h)
#define VA      (cpu->va.w.l)
#define V       (cpu->va.b.h)
#define A       (cpu->va.b.l)
#define VAD     (cpu->va.d)
#define BC      (cpu->bc.w.l)
#define B       (cpu->bc.b.h)
#define C       (cpu->bc.b.l)
#define DE      (cpu->de.w.l)
#define D       (cpu->de.b.h)
#define E       (cpu->de.b.l)
#define HL      (cpu->hl.w.l)
#define H       (cpu->hl.b.h)
#define L       (cpu->hl.b.l)
#define EA2     (cpu->ea2.w.l)
#define VA2     (cpu->va2.w.l)
#define BC2     (cpu->bc2.w.l)
#define DE2     (cpu->de2.w.l)
#define HL2     (cpu->hl2.w.l)

#define OVC0    (cpu->ovc0)
#define OVC1    (cpu->ovc1)
#define OVCE    (cpu->ovce)
#define OVCF    (cpu->ovcf)
#define OVCS    (cpu->ovcs)
#define EDGES   (cpu->edges)

#define CNT0    (cpu->cnt.b.l)
#define CNT1    (cpu->cnt.b.h)
#define TM0     (cpu->tm.b.l)
#define TM1     (cpu->tm.b.h)
#define ECNT    (cpu->ecnt.w.l)
#define ECPT    (cpu->ecnt.w.h)
#define ETM0    (cpu->etm.w.l)
#define ETM1    (cpu->etm.w.h)

#define MA      (cpu->ma)
#define MB      (cpu->mb)
#define MCC     (cpu->mcc)
#define MC      (cpu->mc)
#define MM      (cpu->mm)
#define MF      (cpu->mf)
#define MT      (cpu->mt)
#define TMM     (cpu->tmm)
#define ETMM    (cpu->etmm)
#define EOM     (cpu->eom)
#define SML     (cpu->sml)
#define SMH     (cpu->smh)
#define PANM    (cpu->panm)
#define ANM     (cpu->anm)
#define MKL     (cpu->mkl)
#define MKH     (cpu->mkh)
#define ZCM     (cpu->zcm)

#define CR      (cpu->cr)
#define RXB     (cpu->rxb)
#define TXB     (cpu->txb)

#define RXD     (cpu->rxd)
#define TXD     (cpu->txd)
#define SCK     (cpu->sck)
#define TI      (cpu->ti)
#define TO      (cpu->to)
#define CI      (cpu->ci)
#define LV0     (cpu->lv0)
#define LV1     (cpu->lv1)
#define CO0     (cpu->co0)
#define CO1     (cpu->co1)

#define IRR     (cpu->irr)
#define ITF     (cpu->itf)

#define BIT(x, n) (((x) >> (n)) & 1)
#define UPD7810_LOG(...) ((void)0)

#define RDOP(O)     O = upd7810_rd_op(cpu, PCD); PC++
#define RDOPARG(X)  X = upd7810_rd_op(cpu, PCD); PC++
#define RM(X)       upd7810_rm(cpu, (X))
#define WM(X, Y)    upd7810_wm(cpu, (X), (Y))
#define RP(P)       upd7810_rp(cpu, (P))
#define WP(P, D)    upd7810_wp(cpu, (P), (D))

#define ZHC_ADD(after,before,carry)     \
 if (after == 0) PSW |= Z; else PSW &= ~Z; \
 if (after == before) \
  PSW = (PSW&~CY) | (carry); \
 else if (after < before)            \
  PSW |= CY;          \
 else                                \
  PSW &= ~CY;             \
 if ((after & 15) < (before & 15))   \
  PSW |= HC;                      \
 else                                \
  PSW &= ~HC;

#define ZHC_SUB(after,before,carry)     \
 if (after == 0) PSW |= Z; else PSW &= ~Z; \
 if (before == after)                    \
  PSW = (PSW & ~CY) | (carry);    \
 else if (after > before)            \
  PSW |= CY;          \
 else                                \
  PSW &= ~CY;             \
 if ((after & 15) > (before & 15))   \
  PSW |= HC;                      \
 else                                \
  PSW &= ~HC;

#define SKIP_CY     if (CY == (PSW & CY)) PSW |= SK
#define SKIP_NC     if (0 == (PSW & CY)) PSW |= SK
#define SKIP_Z      if (Z == (PSW & Z)) PSW |= SK
#define SKIP_NZ     if (0 == (PSW & Z)) PSW |= SK

#define SET_Z(n)    if (n) PSW &= ~Z; else PSW |= Z

/* ---- memory and ports ---- */

static uint8_t upd7810_rm(upd7810_t *cpu, uint16_t addr)
{
 if (cpu->ram_view && addr >= 0xff00)
  return cpu->iram[addr & 0xff];
 if (cpu->host.read)
  return cpu->host.read(cpu->host.ctx, addr);
 return 0xff;
}

static void upd7810_wm(upd7810_t *cpu, uint16_t addr, uint8_t data)
{
 if (cpu->ram_view && addr >= 0xff00)
 {
  cpu->iram[addr & 0xff] = data;
  return;
 }
 if (cpu->host.write)
  cpu->host.write(cpu->host.ctx, addr, data);
}

static uint8_t upd7810_rd_op(upd7810_t *cpu, uint16_t addr)
{
 return upd7810_rm(cpu, addr);
}

static uint8_t upd7810_port_in(upd7810_t *cpu, int port, uint8_t mask)
{
 if (cpu->host.port_in)
  return cpu->host.port_in(cpu->host.ctx, port, mask);
 return 0xff;
}

static void upd7810_port_out(upd7810_t *cpu, int port, uint8_t data)
{
 if (cpu->host.port_out)
  cpu->host.port_out(cpu->host.ctx, port, data);
}

static void upd7810_write_pc(upd7810_t *cpu, uint8_t data);
static uint8_t upd7810_read_pc(upd7810_t *cpu);
static void upd7810_write_smh(upd7810_t *cpu, uint8_t data);
static void upd7810_write_EOM(upd7810_t *cpu);
static void upd7810_write_TXB(upd7810_t *cpu);
static void upd7810_handle_timers(upd7810_t *cpu, int cycles);
static void upd7810_take_irq(upd7810_t *cpu);
static void upd7810_update_sio(upd7810_t *cpu, int cycles);
static void upd7810_wp(upd7810_t *cpu, int port, uint8_t data);
static void upd7810_sio_input(upd7810_t *cpu);
static void upd7810_sio_output(upd7810_t *cpu);

static uint8_t upd7810_read_pc(upd7810_t *cpu)
{
 uint8_t data;
 if (cpu->mc && cpu->host.port_in)  /* no need to read if the port is set as output */
  cpu->pc_in = upd7810_port_in(cpu, UPD7810_PORTC, cpu->mc);
 data = (cpu->pc_in & cpu->mc) | (cpu->pc_out & ~cpu->mc);
 if (cpu->mcc & 0x01)   /* PC0 = TxD output */
  data = (data & ~0x01) | (cpu->txd & 1 ? 0x01 : 0x00);
 if (cpu->mcc & 0x02)   /* PC1 = RxD input */
  data = (data & ~0x02) | (cpu->rxd & 1 ? 0x02 : 0x00);
 if (cpu->mcc & 0x04)   /* PC2 = SCK input/output */
  data = (data & ~0x04) | (cpu->sck & 1 ? 0x04 : 0x00);
 if (cpu->mcc & 0x08)   /* PC3 = TI/INT2 input */
  data = (data & ~0x08) | (cpu->int2 & 1 ? 0x08 : 0x00);
 if (cpu->mcc & 0x10)   /* PC4 = TO output */
  data = (data & ~0x10) | (cpu->to & 1 ? 0x10 : 0x00);
 if (cpu->mcc & 0x20)   /* PC5 = CI input */
  data = (data & ~0x20) | (cpu->ci & 1 ? 0x20 : 0x00);
 if (cpu->mcc & 0x40)   /* PC6 = CO0 output */
  data = (data & ~0x40) | (cpu->co0 & 1 ? 0x40 : 0x00);
 if (cpu->mcc & 0x80)   /* PC7 = CO1 output */
  data = (data & ~0x80) | (cpu->co1 & 1 ? 0x80 : 0x00);
 return data;
}

static uint8_t upd7810_rp(upd7810_t *cpu, int port)
{
 uint8_t data = 0xff;
 switch (port)
 {
 case UPD7810_PORTA:
  if (cpu->ma && cpu->host.port_in)
   cpu->pa_in = upd7810_port_in(cpu, UPD7810_PORTA, cpu->ma);
  data = (cpu->pa_in & cpu->ma) | (cpu->pa_out & ~cpu->ma);
  break;
 case UPD7810_PORTB:
  if (cpu->mb && cpu->host.port_in)
   cpu->pb_in = upd7810_port_in(cpu, UPD7810_PORTB, cpu->mb);
  data = (cpu->pb_in & cpu->mb) | (cpu->pb_out & ~cpu->mb);
  break;
 case UPD7810_PORTC:
  data = upd7810_read_pc(cpu);
  break;
 case UPD7810_PORTD:
  if (cpu->host.port_in)
   cpu->pd_in = upd7810_port_in(cpu, UPD7810_PORTD, 0xff);
  switch (cpu->mm & 0x07)
  {
  case 0x00:          /* PD input mode, PF port mode */
   data = cpu->pd_in;
   break;
  case 0x01:          /* PD output mode, PF port mode */
   data = cpu->pd_out;
   break;
  default:            /* PD extension mode, PF port/extension mode */
   data = 0xff;
   break;
  }
  break;
 case UPD7807_PORTT:
  data = 0xff;
  if (cpu->host.port_in)
   data = upd7810_port_in(cpu, UPD7807_PORTT, 0xff);
  break;
 case UPD7810_PORTF:
  if (cpu->mf && cpu->host.port_in)
   cpu->pf_in = upd7810_port_in(cpu, UPD7810_PORTF, cpu->mf);
  switch (cpu->mm & 0x06)
  {
  case 0x00:          /* PD input/output mode, PF port mode */
   data = (cpu->pf_in & cpu->mf) | (cpu->pf_out & ~cpu->mf);
   break;
  case 0x02:          /* PD extension mode, PF0-3 extension mode, PF4-7 port mode */
   data = (cpu->pf_in & cpu->mf) | (cpu->pf_out & ~cpu->mf);
   data |= 0x0f;
   break;
  case 0x04:          /* PD extension mode, PF0-5 extension mode, PF6-7 port mode */
   data = (cpu->pf_in & cpu->mf) | (cpu->pf_out & ~cpu->mf);
   data |= 0x3f;
   break;
  case 0x06:
   data = 0xff;
   break;
  }
  break;
 default:
  break;
 }
 return data;
}

static void upd7810_write_pc(upd7810_t *cpu, uint8_t data)
{
 data = (data & ~cpu->mc) | (cpu->pc_pullups & cpu->mc);
 if (cpu->mcc & 0x01)
  data = (data & ~0x01) | (cpu->txd & 1 ? 0x01 : 0x00);
 if (cpu->mcc & 0x02)
  data = (data & ~0x02) | (cpu->rxd & 1 ? 0x02 : 0x00);
 if (cpu->mcc & 0x04)
  data = (data & ~0x04) | (cpu->sck & 1 ? 0x04 : 0x00);
 if (cpu->mcc & 0x08)
  data = (data & ~0x08) | (cpu->int2 & 1 ? 0x08 : 0x00);
 if (cpu->mcc & 0x10)
  data = (data & ~0x10) | (cpu->to & 1 ? 0x10 : 0x00);
 if (cpu->mcc & 0x20)
  data = (data & ~0x20) | (cpu->ci & 1 ? 0x20 : 0x00);
 if (cpu->mcc & 0x40)
  data = (data & ~0x40) | (cpu->co0 & 1 ? 0x40 : 0x00);
 if (cpu->mcc & 0x80)
  data = (data & ~0x80) | (cpu->co1 & 1 ? 0x80 : 0x00);
 upd7810_port_out(cpu, UPD7810_PORTC, data);
}

static void upd7810_wp(upd7810_t *cpu, int port, uint8_t data)
{
 switch (port)
 {
 case UPD7810_PORTA:
  cpu->pa_out = data;
  data = (data & ~cpu->ma) | (cpu->pa_pullups & cpu->ma);
  upd7810_port_out(cpu, UPD7810_PORTA, data);
  break;
 case UPD7810_PORTB:
  cpu->pb_out = data;
  data = (data & ~cpu->mb) | (cpu->pb_pullups & cpu->mb);
  upd7810_port_out(cpu, UPD7810_PORTB, data);
  break;
 case UPD7810_PORTC:
  cpu->pc_out = data;
  upd7810_write_pc(cpu, data);
  break;
 case UPD7810_PORTD:
  cpu->pd_out = data;
  switch (cpu->mm & 0x07)
  {
  case 0x00:          /* PD input mode, PF port mode */
   data = cpu->pd_pullups;
   break;
  case 0x01:          /* PD output mode, PF port mode */
   data = cpu->pd_out;
   break;
  default:            /* PD extension mode, PF port/extension mode */
   return;
  }
  upd7810_port_out(cpu, UPD7810_PORTD, data);
  break;
 case UPD7810_PORTF:
  cpu->pf_out = data;
  data = (data & ~cpu->mf) | (cpu->pf_pullups & cpu->mf);
  switch (cpu->mm & 0x06)
  {
  case 0x00:
   break;
  case 0x02:
   data |= 0x0f;
   break;
  case 0x04:
   data |= 0x3f;
   break;
  case 0x06:
   data |= 0xff;
   break;
  }
  upd7810_port_out(cpu, UPD7810_PORTF, data);
  break;
 default:
  break;
 }
}

/* ---- interrupts ---- */

static void upd7810_take_irq(upd7810_t *cpu)
{
 uint16_t vector = 0;
 uint16_t irr_mask = 0;
 int irqline = 0;

 /* check the interrupts in priority sequence */
 if (IRR & INTFNMI)
 {
  vector = 0x0004;
  irr_mask = INTFNMI;
 }
 else if ((IRR & INTFT0) && 0 == (MKL & 0x02))
 {
  vector = 0x0008;
  if (0 != (MKL & 0x04))
   irr_mask = INTFT0;
 }
 else if ((IRR & INTFT1) && 0 == (MKL & 0x04))
 {
  vector = 0x0008;
  if (0 != (MKL & 0x02))
   irr_mask = INTFT1;
 }
 else if ((IRR & INTF1) && 0 == (MKL & 0x08))
 {
  irqline = UPD7810_LINE_INTF1;
  vector = 0x0010;
  if (0 != (MKL & 0x10))
   irr_mask = INTF1;
 }
 else if ((IRR & INTF2) && 0 == (MKL & 0x10))
 {
  irqline = UPD7810_LINE_INTF2;
  vector = 0x0010;
  if (0 != (MKL & 0x08))
   irr_mask = INTF2;
 }
 else if ((IRR & INTFE0) && 0 == (MKL & 0x20))
 {
  vector = 0x0018;
  if (0 != (MKL & 0x40))
   irr_mask = INTFE0;
 }
 else if ((IRR & INTFE1) && 0 == (MKL & 0x40))
 {
  vector = 0x0018;
  if (0 != (MKL & 0x20))
   irr_mask = INTFE1;
 }
 else if ((IRR & INTFEIN) && 0 == (MKL & 0x80))
 {
  vector = 0x0020;
  if (0 != (MKH & 0x01))
   irr_mask = INTFEIN;
 }
 else if ((IRR & INTFAD) && 0 == (MKH & 0x01))
 {
  vector = 0x0020;
  if (0 != (MKL & 0x80))
   irr_mask = INTFAD;
 }
 else if ((IRR & INTFSR) && 0 == (MKH & 0x02))
 {
  vector = 0x0028;
  if (0 != (MKH & 0x04))
   irr_mask = INTFSR;
 }
 else if ((IRR & INTFST) && 0 == (MKH & 0x04))
 {
  vector = 0x0028;
  if (0 != (MKH & 0x02))
   irr_mask = INTFST;
 }

 if (vector)
 {
  /* release halt on any non-masked interrupt even when IFF = 0 */
  cpu->halt = 0;
  /* global interrupt disable? */
  if (0 == IFF && !(IRR & INTFNMI))
   return;
  /* acknowledge external IRQ (no callback: the host sees the line level) */
  (void)irqline;
  SP--;
  upd7810_wm(cpu, SP, PSW);
  SP--;
  upd7810_wm(cpu, SP, PCH);
  SP--;
  upd7810_wm(cpu, SP, PCL);
  IFF = cpu->iff_pending = 0;
  IRR &= ~irr_mask;
  PSW &= ~(SK|L0|L1);
  PC = vector;
 }
}

/* ---- serial interface, output pins, and timers ---- */

static void upd7810_to_output_change(upd7810_t *cpu, int state)
{
 if ((SMH & 0x03) == 0x00 && state != TO)
  upd7810_update_sio(cpu, 1);
 TO = state;
 if (cpu->host.to_out)
  cpu->host.to_out(cpu->host.ctx, TO);
 if (cpu->mcc & 0x10)
  upd7810_wp(cpu, UPD7810_PORTC, cpu->pc_out);
}

static void upd7810_co0_output_change(upd7810_t *cpu)
{
 /* Output LV0 content to CO0 */
 CO0 = LV0;
 /* LV0 level inversion */
 if (EOM & 0x02)
  LV0 ^= 1;
 if (cpu->host.co0_out)
  cpu->host.co0_out(cpu->host.ctx, CO0);
 if (cpu->mcc & 0x40)
  upd7810_wp(cpu, UPD7810_PORTC, cpu->pc_out);
}

static void upd7810_co1_output_change(upd7810_t *cpu)
{
 /* Output LV1 content to CO1 */
 CO1 = LV1;
 /* LV1 level inversion */
 if (EOM & 0x20)
  LV1 ^= 1;
 if (cpu->host.co1_out)
  cpu->host.co1_out(cpu->host.ctx, CO1);
 if (cpu->mcc & 0x80)
  upd7810_wp(cpu, UPD7810_PORTC, cpu->pc_out);
}

static void upd7810_write_EOM(upd7810_t *cpu)
{
 switch (EOM & 0x0c)
 {
 case 0x04:  /* to reset LV0 */
  LV0 = 0;
  EOM &= 0xfb;
  break;
 case 0x08:  /* to set LV0 */
  LV0 = 1;
  EOM &= 0xf7;
  break;
 }
 /* output LV0 content */
 if (EOM & 0x01)
 {
  upd7810_co0_output_change(cpu);
  EOM &= 0xfe;
 }
 switch (EOM & 0xc0)
 {
 case 0x40:  /* to reset LV1 */
  LV1 = 0;
  EOM &= 0xbf;
  break;
 case 0x80:  /* to set LV1 */
  LV1 = 1;
  EOM &= 0x7f;
  break;
 }
 /* output LV1 content */
 if (EOM & 0x10)
 {
  upd7810_co1_output_change(cpu);
  EOM &= 0xef;
 }
}

static void upd7810_write_TXB(upd7810_t *cpu)
{
 cpu->txbuf = 1;
}

#define PAR7(n) ((((n)>>6)^((n)>>5)^((n)>>4)^((n)>>3)^((n)>>2)^((n)>>1)^((n)))&1)
#define PAR8(n) ((((n)>>7)^((n)>>6)^((n)>>5)^((n)>>4)^((n)>>3)^((n)>>2)^((n)>>1)^((n)))&1)

static void upd7810_sio_output(upd7810_t *cpu)
{
 /* shift out more bits? */
 if (cpu->txcnt > 0)
 {
  if (!(SML & 0x03) && (SMH & 0x20))
  {
   TXD = BIT(cpu->txs, 7);
   cpu->txs <<= 1;
  }
  else
  {
   TXD = cpu->txs & 1;
   cpu->txs >>= 1;
  }
  if (cpu->host.txd_out)
   cpu->host.txd_out(cpu->host.ctx, TXD);
  if (cpu->mcc & 0x01)
   upd7810_wp(cpu, UPD7810_PORTC, cpu->pc_out);
  cpu->txcnt--;
  if (0 == cpu->txcnt)
   IRR |= INTFST;      /* serial transfer completed */
 }
 else if (SMH & 0x04) /* send enable ? */
 {
  /* nothing written into the transmitter buffer? */
  if (0 == cpu->txbuf)
   return;
  cpu->txbuf = 0;
  if (SML & 0x03)      /* asynchronous mode? */
  {
   switch (SML & 0xfc)
   {
   case 0x48:
   case 0x68:
    cpu->txs = (TXB << 1) | (1 << 8);
    cpu->txcnt = 9;
    break;
   case 0x4c:
   case 0x6c:
    cpu->txs = (TXB << 1) | (1 << 9);
    cpu->txcnt = 10;
    break;
   case 0x58:
    cpu->txs = (TXB << 1) | (PAR7(TXB) << 8) | (1 << 9);
    cpu->txcnt = 10;
    break;
   case 0x5c:
    cpu->txs = (TXB << 1) | (PAR8(TXB) << 9) | (1 << 10);
    cpu->txcnt = 11;
    break;
   case 0x78:
    cpu->txs = (TXB << 1) | ((PAR7(TXB) ^ 1) << 8) | (1 << 9);
    cpu->txcnt = 10;
    break;
   case 0x7c:
    cpu->txs = (TXB << 1) | ((PAR8(TXB) ^ 1) << 9) | (1 << 10);
    cpu->txcnt = 11;
    break;
   case 0xc8:
   case 0xe8:
    cpu->txs = (TXB << 1) | (3 << 8);
    cpu->txcnt = 10;
    break;
   case 0xcc:
   case 0xec:
    cpu->txs = (TXB << 1) | (3 << 9);
    cpu->txcnt = 11;
    break;
   case 0xd8:
    cpu->txs = (TXB << 1) | (PAR7(TXB) << 8) | (3 << 9);
    cpu->txcnt = 11;
    break;
   case 0xdc:
    cpu->txs = (TXB << 1) | (PAR8(TXB) << 9) | (3 << 10);
    cpu->txcnt = 12;
    break;
   case 0xf8:
    cpu->txs = (TXB << 1) | ((PAR7(TXB) ^ 1) << 8) | (3 << 9);
    cpu->txcnt = 11;
    break;
   case 0xfc:
    cpu->txs = (TXB << 1) | ((PAR8(TXB) ^ 1) << 9) | (1 << 10);
    cpu->txcnt = 12;
    break;
   }
  }
  else
  {
   /* synchronous mode */
   cpu->txs = TXB;
   cpu->txcnt = 8;
  }
 }
}

/* Asynchronous receive framing, as MAME's upd7810_sio_input(). Sync mode shifts in RXD. */
static void upd7810_sio_input(upd7810_t *cpu)
{
 if (0 == cpu->rxcnt && (SMH & 0x48) == 0x48 && !(SML & 0x03))
  cpu->rxcnt = 8;

 /* sample next bit? */
 if (cpu->rxcnt > 0)
 {
  RXD = cpu->host.rxd_in ? (uint8_t)(cpu->host.rxd_in(cpu->host.ctx) & 1) : 1;
  if (!(SML & 0x03) && (SMH & 0x20))
   cpu->rxs = (cpu->rxs << 1) | RXD;
  else
   cpu->rxs = (cpu->rxs >> 1) | ((uint16_t)RXD << 15);
  cpu->rxcnt--;
  if (0 == cpu->rxcnt)
  {
   SMH &= ~0x40;
   IRR |= INTFSR;
   if (SML & 0x03)     /* asynchronous mode? */
   {
    uint16_t r = cpu->rxs;
    switch (SML & 0xfc)
    {
    case 0x48:
    case 0x68:
     r >>= 16 - 9;
     r |= ~0U << 9;
     RXB = (r >> 1) & 0x7f;
     if ((1 << 8) != (r & (1 | (1 << 8))))
      IRR |= INTER;   /* framing error */
     break;
    case 0x4c:
    case 0x6c:
     r >>= 16 - 10;
     r |= ~0U << 10;
     RXB = (r >> 1) & 0xff;
     if ((1 << 9) != (r & (1 | (1 << 9))))
      IRR |= INTER;
     break;
    case 0x58:
     r >>= 16 - 10;
     r |= ~0U << 10;
     RXB = (r >> 1) & 0x7f;
     if ((1 << 9) != (r & (1 | (1 << 9))))
      IRR |= INTER;
     if (PAR7(RXB) != ((r >> 8) & 1))
      IRR |= INTER;   /* parity error */
     break;
    case 0x5c:
     r >>= 16 - 11;
     r |= ~0U << 11;
     RXB = (r >> 1) & 0xff;
     if ((1 << 10) != (r & (1 | (1 << 10))))
      IRR |= INTER;
     if (PAR8(RXB) != ((r >> 9) & 1))
      IRR |= INTER;
     break;
    case 0x78:
     r >>= 16 - 10;
     r |= ~0U << 10;
     RXB = (r >> 1) & 0x7f;
     if ((1 << 9) != (r & (1 | (1 << 9))))
      IRR |= INTER;
     if (PAR7(RXB) != ((r >> 8) & 1))
      IRR |= INTER;
     break;
    case 0x7c:
     r >>= 16 - 11;
     r |= ~0U << 11;
     RXB = (r >> 1) & 0xff;
     if ((1 << 10) != (r & (1 | (1 << 10))))
      IRR |= INTER;
     if (PAR8(RXB) != ((r >> 9) & 1))
      IRR |= INTER;
     break;
    case 0xc8:
    case 0xe8:
     r >>= 16 - 10;
     r |= ~0U << 10;
     RXB = (r >> 1) & 0x7f;
     if ((3 << 9) != (r & (1 | (3 << 9))))
      IRR |= INTER;
     if (PAR7(RXB) != ((r >> 8) & 1))
      IRR |= INTER;
     break;
    case 0xcc:
    case 0xec:
     r >>= 16 - 11;
     r |= ~0U << 11;
     RXB = (r >> 1) & 0xff;
     if ((3 << 10) != (r & (1 | (3 << 10))))
      IRR |= INTER;
     if (PAR8(RXB) != ((r >> 9) & 1))
      IRR |= INTER;
     break;
    case 0xd8:
     r >>= 16 - 11;
     r |= ~0U << 11;
     RXB = (r >> 1) & 0x7f;
     if ((3 << 10) != (r & (1 | (3 << 10))))
      IRR |= INTER;
     if (PAR7(RXB) != ((r >> 8) & 1))
      IRR |= INTER;
     break;
    case 0xdc:
     r >>= 16 - 12;
     r |= ~0U << 12;
     RXB = (r >> 1) & 0xff;
     if ((3 << 11) != (r & (1 | (3 << 11))))
      IRR |= INTER;
     if (PAR8(RXB) != ((r >> 9) & 1))
      IRR |= INTER;
     break;
    case 0xf8:
     r >>= 16 - 11;
     r |= ~0U << 11;
     RXB = (r >> 1) & 0x7f;
     if ((3 << 10) != (r & (1 | (3 << 10))))
      IRR |= INTER;
     if (PAR7(RXB) != ((r >> 8) & 1))
      IRR |= INTER;
     break;
    case 0xfc:
     r >>= 16 - 12;
     r |= ~0U << 12;
     RXB = (r >> 1) & 0xff;
     if ((3 << 11) != (r & (1 | (3 << 11))))
      IRR |= INTER;
     if (PAR8(RXB) != ((r >> 9) & 1))
      IRR |= INTER;
     break;
    }
   }
   else if (SMH & 0x20)
   {
    RXB = cpu->rxs & 0xff;
   }
   else
   {
    RXB = cpu->rxs >> 8;
   }
  }
 }
 else if (SMH & 0x08) /* receive enable? */
 {
  if (SML & 0x03)     /* asynchronous mode? */
  {
   /* start bit check */
   RXD = cpu->host.rxd_in ? (uint8_t)(cpu->host.rxd_in(cpu->host.ctx) & 1) : 1;
   cpu->rxs = (cpu->rxs >> 1) | ((uint16_t)RXD << 15);
   if ((cpu->rxs & 0xc000) != 0x4000)
    return;
   switch (SML & 0xfc)
   {
   case 0x48:
   case 0x68:
    cpu->rxcnt = 9;
    break;
   case 0x4c:
   case 0x6c:
    cpu->rxcnt = 10;
    break;
   case 0x58:
    cpu->rxcnt = 10;
    break;
   case 0x5c:
    cpu->rxcnt = 11;
    break;
   case 0x78:
    cpu->rxcnt = 10;
    break;
   case 0x7c:
    cpu->rxcnt = 11;
    break;
   case 0xc8:
   case 0xe8:
    cpu->rxcnt = 10;
    break;
   case 0xcc:
   case 0xec:
    cpu->rxcnt = 11;
    break;
   case 0xd8:
    cpu->rxcnt = 11;
    break;
   case 0xdc:
    cpu->rxcnt = 12;
    break;
   case 0xf8:
    cpu->rxcnt = 11;
    break;
   case 0xfc:
    cpu->rxcnt = 12;
    break;
   }
   cpu->rxcnt--; /* the start bit has been received */
  }
 }
}

static void upd7810_update_sio(upd7810_t *cpu, int cycles)
{
 static const int divider[] = { 2, 384 / 3, 24 / 3, 2 };
 static const int prescale[] = { 1, 1, 16, 64 };
 const int interval = divider[SMH & 0x03] * prescale[SML & 0x03];

 OVCS += cycles;
 while (OVCS >= interval / 2)
 {
  OVCS -= (interval / 2);
  if (0 == (EDGES ^= 1))
   upd7810_sio_input(cpu); /* rising edge */
  else
   upd7810_sio_output(cpu); /* falling edge */
 }
}

static void upd7810_etimer_count(upd7810_t *cpu)
{
 ECNT++;
 if (ETM0 == ECNT)
  IRR |= INTFE0;
 if (ETM1 == ECNT)
  IRR |= INTFE1;
 if (((0x00 == (ETMM & 0x30)) && (ETM0 == ECNT)) ||
     ((0x20 == (ETMM & 0x30)) && (ETM0 == ECNT)) ||
     ((0x30 == (ETMM & 0x30)) && (ETM0 == ECNT || ETM1 == ECNT)))
 {
  upd7810_co0_output_change(cpu);
 }
 if (((0x00 == (ETMM & 0xc0)) && (ETM1 == ECNT)) ||
     ((0x80 == (ETMM & 0xc0)) && (ETM1 == ECNT)) ||
     ((0xc0 == (ETMM & 0xc0)) && (ETM0 == ECNT || ETM1 == ECNT)))
 {
  upd7810_co1_output_change(cpu);
 }
 switch (ETMM & 0x0c)
 {
 case 0x00:              /* clear ECNT */
  break;
 case 0x04:              /* free running */
  if (0 == ECNT)
   ITF |= INTOV;
  break;
 case 0x08:              /* reset at falling edge of CI or TO */
  break;
 case 0x0c:              /* reset if ECNT == ETM1 */
  if (ETM1 == ECNT)
   ECNT = 0;
  break;
 }
}

static void upd7810_handle_timer0(upd7810_t *cpu, int cycles, int clkdiv)
{
 OVC0 += cycles;
 while (OVC0 >= clkdiv)
 {
  OVC0 -= clkdiv;
  CNT0++;
  if (CNT0 == TM0)
  {
   CNT0 = 0;
   IRR |= INTFT0;
   if (0x00 == (TMM & 0x03))
    upd7810_to_output_change(cpu, TO ^ 1);
   if ((TMM & 0xe0) == 0x60)
   {
    CNT1++;
    if (CNT1 == TM1)
    {
     CNT1 = 0;
     IRR |= INTFT1;
     if (0x01 == (TMM & 0x03))
      upd7810_to_output_change(cpu, TO ^ 1);
    }
   }
  }
 }
}

static void upd7810_handle_timer1(upd7810_t *cpu, int cycles, int clkdiv)
{
 OVC1 += cycles;
 while (OVC1 >= clkdiv)
 {
  OVC1 -= clkdiv;
  CNT1++;
  if (CNT1 == TM1)
  {
   CNT1 = 0;
   IRR |= INTFT1;
   if (0x01 == (TMM & 0x03))
    upd7810_to_output_change(cpu, TO ^ 1);
  }
 }
}

static void upd7810_handle_timers(upd7810_t *cpu, int cycles)
{
 if (TMM & 0x10)         /* timer 0 upcounter reset? */
  CNT0 = 0;
 else
 {
  switch (TMM & 0x0c)    /* timer 0 clock source */
  {
  case 0x00:  /* clock divided by 12 (machine cycles divided by 4) */
   upd7810_handle_timer0(cpu, cycles, 4);
   break;
  case 0x04:  /* clock divided by 384 (machine cycles divided by 128) */
   upd7810_handle_timer0(cpu, cycles, 128);
   break;
  default:    /* external TI, or disabled */
   break;
  }
 }

 /**** TIMER 1 ****/
 if (TMM & 0x80)         /* timer 1 upcounter reset? */
  CNT1 = 0;
 else
 {
  switch (TMM & 0x60)    /* timer 1 clock source */
  {
  case 0x00:
   upd7810_handle_timer1(cpu, cycles, 4);
   break;
  case 0x20:
   upd7810_handle_timer1(cpu, cycles, 128);
   break;
  default:
   break;
  }
 }

 /**** TIMER F/F: clock divided by 3 ****/
 if (0x02 == (TMM & 0x03))
 {
  OVCF += cycles;
  while (OVCF >= 1)
  {
   upd7810_to_output_change(cpu, TO ^ 1);
   OVCF -= 1;
  }
 }

 /**** ETIMER ****/
 /* ECNT clear */
 if (0x00 == (ETMM & 0x0c))
  ECNT = 0;
 else if (0x00 == (ETMM & 0x03) || (0x01 == (ETMM & 0x03) && CI))
 {
  OVCE += cycles;
  /* clock divided by 12 */
  while (OVCE >= 12/3)
  {
   OVCE -= 12/3;
   upd7810_etimer_count(cpu);
  }
 }

 /**** SIO (internal clock only) ****/
 if (((SMH & 0x03) == 0x01) || ((SMH & 0x03) == 0x02))
  upd7810_update_sio(cpu, cycles);

 /**** ADC ****/
 cpu->adcnt += cycles;
 if (PANM != ANM)
 {
  /* reset A/D converter */
  cpu->adcnt = 0;
  if (ANM & 0x10)
   cpu->adtot = 144;
  else
   cpu->adtot = 192;
  cpu->adout = 0;
  cpu->shdone = 0;
  if (ANM & 0x01)
  {
   /* select mode */
   cpu->adin = (ANM >> 1) & 0x07;
  }
  else
  {
   /* scan mode */
   cpu->adin = 0;
   cpu->adrange = (ANM >> 1) & 0x04;
  }
 }
 PANM = ANM;

 if (ANM & 0x01)
 {
  /* select mode */
  if (cpu->shdone == 0)
  {
   cpu->tmpcr = cpu->host.an_in ? cpu->host.an_in(cpu->host.ctx, cpu->adin) : 0xff;
   cpu->shdone = 1;
  }
  if (cpu->adcnt > cpu->adtot)
  {
   cpu->adcnt -= cpu->adtot;
   CR[cpu->adout] = cpu->tmpcr;
   cpu->adout = (cpu->adout + 1) & 0x03;
   if (cpu->adout == 0)
    IRR |= INTFAD;
   cpu->shdone = 0;
  }
 }
 else
 {
  /* scan mode */
  if (cpu->shdone == 0)
  {
   cpu->tmpcr = cpu->host.an_in ? cpu->host.an_in(cpu->host.ctx, cpu->adin | cpu->adrange) : 0xff;
   cpu->shdone = 1;
  }
  if (cpu->adcnt > cpu->adtot)
  {
   cpu->adcnt -= cpu->adtot;
   CR[cpu->adout] = cpu->tmpcr;
   cpu->adin  = (cpu->adin  + 1) & 0x03;
   cpu->adout = (cpu->adout + 1) & 0x03;
   if (cpu->adout == 0)
    IRR |= INTFAD;
   cpu->shdone = 0;
  }
 }
}

static void upd7810_write_smh(upd7810_t *cpu, uint8_t data)
{
 if (!BIT(SMH, 2) && BIT(data, 2))
  IRR |= INTFST;
 SMH = data;
}

/* ---- opcode functions and tables (generated from MAME) ---- */

#include "upd7810_ops.inc"
#include "upd7810_tables.inc"

/* ---- public API ---- */

void upd7810_reset(upd7810_t *cpu)
{
 cpu->ppc.d = 0;
 cpu->pc.d = 0;
 cpu->sp.d = 0;
 cpu->op = 0;
 cpu->op2 = 0;
 cpu->iff = 0;
 cpu->iff_pending = 0;
 cpu->psw = 0;
 cpu->ea.d = 0;
 cpu->va.d = 0;
 cpu->bc.d = 0;
 cpu->de.d = 0;
 cpu->hl.d = 0;
 cpu->ea2.d = 0;
 cpu->va2.d = 0;
 cpu->bc2.d = 0;
 cpu->de2.d = 0;
 cpu->hl2.d = 0;
 cpu->cnt.d = 0;
 cpu->tm.d = 0;
 cpu->ecnt.d = 0;
 cpu->etm.d = 0;
 MA = 0xff;
 MB = 0xff;
 MCC = 0;
 MC = 0xff;
 MM &= 8;
 MF = 0xff;
 cpu->mt = 0;
 TMM = 0xff;
 ETMM = 0xff;
 cpu->eom = 0;
 cpu->sml = 0;
 cpu->smh = 0;
 PANM = 0xff;
 cpu->anm = 0;
 MKL = 0xff;
 MKH = 0xff;
 cpu->zcm = 0;
 cpu->pa_in = 0;
 cpu->pb_in = 0;
 cpu->pc_in = 0;
 cpu->pd_in = 0;
 cpu->pf_in = 0;
 cpu->pa_out = 0;
 cpu->pb_out = 0;
 cpu->pc_out = 0;
 cpu->pd_out = 0;
 cpu->pf_out = 0;
 cpu->cr[0] = 0;
 cpu->cr[1] = 0;
 cpu->cr[2] = 0;
 cpu->cr[3] = 0;
 cpu->txb = 0;
 cpu->rxb = 0;
 cpu->txd = 0;
 cpu->rxd = 0;
 cpu->sck = 0;
 cpu->ti = 0;
 cpu->to = 0;
 cpu->lv0 = 0;
 cpu->lv1 = 0;
 cpu->co0 = 0;
 cpu->co1 = 0;
 cpu->irr = 0;
 cpu->itf = 0;
 cpu->nmi = 0;
 cpu->int1 = 0;
 cpu->int2 = 1; /* physical (inverted) INT2 line state */
 cpu->halt = 0;
 cpu->txs = 0;
 cpu->rxs = 0xffff;
 cpu->txcnt = 0;
 cpu->rxcnt = 0;
 cpu->txbuf = 0;
 cpu->ovc0 = 0;
 cpu->ovc1 = 0;
 cpu->ovce = 0;
 cpu->ovcf = 0;
 cpu->ovcs = 0;
 cpu->edges = 0;
 cpu->adcnt = 0;
 cpu->adtot = 0;
 cpu->tmpcr = 0;
 cpu->shdone = 0;
 cpu->adout = 0;
 cpu->adin = 0;
 cpu->adrange = 0;
}

void upd7810_init(upd7810_t *cpu, const upd7810_host_t *host)
{
 memset(cpu, 0, sizeof(*cpu));
 cpu->host = *host;
 cpu->opXX = upd7810_opXX;
 cpu->op48 = upd7810_op48;
 cpu->op4C = upd7810_op4C;
 cpu->op4D = upd7810_op4D;
 cpu->op60 = upd7810_op60;
 cpu->op64 = upd7810_op64;
 cpu->op70 = upd7810_op70;
 cpu->op74 = upd7810_op74;
 /* device_start(): MM = 8 and the internal RAM view on */
 cpu->mm = 8;
 cpu->ram_view = 1;
 upd7810_reset(cpu);
}

void upd7810_set_input(upd7810_t *cpu, int line, int state)
{
 switch (line)
 {
 case UPD7810_LINE_NMI:
  /* NMI is falling edge sensitive */
  if (cpu->nmi == 0 && state)
   IRR |= INTFNMI;
  cpu->nmi = state;
  break;
 case UPD7810_LINE_INTF1:
  /* INT1 is rising edge sensitive */
  if (cpu->int1 == 0 && state)
   IRR |= INTF1;
  cpu->int1 = state;
  break;
 case UPD7810_LINE_INTF2:
  /* INT2 is falling edge sensitive; cpu->int2 holds the physical (inverted) state */
  if (cpu->int2 && state)
   IRR |= INTF2;
  cpu->int2 = !state;
  break;
 default:
  break;
 }
 /* resetting interrupt requests is done with the SKIT/SKNIT opcodes only */
}

uint8_t upd7810_read_mem(upd7810_t *cpu, uint16_t addr)
{
 return upd7810_rm(cpu, addr);
}

int upd7810_execute(upd7810_t *cpu, int cycles)
{
 int cc = 0;
 int start = cycles;

 cpu->icount = cycles;
 do
 {
  if (cpu->halt)
  {
   /* keep running the peripherals until an interrupt is pending */
   cpu->icount--;
   upd7810_handle_timers(cpu, 1);
   upd7810_take_irq(cpu);
   continue;
  }

  PPC = PC;
  RDOP(OP);

  /* clear L0 and/or L1 flags for all opcodes except L0 for "MVI L,xx" or "LXI H,xxxx" and L1 for "MVI A,xx" */
  PSW &= ~cpu->opXX[OP].mask_l0_l1;

  /* skip flag set and not SOFTI opcode? */
  if ((PSW & SK) && (OP != 0x72))
  {
   if (cpu->opXX[OP].cycles)
   {
    cc = cpu->opXX[OP].cycles_skip;
    PC += cpu->opXX[OP].oplen - 1;
   }
   else
   {
    RDOP(OP2);
    switch (OP)
    {
    case 0x48:
     cc = cpu->op48[OP2].cycles_skip;
     PC += cpu->op48[OP2].oplen - 2;
     break;
    case 0x4c:
     cc = cpu->op4C[OP2].cycles_skip;
     PC += cpu->op4C[OP2].oplen - 2;
     break;
    case 0x4d:
     cc = cpu->op4D[OP2].cycles_skip;
     PC += cpu->op4D[OP2].oplen - 2;
     break;
    case 0x60:
     cc = cpu->op60[OP2].cycles_skip;
     PC += cpu->op60[OP2].oplen - 2;
     break;
    case 0x64:
     cc = cpu->op64[OP2].cycles_skip;
     PC += cpu->op64[OP2].oplen - 2;
     break;
    case 0x70:
     cc = cpu->op70[OP2].cycles_skip;
     PC += cpu->op70[OP2].oplen - 2;
     break;
    case 0x74:
     cc = cpu->op74[OP2].cycles_skip;
     PC += cpu->op74[OP2].oplen - 2;
     break;
    default:
     /* not a prefix: the table is inconsistent; charge one cycle */
     cc = 1;
     break;
    }
   }
   PSW &= ~SK;
   upd7810_handle_timers(cpu, cc);
  }
  else
  {
   cc = cpu->opXX[OP].cycles;
   upd7810_handle_timers(cpu, cc);
   cpu->opXX[OP].fn(cpu);
  }

  cpu->icount -= cc;
  upd7810_take_irq(cpu);
  cpu->iff = cpu->iff_pending;
 } while (cpu->icount > 0);

 return start - cpu->icount;
}
