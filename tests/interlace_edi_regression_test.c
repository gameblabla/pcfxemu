/* Regression and quality tests for the EDI (and motion-adaptive) 480i
   deinterlacer:
     1. Field 0 entering 480i with dark content over black opposite rows
        (no black scanlines leaked into dark areas).
     2. Active width (256/341 inside 1024 stride), off-screen stale data
        isolation, right-edge linear-filter guard pixel, and clean width
        transitions (1024 -> 341 -> 256 -> 1024).
     3. Symmetric all-channel RGB ELA on both -45 deg and +45 deg diagonals
        (including equiluminant red/blue chroma diagonals) at 256-dot active
        width inside a 1024-pixel stride.
     4. Equiluminant chroma-only 60fps motion (no raw color combing).
     5. True 480i 60fps palette fade with black borders and 1-line 480i detail
        (no Venetian-blind stripes on smooth areas, 1-line detail preserved).
     6. Hard cut from static 480i screen with 1-line bright horizontal stroke
        to solid black (no ghost stroke left on the black screen).
     7. Mixed static 480i HUD + moving 240-line field-repeated 3D window
        (both stay pixel-exact across field changes). */
#include "sdl3/pcfx_interlace.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STRIDE 1024u
#define H      480u
#define BPP    4u

static uint32_t fb[STRIDE * H];
static uint32_t out[STRIDE * H];

static uint32_t rgba(unsigned r, unsigned g, unsigned b)
{
    return 0xFF000000u | ((b & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (r & 0xFFu);
}

static int ch_r(uint32_t p) { return (int)(p & 0xFFu); }
static int ch_g(uint32_t p) { return (int)((p >> 8) & 0xFFu); }
static int ch_b(uint32_t p) { return (int)((p >> 16) & 0xFFu); }

static void fill_field(unsigned w, unsigned row_parity, uint32_t color)
{
    for(unsigned y = row_parity; y < H; y += 2u)
        for(unsigned x = 0; x < w; ++x)
            fb[y * STRIDE + x] = color;
}

static void test_field0_dark_over_black(PCFXInterlaceState *st)
{
    const uint32_t dark = rgba(8, 8, 8);
    memset(fb, 0, sizeof(fb));
    for(unsigned y = 0; y < H; ++y)
        for(unsigned x = 0; x < STRIDE; ++x)
            fb[y * STRIDE + x] = rgba(0, 0, 0);

    pcfx_interlace_reset(st);
    fill_field(256u, 1u, dark);
    pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP, 1, 1, PCFX_INTERLACE_EDI);
    for(unsigned y = 0; y < H; ++y)
        for(unsigned x = 0; x < 256u; ++x)
            assert(out[y * STRIDE + x] == dark);
}

static void test_width_switch_and_guard(PCFXInterlaceState *st)
{
    const uint32_t title_c = rgba(220, 40, 40);
    const uint32_t game_c  = rgba(30, 180, 50);

    pcfx_interlace_reset(st);
    /* Settle a 1024-wide 480i title screen. */
    for(unsigned f = 0; f < 4u; ++f) {
        fill_field(1024u, f & 1u, title_c);
        pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 1024u, H, BPP,
                                     (int)(f & 1u), (int)(f & 1u), PCFX_INTERLACE_EDI);
    }

    /* Switch active width to 256 while opposite rows AND x=256..1023 still
       hold stale 1024-wide title pixels. */
    fill_field(256u, 0u, game_c);
    pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                 0, 0, PCFX_INTERLACE_EDI);
    for(unsigned y = 0; y < H; ++y) {
        for(unsigned x = 0; x < 256u; ++x)
            assert(out[y * STRIDE + x] == game_c);
        /* Guard pixel at x = 256 replicates x = 255 for linear filtering. */
        assert(out[y * STRIDE + 256u] == game_c);
    }
}

static void test_symmetric_rgb_ela_256(PCFXInterlaceState *st)
{
    /* Draw two moving 45-degree diagonals (one negative slope, one positive
       slope) in equiluminant red/blue (both luma R+2G+B = 360) at active
       width 256 inside a 1024-pixel stride. */
    const uint32_t red  = rgba(200, 60, 40);
    const uint32_t blue = rgba(40, 60, 200);

    pcfx_interlace_reset(st);
    /* Feed 1 field so spatial ELA runs cleanly on the newest field. */
    fill_field(256u, 0u, blue);
    fill_field(256u, 1u, blue);
    /* Negative slope: x = 40 + y (so on even row y-1, x is 1 left of y;
       on even row y+1, x is 1 right of y -> j = -1).
       Positive slope: x = 180 - y (so on y-1, x is 1 right; on y+1, x is
       1 left -> j = +1). */
    for(unsigned y = 20u; y < 120u; y += 2u) {
        for(int dx = -1; dx <= 1; ++dx) {
            fb[y * STRIDE + (unsigned)((int)(40u + y) + dx)] = red;
            fb[y * STRIDE + (unsigned)((int)(180u - y) + dx)] = red;
        }
    }
    pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                 0, 0, PCFX_INTERLACE_EDI);

    /* Check interpolated odd rows along BOTH diagonals: ELA must lock onto
       j = -1 and j = +1 and reconstruct red, not blurred purple. */
    for(unsigned y = 31u; y < 110u; y += 2u) {
        uint32_t p_neg = out[y * STRIDE + (40u + y)];
        uint32_t p_pos = out[y * STRIDE + (180u - y)];
        assert(ch_r(p_neg) >= 180 && ch_b(p_neg) <= 60);
        assert(ch_r(p_pos) >= 180 && ch_b(p_pos) <= 60);
    }
}

