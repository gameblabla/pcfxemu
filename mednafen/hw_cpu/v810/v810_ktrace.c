/* V810 cycle trace for offline replay: see v810_ktrace.h. Profiler builds only. */
#ifdef V810_PROFILE
#include "../../pcfx/pcfx_env.h"
#include "mednafen/mednafen-types.h"
#include "v810_cpu.h"
#include "v810_ktrace.h"
#include "v810_profile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- file format (little-endian; tools/v810sim/v810sim.c reads it) ----
 * header: "V8KT", u32 version, u32 header bytes, then the fields of kt_hdr_t below.
 * records, each starting with its type byte:
 *   1 instruction (24 bytes, v2): type, op (the emulator's opcode index: o6 << 1 | bit, 0xFF the interrupt entry), nmem (memory
 *     records that follow), fl (bit 0: cache on), u32 pc, u32 cycles charged, u16 fetch clk (cache miss / hit wait), u16 cache-off
 *     fetch clk, u16 flag-stall clk, u16 4n+2 branch-target clk, u16 load-address wait clk, i8 base register that wait read
 *     (-1 none), i8 register the instruction wrote (-1 none)
 *   2 memory access (28 bytes): type, kind (KT_* | KT_F_*), size, 0, u32 address, u16 clk from the instruction's start,
 *     u16 cost (the CPU's clock across the access), u16 wait, u16 start, u16 len, u16 drain, u8 hold, u8 drainw, u8 ldw,
 *     u8 turn, u8 stq, u8 pen  (v810kt_side_t); kind 7 (KT_CACHEOP) is a CHCW cache clear instead: size 1, address = first entry,
 *     len = entries
 *   3 field end (8 bytes): type, 0, 0, 0, u32 field number */
#define KT_VERSION 2
typedef struct
{
	char magic[4]; uint32_t version, hdr_bytes;
	int32_t kpar[4];      /* KING: I/O write cycle, read cycle, system wait states, write issue clk */
	int32_t ppar[4];      /* core.c: IODrain, LdWin, LdAdj, LdDrain */
	int32_t vpar[8];      /* CPU: refill, cache-off seq / data / io / branch, irq pre / post, rom wait */
	int32_t krel[4];      /* KING bus state at the first instruction, relative to it: prev-until, busy-until, KRAM busy, write issued */
	uint32_t ram_lpa, unc_word; int32_t bus_data, bt2;
	uint32_t from_field, fields, rsv[2];
	uint32_t tag[128];
	uint8_t valid[128][2];
	/* since 2026-12-13 (header 1328 bytes, was 1300): the cache-off prefetch queue at the first instruction, times relative to it */
	uint32_t uq_addr; int32_t uq_len, uq_busfree, uq_ts[4];
	/* since 2026-12-29 (1344 bytes): the last posted write's end and the last DRAM cycle, relative; the taken-branch clk's state and size */
	int32_t ram_rel[2], busy[2];
} kt_hdr_t;

#pragma pack(push, 1)
typedef struct { uint8_t type, op, nmem, fl; uint32_t pc, cyc; uint16_t ic, unc, flag, bt2, agen; int8_t areg, wreg; } kt_ins_t;
typedef struct { uint8_t type, kind, size, z; uint32_t addr; uint16_t off, cost, wait, start, len, drain; uint8_t hold, drainw, ldw, turn, stq, pen; } kt_mem_t;
typedef struct { uint8_t type, z[3]; uint32_t field; } kt_fld_t;
#pragma pack(pop)

int v810kt_on;
v810kt_side_t v810kt_side;
uint32_t v810kt_ic, v810kt_unc, v810kt_flag, v810kt_bt2, v810kt_agen;
int v810kt_areg = -1, v810kt_wreg = -1;

static FILE *kt_f;
static int kt_init, kt_want, kt_hdr_done, kt_have, kt_file_on;
static uint32_t kt_from, kt_fields, kt_field;
static uint32_t kt_pc; static int32_t kt_ts; static int kt_cache;
#define KT_MAXMEM 32
static kt_mem_t kt_mem[KT_MAXMEM]; static unsigned kt_nmem;
static unsigned long long kt_ninsn, kt_nmem_total, kt_mem_dropped;

static void kt_setup(void)
{
	const char *o = pcfx_env.ktrace_out;
	kt_init = 1;
	if(!o || !*o) return;
	kt_f = fopen(o, "wb");
	if(!kt_f) { fprintf(stderr, "V810_KTRACE_OUT: cannot open %s\n", o); return; }
	setvbuf(kt_f, NULL, _IOFBF, 1 << 20);
	kt_from = pcfx_env.ktrace_from;
	kt_fields = pcfx_env.ktrace_fields;
	kt_want = 1;
	if(kt_from == 0) v810kt_on = kt_file_on = 1;
}

static void kt_header(int32_t ts)
{
	kt_hdr_t h;
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, "V8KT", 4); h.version = KT_VERSION; h.hdr_bytes = sizeof(h);
	KING_KTState(ts, h.krel, h.kpar);
	PCFX_KTParams(h.ppar);
	V810_KTParams(h.vpar);
	h.ram_lpa = PCFX_KTRamLPA();
	PCFX_KTBusHold(ts, h.rsv);
	V810_KTUncQueue(ts, &h.uq_addr, &h.uq_len, &h.uq_busfree, h.uq_ts);   /* rsv[0] hold phase at the first instruction, rsv[1] hold parameters (0: none recorded) */
	PCFX_KTRamTimes(ts, h.ram_rel); V810_KTBusy(h.busy);
	V810_KTSnapshot(h.tag, h.valid, &h.unc_word, &h.bus_data, &h.bt2);
	h.from_field = kt_from; h.fields = kt_fields;
	fwrite(&h, sizeof(h), 1, kt_f);
	kt_hdr_done = 1;
}

