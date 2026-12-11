#include "pcfx_interlace.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

const char *pcfx_interlace_mode_name(PCFXInterlaceMode mode)
{
    switch(mode) {
        case PCFX_INTERLACE_BOB: return "bob (latest field)";
        case PCFX_INTERLACE_RAW: return "raw interlace (alternating scanlines)";
        case PCFX_INTERLACE_ADAPTIVE: return "motion-adaptive (field-matched)";
        case PCFX_INTERLACE_PAIR_LOCK: return "pair-locked weave";
        case PCFX_INTERLACE_EDI: return "motion-adaptive edge-directed (field-matched)";
        default: return "weave (both fields)";
    }
}

int pcfx_interlace_init(PCFXInterlaceState *s, size_t pitch, unsigned h)
{
    size_t n;
    if(!s || !pitch || !h || (h & 1u) || pitch > SIZE_MAX / h) return 0;
    memset(s, 0, sizeof(*s));
    n = pitch * h;
    s->previous[0] = malloc(n);
    s->previous[1] = malloc(n);
    s->pair_pending = calloc(1,n);
    s->pair_complete = calloc(1,n);
    s->older[0] = malloc(n);
    s->older[1] = malloc(n);
    /* EDI scratch: 12 unpacked, edge-padded rows of up to pitch/2 pixels
       (RGB565 worst case), 4 samples each, plus two motion rows. */
    s->edi_rows = malloc(((pitch / 2u + 32u) * 4u * 12u + (pitch / 2u) * 2u) * sizeof(int16_t));
    /* Field-match tiles: at least 16 samples wide (RGB565 worst case), 8 rows. */
    s->match_cols = (unsigned)((pitch / 2u) / 16u + 1u);
    s->match_rows = h / 8u + 1u;
    s->match_map = malloc((size_t)s->match_cols * s->match_rows);
    if(!s->previous[0] || !s->previous[1] || !s->pair_pending || !s->pair_complete ||
       !s->older[0] || !s->older[1] || !s->edi_rows || !s->match_map) {
        pcfx_interlace_destroy(s);
        return 0;
    }
    s->pitch_bytes = pitch;
    s->height = h;
    return 1;
}

void pcfx_interlace_reset(PCFXInterlaceState *s)
{
    if(s) { s->seen_mask = 0; s->older_mask = 0; s->pair_mask = 0; s->pair_valid = 0; }
}

void pcfx_interlace_destroy(PCFXInterlaceState *s)
{
    if(!s) return;
    free(s->previous[0]);
    free(s->previous[1]);
    free(s->pair_pending);
    free(s->pair_complete);
    free(s->older[0]);
    free(s->older[1]);
    free(s->edi_rows);
    free(s->match_map);
    memset(s, 0, sizeof(*s));
}

void pcfx_bob_field(void *dst, const void *src, size_t pitch,
                    unsigned h, int row)
{
    const uint8_t *s = src;
    uint8_t *d = dst;
    const unsigned parity = row ? 1u : 0u;
    if(!s || !d || !pitch || h < 2u || (h & 1u)) return;
    /* A field line belongs half-way between the other field's lines. Both fields are repeated
       downwards, so each keeps its own height: the even-row field covers rows 2k and 2k + 1,
       the odd-row field 2k + 1 and 2k + 2. (Repeating one field up and the other down put both
       on the same pairs of rows, and 480i pictures, drawn half a line apart, jumped by half a
       line every field.) */
    for(unsigned y = 0; y < h; ++y) {
        unsigned source = (y & 1u) == parity ? y : (y ? y - 1u : 1u);
        memcpy(d + (size_t)y*pitch, s + (size_t)source*pitch, pitch);
    }
}

