/* Field matching in the motion-adaptive and EDI deinterlacers.

   A field-repeated picture (one 240-line picture scanned out in both fields,
   as N-nyuu's HuC6273 3D layer) that changes on one field must be shown as a
   whole picture on every output: the old one while the new one has reached
   only one parity, the new one once both fields carry it.  Neither mode may
   interpolate or comb it.  Field-rendered motion (every field a new picture)
   must still be interpolated from the newest field. */
#include "sdl3/pcfx_interlace.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define W 256u
#define H 480u
#define BPP 4u

static uint32_t fb[W * H], out[W * H];

/* Picture `k`: a bright square on a dark ground, moved 24 dots per picture,
   with a vertical gradient so a bad weave shows up. */
static uint32_t pic(unsigned k, unsigned line, unsigned x)
{
    const unsigned left = 40u + 24u * k;
    if(line >= 60u && line < 140u && x >= left && x < left + 64u)
        return 0xFF000000u | (0xF0u << 16) | ((0x80u + (line - 60u)) << 8) | 0x20u;
    return 0xFF101830u + (line / 8u);
}

/* Field of picture k into the framebuffer rows of parity `row`
   (framebuffer row 2*line + row carries 240-line picture line `line`). */
static void scan_field(unsigned k, unsigned row)
{
    for(unsigned line = 0; line < H / 2u; ++line)
        for(unsigned x = 0; x < W; ++x)
            fb[(2u * line + row) * W + x] = pic(k, line, x);
}

static int output_is_picture(unsigned k)
{
    for(unsigned y = 0; y < H; ++y)
        for(unsigned x = 0; x < W; ++x)
            if(out[y * W + x] != pic(k, y / 2u, x))
                return 0;
    return 1;
}

int main(void)
{
    static const PCFXInterlaceMode modes[] = { PCFX_INTERLACE_ADAPTIVE, PCFX_INTERLACE_EDI };
    PCFXInterlaceState st;
    assert(pcfx_interlace_init(&st, W * BPP, H));

    for(unsigned m = 0; m < 2; ++m) {
        unsigned k = 0, field = 0;
        pcfx_interlace_reset(&st);
        /* Settle on picture 0. */
        for(; field < 6; ++field) {
            scan_field(0, field & 1u);
            pcfx_interlace_present(&st, out, fb, W * BPP, H, BPP, (int)(field & 1u), (int)(field & 1u), modes[m]);
        }
        assert(output_is_picture(0));
        /* A new picture every 3 fields, so it starts on either parity. */
        for(unsigned step = 0; step < 6; ++step) {
            ++k;
            for(unsigned f = 0; f < 3; ++f, ++field) {
                scan_field(k, field & 1u);
                pcfx_interlace_present(&st, out, fb, W * BPP, H, BPP, (int)(field & 1u), (int)(field & 1u), modes[m]);
                if(f == 0) {
                    /* New picture on one parity only: the whole old picture. */
                    if(!output_is_picture(k - 1u)) { printf("%s: picture %u, first field not the old picture\n", pcfx_interlace_mode_name(modes[m]), k); return 1; }
                } else if(!output_is_picture(k)) {
                    printf("%s: picture %u, field %u not the new picture\n", pcfx_interlace_mode_name(modes[m]), k, f);
                    return 1;
                }
            }
        }

        /* Field-rendered motion: every field a new picture.  The output must
           follow the newest field (its own rows exact), not hold old pairs. */
        for(unsigned f = 0; f < 8; ++f, ++field) {
            ++k;
            scan_field(k, field & 1u);
            pcfx_interlace_present(&st, out, fb, W * BPP, H, BPP, (int)(field & 1u), (int)(field & 1u), modes[m]);
            if(f >= 2)
                for(unsigned line = 0; line < H / 2u; ++line) {
                    const unsigned y = 2u * line + (field & 1u);
                    assert(!memcmp(out + y * W, fb + y * W, W * BPP));
                }
        }
    }
    pcfx_interlace_destroy(&st);
    puts("field-matched adaptive/EDI deinterlace: PASS");
    return 0;
}