static void kt_close(void)
{
	if(!kt_f) return;
	fclose(kt_f); kt_f = NULL;
	kt_file_on = 0;
	fprintf(stderr, "V810_KTRACE: %llu instructions, %llu memory records (%llu dropped), fields %u..%u\n",
		kt_ninsn, kt_nmem_total, kt_mem_dropped, kt_from, kt_from + kt_fields - 1);
}

static inline uint16_t c16(uint32_t v) { return v > 0xFFFF ? 0xFFFF : (uint16_t)v; }
static inline uint8_t c8(uint32_t v) { return v > 0xFF ? 0xFF : (uint8_t)v; }
static inline int8_t cr(int v) { return (int8_t)(v < -1 || v > 127 ? -1 : v); }

/* ---- counters ---- */
static v810kt_count_t *kc;
static int kc_on, kc_have /* the instruction in flight began while counting */, kc_busy, kc_fit_busy, kc_prev;
static uint32_t kc_from, kc_to, kc_fields;

int v810kt_count_start(uint32_t from, uint32_t to)
{
	kc = (v810kt_count_t *)calloc(V810KT_SLOTS, sizeof(*kc));
	if(!kc) return 0;
	kc_from = from; kc_to = to; kc_fields = 0;
	if(from == 0) v810kt_on = kc_on = 1;
	return 1;
}
const v810kt_count_t *v810kt_counts(void) { return kc; }
uint32_t v810kt_count_fields(void) { return kc_fields; }

/* what v810sim.c's replay() adds up, from the same fields; next_pc tells whether a branch was taken */
static void kc_add(uint32_t next_pc, uint32_t cyc)
{
	v810kt_count_t *c = &kc[kt_pc < 0x200000u ? kt_pc >> 1 : V810KT_SLOTS - 1];
	const int op = (int)(v810p_prev_op & 0xFF), irq = op == 0xFF, o6 = irq ? -1 : op >> 1;
	const int load = o6 == 0x30 || o6 == 0x31 || o6 == 0x33;
	c->count++; c->cycles += cyc; c->fetch += v810kt_ic + v810kt_unc + v810kt_bt2; c->flag += v810kt_flag; c->agen += v810kt_agen;
	if(load && !(kc_prev == 0x30 || kc_prev == 0x31 || kc_prev == 0x33 || (kc_prev >= 0x08 && kc_prev <= 0x0B))) c->ld_solo++;
	kc_prev = o6;
	if(o6 == 0x08 || o6 == 0x0A) c->mul += cyc;
	if(!irq && ((o6 >= 0x20 && o6 <= 0x27) || o6 == 0x06 || o6 == 0x2A || o6 == 0x2B))
	{
		if(next_pc != kt_pc + (o6 >= 0x28 ? 4u : 2u)) { if(kc_busy && kt_cache) c->br_busy += (uint32_t)kc_fit_busy; kc_busy = 0; }
	}
	else if(o6 >= 0x30 ? o6 != 0x32 && o6 != 0x36 && o6 != 0x3A && o6 != 0x3E : o6 == 0x08 || o6 == 0x0A) kc_busy = 1;
	for(unsigned i = 0; i < kt_nmem; i++)
	{
		const kt_mem_t *m = &kt_mem[i];
		switch(m->kind & 15)
		{
		 case KT_RAMR: c->ld_wait += m->ldw; c->dram_pen += m->pen; c->dram_queue += m->turn; break;
		 case KT_RAMW: c->dram_queue += m->stq; break;
		 case KT_KBUSW: c->kbus_wait += m->wait; c->kbus_writes++; break;
		 case KT_KRAMW: c->kram_stall += m->wait; c->kram_writes++; break;
		 case KT_KBUSR: c->kbus_wait += m->drainw + m->wait; break;
		 case KT_OTHR: c->kbus_wait += m->drainw; break;
		 default: break;
		}
	}
}