/* ---- Field matching ----
   The PC-FX shows many pictures that are not field-rendered: a game draws one
   240-line picture and the console scans it out in both fields (HuC6273 3D,
   KING/VDC layers updated once per frame), and the picture may change on
   either field.  Such a picture is complete once both fields carry it, and
   the right output is a weave of two fields of the SAME picture, never an
   interpolation.  Judging motion only by same-parity differences (as YADIF
   does) takes the field where a new picture has reached one parity but not
   yet the other for motion: those areas went soft (EDI) or half-resolution
   (bob) for one field on every picture change, and N-nyuu's moving 3D
   figures shimmered.

   The newest field N (rows `parity`), the field before it B (the other rows,
   already in the framebuffer) and the field before B with N's parity, P
   (history), give two candidate pairs, as field-matching IVTC does:
     next pair (N + B): the framebuffer as it is;
     prev pair (B + P): the picture as it was one field ago.
   One pair is chosen for the whole output, so a picture is never assembled
   from two moments: the next pair, unless clearly fewer tiles comb in the
   previous one (N is then the first field of a new picture: B + P is shown
   one field longer, until the new picture is complete).  Field-rendered
   motion combs in both pairs alike and keeps the next pair, with no field of
   latency.  Per tile:
     MATCH_STATIC: nothing changed (N = P and B = the field before it): weave,
                   keeping fine 480-line detail that a comb test would flag;
     MATCH_WEAVE:  the chosen pair weaves without combing: weave it;
     MATCH_INTERP: it combs: real motion between fields.  With the next pair
                   the mode interpolates from N (EDI, bob); with the previous
                   pair the missing rows are interpolated from B. */
enum { MATCH_STATIC = 0, MATCH_WEAVE = 1, MATCH_INTERP = 2 };

#define MATCH_TILE_ROWS 8u    /* output rows per tile: 4 of each parity */
#define MATCH_COMB_T    36    /* luma (R + 2G + B, 0..1020) beyond both neighbours */
#define MATCH_FADE_T    6     /* luma, a whole row's mean offset from its neighbours (fades) */

static inline int px_luma(const uint8_t *p, unsigned bpp)
{
    if(bpp == 4) return p[0] + 2 * p[1] + p[2];
    {
        const unsigned v = (unsigned)p[0] | ((unsigned)p[1] << 8);
        const unsigned r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
        return (int)(((r << 3) | (r >> 2)) + 2u * ((g << 2) | (g >> 4)) + ((b << 3) | (b >> 2)));
    }
}

/* Would weaving `cand`'s rows (the other parity) with `base`'s rows of
   parity q comb in this tile?  Yes when any pixel sticks out beyond both
   vertical neighbours in the same direction, or when every q row of the tile
   is offset the same way from its neighbours on average (two fields of a
   fade: too gentle for the per-pixel test).  Only offsets beyond both
   neighbours count, so the staircase a weave of a field-repeated picture
   makes of a gradient (each row equal to one neighbour) is not combing. */
static int tile_combs(const uint8_t *cand, const uint8_t *base, size_t pitch, unsigned h,
                      unsigned bpp, unsigned q, unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    int sign_all = 0, rows = 0;
    for(unsigned y = y0 + ((y0 & 1u) != q); y < y1; y += 2u) {
        const unsigned ya = y ? y - 1u : y + 1u;
        const unsigned yb = y + 1u < h ? y + 1u : y - 1u;
        const uint8_t *o = base + (size_t)y * pitch;
        const uint8_t *a = cand + (size_t)ya * pitch;
        const uint8_t *b = cand + (size_t)yb * pitch;
        long sum = 0;
        for(unsigned x = x0; x < x1; ++x) {
            const size_t i = (size_t)x * bpp;
            const int lo = px_luma(o + i, bpp);
            const int da = lo - px_luma(a + i, bpp);
            const int db = lo - px_luma(b + i, bpp);
            if((da > MATCH_COMB_T && db > MATCH_COMB_T) || (da < -MATCH_COMB_T && db < -MATCH_COMB_T))
                return 1;
            /* Beyond both neighbours by the smaller step; a line-doubled
               gradient equals one neighbour and adds nothing. */
            if(da > 0 && db > 0) sum += da < db ? da : db;
            else if(da < 0 && db < 0) sum += da > db ? da : db;
        }
        {
            const long lim = (long)MATCH_FADE_T * (long)(x1 - x0);
            const int sg = sum > lim ? 1 : (sum < -lim ? -1 : 0);
            if(!rows) sign_all = sg;
            else if(sg != sign_all) sign_all = 0;
            ++rows;
        }
    }
    return rows >= 2 && sign_all != 0;
}

static int rows_equal(const uint8_t *a, const uint8_t *b, size_t pitch, unsigned bpp,
                      unsigned parity, unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    for(unsigned y = y0 + ((y0 & 1u) != parity); y < y1; y += 2u)
        if(memcmp(a + (size_t)y * pitch + (size_t)x0 * bpp, b + (size_t)y * pitch + (size_t)x0 * bpp,
                  (size_t)(x1 - x0) * bpp))
            return 0;
    return 1;
}

