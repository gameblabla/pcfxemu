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
    s->pair_pending = calloc(1, n);
    s->pair_complete = calloc(1, n);
    s->older[0] = malloc(n);
    s->older[1] = malloc(n);
    /* EDI scratch: 12 unpacked, edge-padded rows of up to pitch/2 pixels
       (RGB565 worst case), 4 samples each, plus two motion rows. */
    s->edi_rows = malloc(((pitch / 2u + 32u) * 4u * 12u + (pitch / 2u) * 2u) * sizeof(int16_t));
    if(!s->previous[0] || !s->previous[1] || !s->pair_pending || !s->pair_complete ||
       !s->older[0] || !s->older[1] || !s->edi_rows) {
        pcfx_interlace_destroy(s);
        return 0;
    }
    s->pitch_bytes = pitch;
    s->height = h;
    return 1;
}

void pcfx_interlace_reset(PCFXInterlaceState *s)
{
    if(s) {
        s->seen_mask = 0;
        s->older_mask = 0;
        s->pair_mask = 0;
        s->pair_valid = 0;
        s->last_width = 0;
    }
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
        memcpy(d + (size_t)y * pitch, s + (size_t)source * pitch, pitch);
    }
}

static void bob_field_rows(uint8_t *d, const uint8_t *s, size_t pitch,
                           size_t row_bytes, unsigned h, unsigned parity)
{
    for(unsigned y = 0; y < h; ++y) {
        unsigned source = (y & 1u) == parity ? y : (y ? y - 1u : 1u);
        memcpy(d + (size_t)y * pitch, s + (size_t)source * pitch, row_bytes);
    }
}

static void copy_rows(uint8_t *d, const uint8_t *s, size_t pitch,
                      size_t row_bytes, unsigned h)
{
    if(row_bytes == pitch) {
        memcpy(d, s, pitch * h);
        return;
    }
    for(unsigned y = 0; y < h; ++y)
        memcpy(d + (size_t)y * pitch, s + (size_t)y * pitch, row_bytes);
}

static void copy_field_pair(uint8_t *d, const uint8_t *parity_src, const uint8_t *other_src,
                            size_t pitch, size_t row_bytes, unsigned h, unsigned parity)
{
    for(unsigned y = 0; y < h; ++y) {
        const uint8_t *from = ((y & 1u) == parity) ? parity_src : other_src;
        memcpy(d + (size_t)y * pitch, from + (size_t)y * pitch, row_bytes);
    }
}

/* Replicate the last active pixel by one sample when active_width < stride so
   linear texture filtering at the right display edge never samples stale data. */
static void guard_right_edge(uint8_t *d, size_t pitch, unsigned w, unsigned max_w,
                             unsigned h, unsigned bpp)
{
    if(w >= max_w || w == 0u) return;
    const size_t src_off = (size_t)(w - 1u) * bpp;
    const size_t dst_off = (size_t)w * bpp;
    for(unsigned y = 0; y < h; ++y) {
        uint8_t *row = d + (size_t)y * pitch;
        memcpy(row + dst_off, row + src_off, bpp);
    }
}

/* ---- Pixel helpers ---- */

static inline int edi_abs(int v) { return v < 0 ? -v : v; }
static inline int edi_max3(int a, int b, int c) { int m = a > b ? a : b; return m > c ? m : c; }
static inline int edi_min3(int a, int b, int c) { int m = a < b ? a : b; return m < c ? m : c; }

/* Exact RGB equality ignoring the high alpha byte on 32bpp pixels. */
static inline int px_rgb_eq(const uint8_t *a, const uint8_t *b, unsigned bpp)
{
    if(bpp == 4)
        return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
    return a[0] == b[0] && a[1] == b[1];
}