void v810kt_instr(uint32_t pc, int32_t ts, int cache_on)
{
	if(kt_file_on && !kt_hdr_done) kt_header(ts);
	if(kc_have) kc_add(pc, (uint32_t)(ts - kt_ts));
	else if(kc_on) { int32_t b[2]; V810_KTBusy(b); kc_busy = b[0]; kc_fit_busy = b[1]; kc_prev = -1; }
	if(kt_file_on && kt_have)
	{
		kt_ins_t r;
		r.type = 1; r.op = (uint8_t)v810p_prev_op; r.nmem = (uint8_t)kt_nmem; r.fl = (uint8_t)(kt_cache ? 1 : 0);
		r.pc = kt_pc; r.cyc = (uint32_t)(ts - kt_ts);
		r.ic = c16(v810kt_ic); r.unc = c16(v810kt_unc); r.flag = c16(v810kt_flag); r.bt2 = c16(v810kt_bt2);
		r.agen = c16(v810kt_agen); r.areg = cr(v810kt_areg); r.wreg = cr(v810kt_wreg);
		fwrite(&r, sizeof(r), 1, kt_f);
		if(kt_nmem) fwrite(kt_mem, sizeof(kt_mem_t), kt_nmem, kt_f);
		kt_ninsn++; kt_nmem_total += kt_nmem;
	}
	v810kt_ic = v810kt_unc = v810kt_flag = v810kt_bt2 = v810kt_agen = 0;
	v810kt_areg = v810kt_wreg = -1;
	kt_nmem = 0;
	kt_pc = pc; kt_ts = ts; kt_cache = cache_on; kt_have = kt_file_on; kc_have = kc_on;
}

void v810kt_rebase(int32_t delta)
{
	kt_ts -= delta;
}

void v810kt_field_end(void)
{
	if(!kt_init) kt_setup();
	if(!kt_want && !kc) return;
	kt_field++;
	if(kc)
	{
		if(kc_on) kc_fields++;
		kc_on = kt_field >= kc_from && kt_field <= kc_to;
		if(!kc_on) kc_have = 0;
	}
	if(kt_file_on)
	{
		kt_fld_t r; memset(&r, 0, sizeof(r)); r.type = 3; r.field = kt_field - 1;
		fwrite(&r, sizeof(r), 1, kt_f);
		if(kt_field >= kt_from + kt_fields) kt_close();
	}
	else if(kt_f && kt_field == kt_from)
		kt_file_on = 1;
	v810kt_on = kt_file_on || kc_on;
}

/* a CHCW cache operation, as a memory record of kind KT_CACHEOP: addr = first entry, len = entries (op 1, clear) */
void v810kt_cache_op(int op, uint32_t start, uint32_t count)
{
	kt_mem_t m;
	if(kt_nmem >= KT_MAXMEM) { kt_mem_dropped++; return; }
	memset(&m, 0, sizeof(m));
	m.type = 2; m.kind = KT_CACHEOP; m.size = (uint8_t)op; m.addr = start; m.len = c16(count);
	kt_mem[kt_nmem++] = m;
}

/* ---- memory handler wrappers: every data access of the CPU (instruction fetches are counted in v810kt_ic / _unc) ---- */
extern int v810_ifetch_flag;
typedef uint8 MDFN_FASTCALL (*r8_t)(v810_timestamp_t *, uint32);
typedef uint16 MDFN_FASTCALL (*r16_t)(v810_timestamp_t *, uint32);
typedef uint32 MDFN_FASTCALL (*r32_t)(v810_timestamp_t *, uint32);
typedef void MDFN_FASTCALL (*w8_t)(v810_timestamp_t *, uint32, uint8);
typedef void MDFN_FASTCALL (*w16_t)(v810_timestamp_t *, uint32, uint16);
typedef void MDFN_FASTCALL (*w32_t)(v810_timestamp_t *, uint32, uint32);
static r8_t o_mr8, o_ir8; static r16_t o_mr16, o_ir16; static r32_t o_mr32, o_ir32;
static w8_t o_mw8, o_iw8; static w16_t o_mw16, o_iw16; static w32_t o_mw32, o_iw32;