static unsigned match_tile_width(unsigned w)
{
    /* 16 console dots: 1024-clock output has 4 samples per 256-mode dot. */
    return w >= 768u ? 64u : (w >= 448u ? 32u : 16u);
}

/* Tile flags while matching: bit 0 static, bit 1 next pair combs, bit 2 prev pair combs. */
static void field_match(PCFXInterlaceState *st, const uint8_t *s, size_t pitch, unsigned h,
                        unsigned bpp, unsigned parity)
{
    const unsigned w = (unsigned)(pitch / bpp);
    const unsigned tw = match_tile_width(w);
    const unsigned q = parity ^ 1u;
    const int have_p = !!(st->seen_mask & (1u << parity));
    const int have_static = have_p && (st->older_mask & (1u << q));
    const uint8_t *prev = st->previous[parity];   /* P: rows `parity` */
    const uint8_t *older = st->older[q];           /* the field before B, rows q */
    unsigned comb_next = 0, comb_prev = 0, ty = 0;
    for(unsigned y0 = 0; y0 < h && ty < st->match_rows; y0 += MATCH_TILE_ROWS, ++ty) {
        const unsigned y1 = y0 + MATCH_TILE_ROWS < h ? y0 + MATCH_TILE_ROWS : h;
        unsigned tx = 0;
        for(unsigned x0 = 0; x0 < w && tx < st->match_cols; x0 += tw, ++tx) {
            const unsigned x1 = x0 + tw < w ? x0 + tw : w;
            uint8_t f = 0;
            if(have_static && rows_equal(s, prev, pitch, bpp, parity, x0, x1, y0, y1) &&
               rows_equal(s, older, pitch, bpp, q, x0, x1, y0, y1))
                f = 1;
            else {
                if(tile_combs(s, s, pitch, h, bpp, q, x0, x1, y0, y1)) { f |= 2; ++comb_next; }
                if(!have_p || tile_combs(prev, s, pitch, h, bpp, q, x0, x1, y0, y1)) { f |= 4; ++comb_prev; }
            }
            st->match_map[(size_t)ty * st->match_cols + tx] = f;
        }
    }
    st->match_use_prev = have_p && comb_next > 0 && 2u * comb_prev < comb_next;
    {
        const uint8_t comb_bit = st->match_use_prev ? 4 : 2;
        const size_t n = (size_t)st->match_rows * st->match_cols;
        for(size_t i = 0; i < n; ++i) {
            const uint8_t f = st->match_map[i];
            st->match_map[i] = (f & 1) ? MATCH_STATIC : ((f & comb_bit) ? MATCH_INTERP : MATCH_WEAVE);
        }
    }
}

/* Rows of parity p in [y0, y1) from B (rows of the other parity), linear. */
static void interp_from_base(uint8_t *d, const uint8_t *s, size_t pitch, unsigned h, unsigned bpp,
                             unsigned p, unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    for(unsigned y = y0 + ((y0 & 1u) != p); y < y1; y += 2u) {
        const unsigned ya = y ? y - 1u : y + 1u;
        const unsigned yb = y + 1u < h ? y + 1u : y - 1u;
        const uint8_t *a = s + (size_t)ya * pitch, *b = s + (size_t)yb * pitch;
        uint8_t *out = d + (size_t)y * pitch;
        for(unsigned x = x0; x < x1; ++x) {
            const size_t i = (size_t)x * bpp;
            if(bpp == 4) {
                out[i] = (uint8_t)((a[i] + b[i] + 1) >> 1);
                out[i + 1] = (uint8_t)((a[i + 1] + b[i + 1] + 1) >> 1);
                out[i + 2] = (uint8_t)((a[i + 2] + b[i + 2] + 1) >> 1);
                out[i + 3] = a[i + 3];
            } else {
                const unsigned va = (unsigned)a[i] | ((unsigned)a[i + 1] << 8);
                const unsigned vb = (unsigned)b[i] | ((unsigned)b[i + 1] << 8);
                const unsigned r = (((va >> 11) & 31u) + ((vb >> 11) & 31u) + 1u) >> 1;
                const unsigned g = (((va >> 5) & 63u) + ((vb >> 5) & 63u) + 1u) >> 1;
                const unsigned bl = ((va & 31u) + (vb & 31u) + 1u) >> 1;
                const unsigned v = (r << 11) | (g << 5) | bl;
                out[i] = (uint8_t)v;
                out[i + 1] = (uint8_t)(v >> 8);
            }
        }
    }
}