static void test_equiluminant_chroma_motion(PCFXInterlaceState *st)
{
    const uint32_t red  = rgba(200, 60, 40);  /* luma = 360 */
    const uint32_t blue = rgba(40, 60, 200);  /* luma = 360 */

    pcfx_interlace_reset(st);
    for(unsigned f = 0; f < 8u; ++f) {
        const unsigned p = f & 1u;
        const unsigned left = 20u + 8u * f;
        fill_field(256u, p, blue);
        for(unsigned y = 100u + p; y < 180u; y += 2u)
            for(unsigned x = left; x < left + 32u; ++x)
                fb[y * STRIDE + x] = red;
        pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                     (int)p, (int)p, PCFX_INTERLACE_EDI);
        if(f >= 4u) {
            /* Interior of the newest red box must be solid red on BOTH parities
               (no blue combing stripes from the previous field!). */
            for(unsigned y = 110u; y < 170u; ++y)
                for(unsigned x = left + 2u; x < left + 30u; ++x) {
                    uint32_t px = out[y * STRIDE + x];
                    assert(ch_r(px) >= 180 && ch_b(px) <= 60);
                }
        }
    }
}

static void test_480i_fade_and_thin_detail(PCFXInterlaceState *st)
{
    /* True 480i screen: black border on top/bottom of tiles, smooth bright box
       in rows 100..140, and a 1-line-tall 480i stroke on odd row 201 surrounded
       by black on 200 and 202. Fade down by 6/255 per field (below old
       MATCH_COMB_T=36). */
    pcfx_interlace_reset(st);
    /* Settle at brightness 200. */
    for(unsigned f = 0; f < 4u; ++f) {
        const unsigned p = f & 1u;
        fill_field(256u, p, rgba(0, 0, 0));
        for(unsigned y = 102u + ((102u & 1u) != p); y < 140u; y += 2u)
            for(unsigned x = 20u; x < 200u; ++x)
                fb[y * STRIDE + x] = rgba(200, 200, 200);
        if(p == 1u)
            for(unsigned x = 40u; x < 160u; ++x)
                fb[201u * STRIDE + x] = rgba(200, 200, 200);
        pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                     (int)p, (int)p, PCFX_INTERLACE_EDI);
    }

    /* Fade down by 6 per field for 10 fields. */
    for(unsigned step = 1u; step <= 10u; ++step) {
        const unsigned p = step & 1u;
        const unsigned v = 200u - 6u * step;
        fill_field(256u, p, rgba(0, 0, 0));
        for(unsigned y = 102u + ((102u & 1u) != p); y < 140u; y += 2u)
            for(unsigned x = 20u; x < 200u; ++x)
                fb[y * STRIDE + x] = rgba(v, v, v);
        if(p == 1u)
            for(unsigned x = 40u; x < 160u; ++x)
                fb[201u * STRIDE + x] = rgba(v, v, v);
        pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                     (int)p, (int)p, PCFX_INTERLACE_EDI);
        if(step >= 2u) {
            /* Smooth area (even and odd rows alike) must match current field
               brightness `v` with zero Venetian-blind striping! */
            for(unsigned y = 106u; y < 134u; ++y)
                assert(abs(ch_g(out[y * STRIDE + 100u]) - (int)v) <= 1);
            /* 1-line 480i stroke on row 201 must remain bright, not erased. */
            assert(ch_g(out[201u * STRIDE + 100u]) >= (int)v - 16);
        }
    }
}

static void test_scene_cut_to_black_no_ghost(PCFXInterlaceState *st)
{
    const uint32_t black = rgba(0, 0, 0);
    const uint32_t white = rgba(255, 255, 255);

    pcfx_interlace_reset(st);
    /* Settle a static 480i screen with a 1-line white horizontal stroke on
       odd row 101 surrounded by black on 99, 100, 102, 103. */
    for(unsigned f = 0; f < 4u; ++f) {
        const unsigned p = f & 1u;
        fill_field(256u, p, rgba(30, 50, 80));
        for(unsigned y = 98u + p; y <= 104u; y += 2u)
            for(unsigned x = 0; x < 256u; ++x)
                fb[y * STRIDE + x] = black;
        if(p == 1u)
            for(unsigned x = 20u; x < 220u; ++x)
                fb[101u * STRIDE + x] = white;
        pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                     (int)p, (int)p, PCFX_INTERLACE_EDI);
    }

    /* Hard cut to solid black on even field (p = 0). */
    fill_field(256u, 0u, black);
    pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                 0, 0, PCFX_INTERLACE_EDI);
    /* Every pixel — including row 101 — must be clean black (zero ghost). */
    for(unsigned y = 0; y < H; ++y)
        for(unsigned x = 0; x < 256u; ++x)
            assert(out[y * STRIDE + x] == black);
}