/* io: 0 memory space, 1 port space (in / out) */
static void kt_access(int write, int io, uint32 A, unsigned size, int32_t t0, int32_t t1)
{
	const v810kt_side_t *s = &v810kt_side;
	kt_mem_t m;
	unsigned kind;
	if(kt_nmem >= KT_MAXMEM) { kt_mem_dropped++; return; }
	if(s->kind) kind = s->kind;
	else if(!io && A <= 0x00FFFFFF) kind = write ? KT_RAMW : KT_RAMR;
	else kind = write ? KT_OTHW : KT_OTHR;
	kind |= s->flags;
	memset(&m, 0, sizeof(m));
	m.type = 2; m.kind = (uint8_t)kind; m.size = (uint8_t)size; m.addr = A;
	m.off = c16((uint32_t)(t0 - kt_ts)); m.cost = c16((uint32_t)(t1 - t0));
	m.wait = c16(s->wait); m.start = c16(s->start); m.len = c16(s->len); m.drain = c16(s->drain);
	m.hold = c8(s->hold); m.drainw = c8(s->drainw); m.ldw = c8(s->ldw); m.turn = c8(s->turn); m.stq = c8(s->stq); m.pen = c8(s->pen);
	kt_mem[kt_nmem++] = m;
}

#define KT_RD(name, T, orig, io, size) \
static T MDFN_FASTCALL name(v810_timestamp_t *ts, uint32 A) \
{ \
	if(!v810kt_on || v810_ifetch_flag) return orig(ts, A); \
	const int32_t t0 = *ts; T v; \
	memset(&v810kt_side, 0, sizeof(v810kt_side)); \
	v = orig(ts, A); \
	kt_access(0, io, A, size, t0, *ts); \
	return v; \
}
#define KT_WR(name, T, orig, io, size) \
static void MDFN_FASTCALL name(v810_timestamp_t *ts, uint32 A, T V) \
{ \
	if(!v810kt_on || v810_ifetch_flag) { orig(ts, A, V); return; } \
	const int32_t t0 = *ts; \
	memset(&v810kt_side, 0, sizeof(v810kt_side)); \
	orig(ts, A, V); \
	kt_access(1, io, A, size, t0, *ts); \
}
KT_RD(w_mr8, uint8, o_mr8, 0, 1)  KT_RD(w_mr16, uint16, o_mr16, 0, 2)  KT_RD(w_mr32, uint32, o_mr32, 0, 4)
KT_RD(w_ir8, uint8, o_ir8, 1, 1)  KT_RD(w_ir16, uint16, o_ir16, 1, 2)  KT_RD(w_ir32, uint32, o_ir32, 1, 4)
KT_WR(w_mw8, uint8, o_mw8, 0, 1)  KT_WR(w_mw16, uint16, o_mw16, 0, 2)  KT_WR(w_mw32, uint32, o_mw32, 0, 4)
KT_WR(w_iw8, uint8, o_iw8, 1, 1)  KT_WR(w_iw16, uint16, o_iw16, 1, 2)  KT_WR(w_iw32, uint32, o_iw32, 1, 4)

void v810kt_wrap(int which, void *p8, void *p16, void *p32)
{
	if(!kt_init) kt_setup();
	if(!kt_f && !kc) return;
#define WRAP(o, w, p, T) { T *pp = (T *)(p); if(*pp) { o = *pp; *pp = w; } }
	switch(which)
	{
	 case 0: WRAP(o_mr8, w_mr8, p8, r8_t) WRAP(o_mr16, w_mr16, p16, r16_t) WRAP(o_mr32, w_mr32, p32, r32_t) break;
	 case 1: WRAP(o_mw8, w_mw8, p8, w8_t) WRAP(o_mw16, w_mw16, p16, w16_t) WRAP(o_mw32, w_mw32, p32, w32_t) break;
	 case 2: WRAP(o_ir8, w_ir8, p8, r8_t) WRAP(o_ir16, w_ir16, p16, r16_t) WRAP(o_ir32, w_ir32, p32, r32_t) break;
	 case 3: WRAP(o_iw8, w_iw8, p8, w8_t) WRAP(o_iw16, w_iw16, p16, w16_t) WRAP(o_iw32, w_iw32, p32, w32_t) break;
	}
#undef WRAP
}

static void kt_atexit(void) __attribute__((destructor));
static void kt_atexit(void) { kt_close(); }
#endif