/* Put the field-match result into d over what the mode drew from N. */
static void apply_field_match(const PCFXInterlaceState *st, uint8_t *d, const uint8_t *s,
                              size_t pitch, unsigned h, unsigned bpp, unsigned parity)
{
    const unsigned w = (unsigned)(pitch / bpp);
    const unsigned tw = match_tile_width(w);
    const unsigned use_prev = st->match_use_prev;
    unsigned ty = 0;
    for(unsigned y0 = 0; y0 < h && ty < st->match_rows; y0 += MATCH_TILE_ROWS, ++ty) {
        const unsigned y1 = y0 + MATCH_TILE_ROWS < h ? y0 + MATCH_TILE_ROWS : h;
        unsigned tx = 0;
        for(unsigned x0 = 0; x0 < w && tx < st->match_cols; x0 += tw, ++tx) {
            const unsigned x1 = x0 + tw < w ? x0 + tw : w;
            const size_t off = (size_t)x0 * bpp, len = (size_t)(x1 - x0) * bpp;
            const uint8_t m = st->match_map[(size_t)ty * st->match_cols + tx];
            if(m == MATCH_INTERP && !use_prev)
                continue;                       /* the mode's interpolation from N */
            for(unsigned y = y0; y < y1; ++y) {
                const uint8_t *from = s;
                if((y & 1u) == parity && use_prev && m == MATCH_WEAVE)
                    from = st->previous[parity];
                if((y & 1u) == parity && use_prev && m == MATCH_INTERP)
                    continue;
                memcpy(d + (size_t)y * pitch + off, from + (size_t)y * pitch + off, len);
            }
            if(m == MATCH_INTERP)
                interp_from_base(d, s, pitch, h, bpp, parity, x0, x1, y0, y1);
        }
    }
}

/* ---- Motion-adaptive edge-directed deinterlacer (EDI) ----
   YADIF-style, rearranged so it adds no field of latency. For each row the
   newest field does not cover:
     - temporal candidate d: the opposite field already in the framebuffer
       (the field before the newest one), i.e. what weave would show;
     - motion: the newest field against the previous field of the same parity
       on the rows above and below, and d against the opposite field before it;
     - spatial candidate: edge-directed (ELA) interpolation between the newest
       field's rows above and below, the direction chosen on all three color
       channels together so edges do not fringe;
     - the result is the spatial candidate clamped to d +/- motion (per channel).
   Static pixels therefore weave to the full 480-line picture, moving pixels
   become a clean interpolation that sits at the newest field's own height
   (no bob bounce), and intermediate cases blend smoothly instead of switching
   per block. YADIF's vertical-detail check keeps thin static lines that only
   exist in the opposite field. */
#define EDI_PAD 16   /* replicated edge samples each side: >= max search offset + tap spacing */

typedef struct EDIRowCache {
    int16_t *buf;        /* per slot: (w + 2*PAD) * 4 samples: R,G,B,luma */
    int tag[6];
    unsigned slots;
    size_t stride;       /* int16 per slot */
} EDIRowCache;

/* Returns a pointer to pixel 0 of an unpacked row; pixels -PAD..w-1+PAD are valid,
   4 int16 each (three channels as stored, then a luma-like weight for ELA). */
static const int16_t *edi_row(EDIRowCache *c, const uint8_t *base, size_t pitch,
                              unsigned row, int w, unsigned bpp)
{
    unsigned slot = row % c->slots;
    int16_t *res = c->buf + (size_t)slot * c->stride + EDI_PAD * 4;
    if(c->tag[slot] == (int)row) return res;
    c->tag[slot] = (int)row;
    const uint8_t *src = base + (size_t)row * pitch;
    int16_t *out = res;
    if(bpp == 4) {
        for(int x = 0; x < w; ++x, src += 4, out += 4) {
            out[0] = src[0]; out[1] = src[1]; out[2] = src[2];
            out[3] = (int16_t)(src[0] + 2 * src[1] + src[2]);
        }
    } else {
        for(int x = 0; x < w; ++x, src += 2, out += 4) {
            unsigned p = (unsigned)src[0] | ((unsigned)src[1] << 8);
            unsigned r = (p >> 11) & 31u, g = (p >> 5) & 63u, b = p & 31u;
            out[0] = (int16_t)((r << 3) | (r >> 2));
            out[1] = (int16_t)((g << 2) | (g >> 4));
            out[2] = (int16_t)((b << 3) | (b >> 2));
            out[3] = (int16_t)(out[0] + 2 * out[1] + out[2]);
        }
    }
    for(int k = 1; k <= EDI_PAD; ++k) {
        memcpy(res - k * 4, res, 4 * sizeof(int16_t));
        memcpy(res + (size_t)(w - 1 + k) * 4, res + (size_t)(w - 1) * 4, 4 * sizeof(int16_t));
    }
    return res;
}