/* Largest single-channel RGB delta (0..255). */
static inline int px_max_diff(const uint8_t *a, const uint8_t *b, unsigned bpp)
{
    if(bpp == 4) {
        int d0 = edi_abs((int)a[0] - (int)b[0]);
        int d1 = edi_abs((int)a[1] - (int)b[1]);
        int d2 = edi_abs((int)a[2] - (int)b[2]);
        return edi_max3(d0, d1, d2);
    } else {
        const unsigned va = (unsigned)a[0] | ((unsigned)a[1] << 8);
        const unsigned vb = (unsigned)b[0] | ((unsigned)b[1] << 8);
        const int ra = (int)(((va >> 11) & 31u) * 255u / 31u);
        const int ga = (int)(((va >> 5) & 63u) * 255u / 63u);
        const int ba = (int)((va & 31u) * 255u / 31u);
        const int rb = (int)(((vb >> 11) & 31u) * 255u / 31u);
        const int gb = (int)(((vb >> 5) & 63u) * 255u / 63u);
        const int bb = (int)((vb & 31u) * 255u / 31u);
        return edi_max3(edi_abs(ra - rb), edi_abs(ga - gb), edi_abs(ba - bb));
    }
}

/* ---- Field-pair classification ----
   Distinguishes three cases without ever overwriting per-pixel EDI on real
   480i motion or linearly blurring detailed 480i tiles:
     FC_STATIC:    the entire active frame is identical to history -> exact weave;
     FC_PROG_PREV: changed pixels form a verified 240-line field-repeated pair
                   in B + P (P[2L+p] == B[2L+q]) while N holds a new picture
                   (e.g. N-nyuu's 3D layer on its first updated field) -> weave
                   B + P intact;
     FC_PROG_NEXT: changed pixels form a verified 240-line field-repeated pair
                   in N + B (N[2L+p] == B[2L+q]) -> weave N + B intact;
     FC_MOTION:    true 480i / 60fps field-rendered motion, fades, scrolls, or
                   transitions -> run per-pixel EDI (or motion-adaptive bob)
                   on N with no coarse tile weave overrides.
   Also flags scene_cut when N is a blanked solid field or >= 80% of N jumped
   sharply from P, so stale 1-line features from an old screen cannot ghost. */
enum {
    FC_STATIC = 0,
    FC_PROG_PREV = 1,
    FC_PROG_NEXT = 2,
    FC_MOTION = 3
};

typedef struct FieldClass {
    int kind;
    int scene_cut;
} FieldClass;