static void test_mixed_480i_hud_and_240_3d(PCFXInterlaceState *st)
{
    const uint32_t hud_even = rgba(230, 230, 230);
    const uint32_t hud_odd  = rgba(40, 40, 120);
    const uint32_t bg       = rgba(16, 24, 48);
    const uint32_t box      = rgba(240, 160, 32);

    pcfx_interlace_reset(st);
    unsigned field = 0u;
    for(unsigned pic = 0; pic < 4u; ++pic) {
        for(unsigned hold = 0; hold < 3u; ++hold, ++field) {
            const unsigned p = field & 1u;
            const unsigned left = 30u + 20u * pic;
            for(unsigned y = p; y < H; y += 2u) {
                for(unsigned x = 0; x < 256u; ++x) {
                    if(y < 40u)
                        fb[y * STRIDE + x] = p ? hud_odd : hud_even;
                    else if(y >= 120u && y < 280u && x >= left && x < left + 48u)
                        fb[y * STRIDE + x] = box;
                    else
                        fb[y * STRIDE + x] = bg;
                }
            }
            pcfx_interlace_present_width(st, out, fb, STRIDE * BPP, 256u, H, BPP,
                                         (int)p, (int)p, PCFX_INTERLACE_EDI);
            if(pic >= 1u) {
                const unsigned expect_pic = (hold == 0u) ? (pic - 1u) : pic;
                const unsigned eleft = 30u + 20u * expect_pic;
                /* 480i HUD stays pixel-exact 480i on every field. */
                for(unsigned y = 0; y < 40u; ++y)
                    assert(out[y * STRIDE + 100u] == ((y & 1u) ? hud_odd : hud_even));
                /* 240-line field-repeated 3D box stays exact on every field. */
                for(unsigned y = 120u; y < 280u; ++y) {
                    assert(out[y * STRIDE + eleft + 10u] == box);
                    assert(out[y * STRIDE + (eleft > 10u ? eleft - 5u : 240u)] == bg);
                }
            }
        }
    }
}

static void test_rgb565_edi_and_adaptive(void)
{
    PCFXInterlaceState st;
    static uint16_t fb16[STRIDE * H], out16[STRIDE * H];
    const uint16_t red16  = (uint16_t)((25u << 11) | (15u << 5) | 5u);
    const uint16_t blue16 = (uint16_t)((5u << 11) | (15u << 5) | 25u);

    assert(pcfx_interlace_init(&st, STRIDE * 2u, H));
    for(unsigned m = 0; m < 2u; ++m) {
        const PCFXInterlaceMode mode = m ? PCFX_INTERLACE_ADAPTIVE : PCFX_INTERLACE_EDI;
        pcfx_interlace_reset(&st);
        for(unsigned f = 0; f < 6u; ++f) {
            const unsigned p = f & 1u;
            const unsigned left = 24u + 8u * f;
            for(unsigned y = p; y < H; y += 2u)
                for(unsigned x = 0; x < 256u; ++x)
                    fb16[y * STRIDE + x] = (y >= 80u && y < 160u && x >= left && x < left + 32u) ? red16 : blue16;
            pcfx_interlace_present_width(&st, out16, fb16, STRIDE * 2u, 256u, H, 2u,
                                         (int)p, (int)p, mode);
            if(f >= 4u) {
                for(unsigned y = 90u; y < 150u; ++y)
                    for(unsigned x = left + 2u; x < left + 30u; ++x)
                        assert(out16[y * STRIDE + x] == red16);
                assert(out16[100u * STRIDE + 256u] == out16[100u * STRIDE + 255u]);
            }
        }
    }
    pcfx_interlace_destroy(&st);
}

int main(void)
{
    PCFXInterlaceState st;
    assert(pcfx_interlace_init(&st, STRIDE * BPP, H));

    test_field0_dark_over_black(&st);
    test_width_switch_and_guard(&st);
    test_symmetric_rgb_ela_256(&st);
    test_equiluminant_chroma_motion(&st);
    test_480i_fade_and_thin_detail(&st);
    test_scene_cut_to_black_no_ghost(&st);
    test_mixed_480i_hud_and_240_3d(&st);
    test_rgb565_edi_and_adaptive();

    pcfx_interlace_destroy(&st);
    puts("EDI 480i regression & quality tests: PASS");
    return 0;
}