static inline int edi_abs(int v) { return v < 0 ? -v : v; }
static inline int edi_max3(int a, int b, int c) { int m = a > b ? a : b; return m > c ? m : c; }
static inline int edi_min3(int a, int b, int c) { int m = a < b ? a : b; return m < c ? m : c; }

/* ELA direction score on luma, three taps `s` samples apart. */
static inline int edi_score(const int16_t *c, const int16_t *e, int x, int j, int s)
{
    const int16_t *pc = c + (x + j) * 4 + 3, *pe = e + (x - j) * 4 + 3;
    const int o = s * 4;
    return edi_abs(pc[-o] - pe[-o]) + edi_abs(pc[0] - pe[0]) + edi_abs(pc[o] - pe[o]);
}

static void edi_present(PCFXInterlaceState *state, uint8_t *d, const uint8_t *s,
                        size_t pitch, unsigned h, unsigned bpp, unsigned parity)
{
    const int w = (int)(pitch / bpp);
    const int hist_ok = (state->seen_mask & (1u << parity)) &&
                        (state->older_mask & (1u << (parity ^ 1u)));
    const uint8_t *prev = state->previous[parity];
    const uint8_t *older = state->older[parity ^ 1u];
    /* Search granularity follows the output dot width: 256/341-dot modes use
       single samples, 1024-clock mixed output (4 samples per 256-dot pixel)
       scales the edge search so it still spans about two source dots. */
    const int step = w >= 768 ? 4 : (w >= 448 ? 2 : 1);
    const int gran = step > 1 ? step / 2 : 1;
    const int maxoff = 2 * step;
    const size_t stride = (size_t)(w + 2 * EDI_PAD) * 4u;
    int16_t *base = state->edi_rows;
    EDIRowCache cur = { base, { -1, -1, -1, -1, -1, -1 }, 6, stride };
    EDIRowCache pc = { base + stride * 6u, { -1, -1, -1, -1, -1, -1 }, 3, stride };
    EDIRowCache oc = { base + stride * 9u, { -1, -1, -1, -1, -1, -1 }, 3, stride };
    int16_t *motion = base + stride * 12u;                 /* w entries */
    int16_t *motion_wide = motion + w;                     /* w entries */

    /* Rows of the newest field are copied as they are. */
    for(unsigned y = parity; y < h; y += 2u)
        memcpy(d + (size_t)y * pitch, s + (size_t)y * pitch, pitch);

    for(unsigned y = parity ^ 1u; y < h; y += 2u) {
        const unsigned yc = y ? y - 1u : y + 1u;          /* newest field, above */
        const unsigned ye = y + 1u < h ? y + 1u : y - 1u; /* newest field, below */
        const unsigned yb = y >= 2u ? y - 2u : y;
        const unsigned yf = y + 2u < h ? y + 2u : y;
        uint8_t *out = d + (size_t)y * pitch;
        const uint8_t *alpha_src = s + (size_t)yc * pitch;

        /* Exactly static row (emulator output has no noise): newest field
           equal to the previous same-parity field on both neighbouring rows,
           and the opposite field unchanged on this row and its neighbours.
           Then weave is the exact 480-line picture. */
        if(hist_ok &&
           !memcmp(s + (size_t)yc * pitch, prev + (size_t)yc * pitch, pitch) &&
           !memcmp(s + (size_t)ye * pitch, prev + (size_t)ye * pitch, pitch) &&
           !memcmp(s + (size_t)y * pitch, older + (size_t)y * pitch, pitch) &&
           !memcmp(s + (size_t)yb * pitch, older + (size_t)yb * pitch, pitch) &&
           !memcmp(s + (size_t)yf * pitch, older + (size_t)yf * pitch, pitch)) {
            memcpy(out, s + (size_t)y * pitch, pitch);
            continue;
        }

        const int16_t *C = edi_row(&cur, s, pitch, yc, w, bpp);
        const int16_t *E = edi_row(&cur, s, pitch, ye, w, bpp);
        const int16_t *D = edi_row(&cur, s, pitch, y, w, bpp);
        const int16_t *B = edi_row(&cur, s, pitch, yb, w, bpp);
        const int16_t *F = edi_row(&cur, s, pitch, yf, w, bpp);

        /* Motion per pixel, the largest of all channels:
           - newest field vs the previous same-parity field, rows above/below;
           - the opposite field shown (d) vs the opposite field before it, on
             this row and the opposite-field rows above and below.
           Then widened by one source dot either side, so the trailing edge of
           a moving object is not woven from a stale field. */
        if(hist_ok) {
            const int16_t *PC = edi_row(&pc, prev, pitch, yc, w, bpp);
            const int16_t *PE = edi_row(&pc, prev, pitch, ye, w, bpp);
            const int16_t *OB = edi_row(&oc, older, pitch, yb, w, bpp);
            const int16_t *OD = edi_row(&oc, older, pitch, y, w, bpp);
            const int16_t *OF = edi_row(&oc, older, pitch, yf, w, bpp);
            for(int x = 0; x < w; ++x) {
                const int i = x * 4;
                int m = 0;
                for(int k = 0; k < 3; ++k) {
                    int t = edi_abs(PC[i + k] - C[i + k]);
                    int u = edi_abs(PE[i + k] - E[i + k]); if(u > t) t = u;
                    u = edi_abs(D[i + k] - OD[i + k]); if(u > t) t = u;
                    u = edi_abs(B[i + k] - OB[i + k]); if(u > t) t = u;
                    u = edi_abs(F[i + k] - OF[i + k]); if(u > t) t = u;
                    if(t > m) m = t;
                }
                motion[x] = (int16_t)m;
            }
            for(int x = 0; x < w; ++x) {
                int m = motion[x];
                const int lo = x - step < 0 ? 0 : x - step;
                const int hi = x + step >= w ? w - 1 : x + step;
                for(int o = lo; o <= hi; ++o) if(motion[o] > m) m = motion[o];
                motion_wide[x] = (int16_t)m;
            }
        }

        for(int x = 0; x < w; ++x) {
            const int i = x * 4;
            int v[3];
            const int mv = hist_ok ? motion_wide[x] : 1024;
            if(!mv) {
                /* Static pixel: weave exactly. */
                v[0] = D[i]; v[1] = D[i + 1]; v[2] = D[i + 2];
            } else {
                /* Edge-directed spatial candidate, YADIF's monotonic search. */
                int best_j = 0;
                int best = edi_score(C, E, x, 0, step) - 1;
                for(int j = -gran; j >= -maxoff; j -= gran) {
                    int sc = edi_score(C, E, x, j, step);
                    if(sc >= best) break;
                    best = sc; best_j = j;
                }
                if(best_j == 0) {
                    int best_n = best;
                    for(int j = gran; j <= maxoff; j += gran) {
                        int sc = edi_score(C, E, x, j, step);
                        if(sc >= best_n) break;
                        best_n = sc; best_j = j;
                    }
                }
                const int16_t *pc = C + (x + best_j) * 4, *pe = E + (x - best_j) * 4;
                for(int k = 0; k < 3; ++k) {
                    int sp = (pc[k] + pe[k] + 1) >> 1;
                    const int dv = D[i + k];
                    int df = mv;
                    if(hist_ok) {
                        /* YADIF's vertical-detail check: a value in the opposite
                           field that is a local extreme there too is real detail. */
                        const int cv = C[i + k], ev = E[i + k], bv = B[i + k], fv = F[i + k];
                        int mx = edi_max3(dv - ev, dv - cv, (bv - cv) < (fv - ev) ? (bv - cv) : (fv - ev));
                        int mn = edi_min3(dv - ev, dv - cv, (bv - cv) > (fv - ev) ? (bv - cv) : (fv - ev));
                        df = edi_max3(df, mn, -mx);
                    }
                    if(sp > dv + df) sp = dv + df;
                    if(sp < dv - df) sp = dv - df;
                    if(sp < 0) sp = 0; else if(sp > 255) sp = 255;
                    v[k] = sp;
                }
            }
            if(bpp == 4) {
                uint8_t *o = out + (size_t)x * 4u;
                o[0] = (uint8_t)v[0]; o[1] = (uint8_t)v[1]; o[2] = (uint8_t)v[2];
                o[3] = alpha_src[(size_t)x * 4u + 3u];
            } else {
                unsigned p = ((unsigned)(v[0] >> 3) << 11) | ((unsigned)(v[1] >> 2) << 5) | (unsigned)(v[2] >> 3);
                out[(size_t)x * 2u] = (uint8_t)p;
                out[(size_t)x * 2u + 1u] = (uint8_t)(p >> 8);
            }
        }
    }
}