static FieldClass classify_field_pair(const PCFXInterlaceState *st, const uint8_t *s,
                                      size_t pitch, unsigned w, unsigned h,
                                      unsigned bpp, unsigned parity)
{
    const unsigned q = parity ^ 1u;
    const int have_p = !!(st->seen_mask & (1u << parity));
    const int have_q = !!(st->seen_mask & (1u << q));
    const int have_older = !!(st->older_mask & (1u << q));
    FieldClass res = { FC_MOTION, 0 };

    /* Opposite parity has never been drawn since reset or width change: rows q
       in the framebuffer are uninitialized/blank and must never be woven. */
    if(!have_q) {
        res.scene_cut = 1;
        return res;
    }

    const size_t row_bytes = (size_t)w * bpp;
    const uint8_t *prev = st->previous[parity];
    const uint8_t *older = st->older[q];
    const uint8_t *first_n_px = s + (size_t)parity * pitch;
    uint64_t changed = 0, match_next = 0, match_prev = 0, n_diff_p = 0;
    int n_uniform = 1;

    for(unsigned line = 0; line < h / 2u; ++line) {
        const unsigned rp = 2u * line + parity;
        const unsigned rq = 2u * line + q;
        const uint8_t *rn = s + (size_t)rp * pitch;
        const uint8_t *rb = s + (size_t)rq * pitch;
        const uint8_t *rprev = prev + (size_t)rp * pitch;
        const uint8_t *rold = older + (size_t)rq * pitch;

        const int row_n_eq_p = have_p && !memcmp(rn, rprev, row_bytes);
        const int row_b_eq_o = have_older && !memcmp(rb, rold, row_bytes);

        if(row_n_eq_p && row_b_eq_o) {
            if(n_uniform) {
                for(unsigned x = 0; x < w; ++x) {
                    if(!px_rgb_eq(rn + (size_t)x * bpp, first_n_px, bpp)) {
                        n_uniform = 0;
                        break;
                    }
                }
            }
            continue;
        }

        for(unsigned x = 0; x < w; ++x) {
            const size_t off = (size_t)x * bpp;
            const uint8_t *pn = rn + off;
            const uint8_t *pb = rb + off;
            if(n_uniform && !px_rgb_eq(pn, first_n_px, bpp))
                n_uniform = 0;
            const int n_eq_p = row_n_eq_p || (have_p && px_rgb_eq(pn, rprev + off, bpp));
            const int b_eq_o = row_b_eq_o || (have_older && px_rgb_eq(pb, rold + off, bpp));
            if(have_p && !n_eq_p && px_max_diff(pn, rprev + off, bpp) >= 32)
                ++n_diff_p;
            if(n_eq_p && b_eq_o)
                continue;
            ++changed;
            if(px_rgb_eq(pn, pb, bpp))
                ++match_next;
            if(have_p && px_rgb_eq(rprev + off, pb, bpp))
                ++match_prev;
        }
    }

    if(have_p && have_older && changed == 0) {
        res.kind = FC_STATIC;
        return res;
    }

    /* Blanked / solid-colour newest field (e.g. screen cut to black during
       loading/transitions): if B already matches, weave; otherwise treat as
       a scene cut so stale 1-line strokes from the old screen cannot ghost. */
    if(n_uniform) {
        if(changed > 0 && match_next == changed)
            res.kind = FC_PROG_NEXT;
        else
            res.scene_cut = 1;
        return res;
    }

    /* Verified 240-line field-repeated pair in B + P (previous picture intact)
       while N holds the first field of a new picture. Never fires on 60fps
       motion (at most ~80% match) or true 480i motion. */
    if(have_p && changed > 0 &&
       match_prev * 32u >= changed * 31u &&
       match_next * 10u < changed * 9u) {
        res.kind = FC_PROG_PREV;
        return res;
    }

    /* Verified 240-line field-repeated pair in N + B (new picture complete). */
    if(changed > 0 && match_next * 32u >= changed * 31u) {
        res.kind = FC_PROG_NEXT;
        return res;
    }

    /* Whole-screen cut (>= 80% of N jumped by >= 32/255): do not weave any
       pixels from the stale opposite field B. */
    {
        const uint64_t total_px = (uint64_t)w * (uint64_t)(h / 2u);
        if(have_p && total_px > 0 && n_diff_p * 5u >= total_px * 4u)
            res.scene_cut = 1;
    }
    return res;
}

/* ---- Motion-adaptive edge-directed deinterlacer (EDI) ----
   YADIF-style, arranged so it adds no field of latency. For each row the
   newest field does not cover:
     - temporal candidate d: the opposite field already in the framebuffer
       (the field before the newest one), i.e. what weave would show;
     - motion: the newest field against the previous field of the same parity
       on the rows above and below, and d against the opposite field before it,
       across all three RGB channels;
     - spatial candidate: symmetric, all-channel edge-directed (ELA)
       interpolation between the newest field's rows above and below;
     - the result is the spatial candidate clamped to d +/- motion (per channel),
       with YADIF's vertical-detail check.
   Static pixels therefore weave to the full 480-line picture, moving pixels
   become a clean edge-directed interpolation that sits at the newest field's
   own height (no bob bounce), and fades keep fine 480-line detail without
   Venetian-blind striping. */
#define EDI_PAD 16   /* replicated edge samples each side: >= max search offset + tap spacing */

typedef struct EDIRowCache {
    int16_t *buf;        /* per slot: (w + 2*PAD) * 4 samples: R,G,B,luma */
    int tag[6];
    unsigned slots;
    size_t stride;       /* int16 per slot */
} EDIRowCache;

