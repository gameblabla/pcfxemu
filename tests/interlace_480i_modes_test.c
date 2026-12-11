/* The Windows frontends run the shared deinterlacer on a 512x480, 32-bit
   framebuffer.  Check every mode at that geometry with a static 480i picture:
   weave-style modes must keep both field parities, bob uses the newest field,
   and raw blacks the parity the newest field does not own. */
#include "sdl3/pcfx_interlace.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define W 512u
#define H 480u
#define BPP 4u

static uint32_t src[W * H], dst[W * H];

int main(void)
{
    PCFXInterlaceState st;
    const uint32_t even = 0xFFAABBCCu, odd = 0xFF112233u;

    assert(pcfx_interlace_init(&st, W * BPP, H));
    for(int mode = 0; mode < PCFX_INTERLACE_MODE_COUNT; ++mode) {
        pcfx_interlace_reset(&st);
        for(unsigned y = 0; y < H; ++y)
            for(unsigned x = 0; x < W; ++x)
                src[y * W + x] = (y & 1u) ? odd : even;
        /* Four fields, odd first as C6261 2.6 specifies.  The odd field is on
           the lower rows unless PCFXEMU_ODD_FIELD_TOP=1. */
        for(int f = 0; f < 4; ++f) {
            int is_odd = f & 1;
            pcfx_interlace_present(&st, dst, src, W * BPP, H, BPP,
                                   is_odd, is_odd, (PCFXInterlaceMode)mode);
        }
        switch(mode) {
            case PCFX_INTERLACE_BOB:
                assert(dst[10 * W] == odd && dst[11 * W] == odd);
                break;
            case PCFX_INTERLACE_RAW:
                assert(dst[10 * W] == 0xFF000000u && dst[11 * W] == odd);
                break;
            default:
                assert(dst[10 * W] == even && dst[11 * W] == odd);
                break;
        }
    }
    pcfx_interlace_destroy(&st);
    puts("win32 512x480 deinterlace modes: PASS");
    return 0;
}