void pcfx_interlace_present(PCFXInterlaceState *state, void *dst, const void *src,
                            size_t pitch, unsigned h, unsigned bpp,
                            int row, int odd, PCFXInterlaceMode mode)
{
    const uint8_t *s = src;
    uint8_t *d = dst;
    const unsigned parity = row ? 1u : 0u;      /* the rows the newest field is on */
    if(!state || !s || !d || s == d || !pitch || h < 2u || (h & 1u) ||
       (bpp != 2 && bpp != 4) || pitch % bpp || pitch != state->pitch_bytes ||
       h != state->height) return;

    if(mode == PCFX_INTERLACE_PAIR_LOCK) {
        /* A pair is an odd field (the first in time, C6261 2.6) and the even
           field after it: the PC-FX paired-player changes source pictures on
           odd fields. Never combine an old even field with a new odd field;
           publish only after the even field completes the pair. */
        if(odd) {
            for(unsigned y=parity;y<h;y+=2u)
                memcpy(state->pair_pending+(size_t)y*pitch,s+(size_t)y*pitch,pitch);
            state->pair_mask = 1u;
        } else if(state->pair_mask == 1u) {
            for(unsigned y=parity;y<h;y+=2u)
                memcpy(state->pair_pending+(size_t)y*pitch,s+(size_t)y*pitch,pitch);
            memcpy(state->pair_complete,state->pair_pending,pitch*h);
            state->pair_valid=1u;
            state->pair_mask=0u;
        }
        /* When pairing is not yet ready, hold the last *complete* pair.
           Before the first pair, bob rather than display black odd rows. */
        if(state->pair_valid) memcpy(d,state->pair_complete,pitch*h);
        else pcfx_bob_field(d,s,pitch,h,row);
    }
    else if(mode == PCFX_INTERLACE_EDI) {
        field_match(state, s, pitch, h, bpp, parity);
        edi_present(state, d, s, pitch, h, bpp, parity);
        apply_field_match(state, d, s, pitch, h, bpp, parity);
    }
    else if(mode == PCFX_INTERLACE_WEAVE) memcpy(d, s, pitch*h);
    else if(mode == PCFX_INTERLACE_BOB) pcfx_bob_field(d, s, pitch, h, row);
    else if(mode == PCFX_INTERLACE_RAW) {
        for(unsigned y=0; y<h; ++y) {
            uint8_t *out = d + (size_t)y*pitch;
            if((y & 1u) == parity) memcpy(out, s + (size_t)y*pitch, pitch);
            else {
                memset(out, 0, pitch);
                /* Opaque black scanline. SDL3 may otherwise blend an
                   alpha-zero RGBA row with the window clear color. */
                if(bpp == 4) for(unsigned x=3; x<pitch; x+=4) out[x]=255;
            }
        }
    } else {
        /* Motion-adaptive: field-matched weave (see field_match()); tiles in
           real motion between fields are bobbed from the newest field, from
           the line above as pcfx_bob_field does, so they keep its height. */
        field_match(state, s, pitch, h, bpp, parity);
        pcfx_bob_field(d, s, pitch, h, row);
        apply_field_match(state, d, s, pitch, h, bpp, parity);
    }
    /* Never read the opposite parity into the temporal history: that field
       may come from a different source picture. A repeated UI draw should
       not call this function again; it would erase motion history.
       The field it replaces moves to older[] (EDI's opposite-field motion). */
    {
        uint8_t *t = state->older[parity];
        state->older[parity] = state->previous[parity];
        state->previous[parity] = t;
        if(state->seen_mask & (1u << parity)) state->older_mask |= 1u << parity;
        else state->older_mask &= ~(1u << parity);
    }
    for(unsigned y=parity; y<h; y+=2u)
        memcpy(state->previous[parity] + (size_t)y*pitch,
               s + (size_t)y*pitch, pitch);
    state->seen_mask |= 1u << parity;
}