/* Returns a pointer to pixel 0 of an unpacked row; pixels -PAD..w-1+PAD are valid,
   4 int16 each (three channels as stored, then a luma-like weight). */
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

/* Weighted all-channel RGB difference: catches both luma edges and equiluminant
   chroma edges (byte 1 is green in RGB565 and all 32bpp RGB(A)/XRGB/ARGB formats). */
static inline int edi_px_diff(const int16_t *a, const int16_t *b)
{
    return edi_abs(a[0] - b[0]) + 2 * edi_abs(a[1] - b[1]) + edi_abs(a[2] - b[2]);
}

/* ELA direction score on all three RGB channels, three taps `s` samples apart. */
static inline int edi_score(const int16_t *c, const int16_t *e, int x, int j, int s)
{
    const int16_t *pc = c + (x + j) * 4, *pe = e + (x - j) * 4;
    const int o = s * 4;
    return edi_px_diff(pc - o, pe - o) + edi_px_diff(pc, pe) + edi_px_diff(pc + o, pe + o);
}

static void edi_present(PCFXInterlaceState *state, uint8_t *d, const uint8_t *s,
                        size_t pitch, unsigned active_w, unsigned h,
                        unsigned bpp, unsigned parity, int scene_cut)
{
    const int w = (int)active_w;
    const size_t row_bytes = (size_t)active_w * bpp;
    const int hist_ok = !scene_cut &&
                        (state->seen_mask & (1u << parity)) &&
                        (state->older_mask & (1u << (parity ^ 1u)));
    const uint8_t *prev = state->previous[parity];
    const uint8_t *older = state->older[parity ^ 1u];
    /* Search granularity follows the active dot width: 256/341-dot modes use
       single samples (so 45-degree diagonals j = +/-1 are found and motion
       widens by one real dot), 512 uses 2, and 1024-clock mixed output
       scales the search to span about two source dots. */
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
        memcpy(d + (size_t)y * pitch, s + (size_t)y * pitch, row_bytes);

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
           !memcmp(s + (size_t)yc * pitch, prev + (size_t)yc * pitch, row_bytes) &&
           !memcmp(s + (size_t)ye * pitch, prev + (size_t)ye * pitch, row_bytes) &&
           !memcmp(s + (size_t)y * pitch, older + (size_t)y * pitch, row_bytes) &&
           !memcmp(s + (size_t)yb * pitch, older + (size_t)yb * pitch, row_bytes) &&
           !memcmp(s + (size_t)yf * pitch, older + (size_t)yf * pitch, row_bytes)) {
            memcpy(out, s + (size_t)y * pitch, row_bytes);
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
                /* Symmetric edge-directed spatial candidate. If directly above
                   and below already agree closely, stay vertical to avoid
                   pulling diagonal speckles from unrelated pixel-art detail. */
                int best_j = 0;
                if(edi_px_diff(C + i, E + i) > 8) {
                    int best = edi_score(C, E, x, 0, step);
                    const int sc_neg = edi_score(C, E, x, -gran, step);
                    const int sc_pos = edi_score(C, E, x, gran, step);
                    if(sc_neg < best - 1 && sc_neg <= sc_pos) {
                        best = sc_neg;
                        best_j = -gran;
                        for(int j = -2 * gran; j >= -maxoff; j -= gran) {
                            const int sc = edi_score(C, E, x, j, step);
                            if(sc >= best - 1) break;
                            best = sc;
                            best_j = j;
                        }
                    } else if(sc_pos < best - 1) {
                        best = sc_pos;
                        best_j = gran;
                        for(int j = 2 * gran; j <= maxoff; j += gran) {
                            const int sc = edi_score(C, E, x, j, step);
                            if(sc >= best - 1) break;
                            best = sc;
                            best_j = j;
                        }
                    }
                }
                const int16_t *p_c = C + (x + best_j) * 4;
                const int16_t *p_e = E + (x - best_j) * 4;
                for(int k = 0; k < 3; ++k) {
                    int sp = (p_c[k] + p_e[k] + 1) >> 1;
                    const int dv = D[i + k];
                    int df = mv;
                    if(hist_ok) {
                        /* YADIF's vertical-detail check: widens the clamp when
                           d sticks out in the same direction as its field
                           neighbours (motion combing) while preserving thin
                           1-line detail during gentle fades. */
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

/* Motion-adaptive block weave/bob for real 480i motion: weaves static tiles
   and bobs tiles with temporal change across RGB in either parity. */
static void adaptive_present(const PCFXInterlaceState *state, uint8_t *d, const uint8_t *s,
                             size_t pitch, unsigned w, unsigned h,
                             unsigned bpp, unsigned parity, int scene_cut)
{
    const unsigned q = parity ^ 1u;
    const size_t row_bytes = (size_t)w * bpp;
    const int hist_ok = !scene_cut &&
                        (state->seen_mask & (1u << parity)) &&
                        (state->older_mask & (1u << q));
    if(!hist_ok) {
        bob_field_rows(d, s, pitch, row_bytes, h, parity);
        return;
    }

    const uint8_t *prev = state->previous[parity];
    const uint8_t *older = state->older[q];
    const unsigned tw = w >= 768u ? 32u : (w >= 448u ? 16u : 8u);
    const unsigned th = 8u; /* 4 lines of each parity */

    copy_rows(d, s, pitch, row_bytes, h);
    for(unsigned y0 = 0; y0 < h; y0 += th) {
        const unsigned y1 = y0 + th < h ? y0 + th : h;
        for(unsigned x0 = 0; x0 < w; x0 += tw) {
            const unsigned x1 = x0 + tw < w ? x0 + tw : w;
            int moving = 0;
            for(unsigned y = y0; y < y1 && !moving; ++y) {
                const uint8_t *cur_r = s + (size_t)y * pitch;
                const uint8_t *ref_r = (((y & 1u) == parity) ? prev : older) + (size_t)y * pitch;
                for(unsigned x = x0; x < x1; ++x) {
                    const size_t off = (size_t)x * bpp;
                    if(px_max_diff(cur_r + off, ref_r + off, bpp) >= 8) {
                        moving = 1;
                        break;
                    }
                }
            }
            if(moving) {
                const size_t off = (size_t)x0 * bpp;
                const size_t len = (size_t)(x1 - x0) * bpp;
                for(unsigned y = y0 + ((y0 & 1u) != q); y < y1; y += 2u) {
                    const unsigned src_y = y ? y - 1u : 1u;
                    memcpy(d + (size_t)y * pitch + off, s + (size_t)src_y * pitch + off, len);
                }
            }
        }
    }
}

void pcfx_interlace_present_width(PCFXInterlaceState *state, void *dst, const void *src,
                                  size_t pitch, unsigned active_width, unsigned h,
                                  unsigned bpp, int row, int odd, PCFXInterlaceMode mode)
{
    const uint8_t *s = src;
    uint8_t *d = dst;
    const unsigned parity = row ? 1u : 0u;      /* the rows the newest field is on */
    if(!state || !s || !d || s == d || !pitch || h < 2u || (h & 1u) ||
       (bpp != 2 && bpp != 4) || pitch % bpp || pitch != state->pitch_bytes ||
       h != state->height) return;

    const unsigned max_w = (unsigned)(pitch / bpp);
    const unsigned w = (active_width > 0u && active_width <= max_w) ? active_width : max_w;
    const size_t row_bytes = (size_t)w * bpp;

    /* Horizontal clock-domain or presentation-width change (e.g. 1024 <-> 341 <-> 256):
       discard old-width history so different horizontal scales are never compared or woven. */
    if(state->last_width != w) {
        state->seen_mask = 0;
        state->older_mask = 0;
        state->pair_mask = 0;
        state->pair_valid = 0;
        state->last_width = w;
    }

    if(mode == PCFX_INTERLACE_PAIR_LOCK) {
        /* A pair is an odd field (the first in time, C6261 2.6) and the even
           field after it: the PC-FX paired-player changes source pictures on
           odd fields. Never combine an old even field with a new odd field;
           publish only after the even field completes the pair. */
        if(odd) {
            for(unsigned y = parity; y < h; y += 2u)
                memcpy(state->pair_pending + (size_t)y * pitch, s + (size_t)y * pitch, row_bytes);
            state->pair_mask = 1u;
        } else if(state->pair_mask == 1u) {
            for(unsigned y = parity; y < h; y += 2u)
                memcpy(state->pair_pending + (size_t)y * pitch, s + (size_t)y * pitch, row_bytes);
            copy_rows(state->pair_complete, state->pair_pending, pitch, row_bytes, h);
            state->pair_valid = 1u;
            state->pair_mask = 0u;
        }
        /* When pairing is not yet ready, hold the last *complete* pair.
           Before the first pair, bob rather than display black odd rows. */
        if(state->pair_valid) copy_rows(d, state->pair_complete, pitch, row_bytes, h);
        else bob_field_rows(d, s, pitch, row_bytes, h, parity);
    }
    else if(mode == PCFX_INTERLACE_EDI) {
        const FieldClass fc = classify_field_pair(state, s, pitch, w, h, bpp, parity);
        if(fc.kind == FC_STATIC || fc.kind == FC_PROG_NEXT)
            copy_rows(d, s, pitch, row_bytes, h);
        else if(fc.kind == FC_PROG_PREV)
            copy_field_pair(d, state->previous[parity], s, pitch, row_bytes, h, parity);
        else
            edi_present(state, d, s, pitch, w, h, bpp, parity, fc.scene_cut);
    }
    else if(mode == PCFX_INTERLACE_WEAVE) {
        copy_rows(d, s, pitch, row_bytes, h);
    }
    else if(mode == PCFX_INTERLACE_BOB) {
        bob_field_rows(d, s, pitch, row_bytes, h, parity);
    }
    else if(mode == PCFX_INTERLACE_RAW) {
        for(unsigned y = 0; y < h; ++y) {
            uint8_t *out = d + (size_t)y * pitch;
            if((y & 1u) == parity) memcpy(out, s + (size_t)y * pitch, row_bytes);
            else {
                memset(out, 0, row_bytes);
                /* Opaque black scanline. SDL3 may otherwise blend an
                   alpha-zero RGBA row with the window clear color. */
                if(bpp == 4) for(size_t x = 3; x < row_bytes; x += 4) out[x] = 255;
            }
        }
    } else {
        /* Motion-adaptive: field-matched weave for 240-line field-repeated
           content; tile motion-adaptive bob for real 480i field motion. */
        const FieldClass fc = classify_field_pair(state, s, pitch, w, h, bpp, parity);
        if(fc.kind == FC_STATIC || fc.kind == FC_PROG_NEXT)
            copy_rows(d, s, pitch, row_bytes, h);
        else if(fc.kind == FC_PROG_PREV)
            copy_field_pair(d, state->previous[parity], s, pitch, row_bytes, h, parity);
        else
            adaptive_present(state, d, s, pitch, w, h, bpp, parity, fc.scene_cut);
    }

    guard_right_edge(d, pitch, w, max_w, h, bpp);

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
    for(unsigned y = parity; y < h; y += 2u)
        memcpy(state->previous[parity] + (size_t)y * pitch,
               s + (size_t)y * pitch, row_bytes);
    state->seen_mask |= 1u << parity;
}

void pcfx_interlace_present(PCFXInterlaceState *state, void *dst, const void *src,
                            size_t pitch, unsigned h, unsigned bpp,
                            int row, int odd, PCFXInterlaceMode mode)
{
    if(!bpp) return;
    pcfx_interlace_present_width(state, dst, src, pitch, (unsigned)(pitch / bpp),
                                 h, bpp, row, odd, mode);
}
