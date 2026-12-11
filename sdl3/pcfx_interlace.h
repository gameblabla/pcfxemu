#ifndef PCFX_SDL3_INTERLACE_H
#define PCFX_SDL3_INTERLACE_H

#include <stddef.h>
#include <stdint.h>

/* These are DISPLAY filters only. TETSU field order and emulated KRAM are not modified. */
typedef enum PCFXInterlaceMode {
    PCFX_INTERLACE_WEAVE = 0,      /* newest odd + even rows, temporal combing possible */
    PCFX_INTERLACE_BOB = 1,        /* current field, each line at its own height and repeated on the line below */
    PCFX_INTERLACE_RAW = 2,        /* current physical field, opposite rows black */
    PCFX_INTERLACE_ADAPTIVE = 3,   /* field-matched weave; bob tiles in real field motion */
    PCFX_INTERLACE_PAIR_LOCK = 4,  /* present only completed odd/even pairs */
    PCFX_INTERLACE_EDI = 5         /* field-matched weave; edge-directed (YADIF-style) interpolation in real field motion */
} PCFXInterlaceMode;
#define PCFX_INTERLACE_MODE_COUNT 6

typedef struct PCFXInterlaceState {
    uint8_t *previous[2];         /* previous frame of EACH field parity */
    size_t pitch_bytes;
    unsigned height;
    unsigned seen_mask;
    uint8_t *pair_pending;         /* accumulate actual current field rows */
    uint8_t *pair_complete;        /* last completed two-parity picture */
    unsigned pair_mask;
    unsigned pair_valid;
    uint8_t *older[2];            /* the field of each parity before previous[] */
    unsigned older_mask;
    int16_t *edi_rows;            /* EDI scratch: unpacked RGB rows */
    uint8_t *match_map;           /* field-match decision per tile */
    unsigned match_cols, match_rows;
    unsigned match_use_prev;      /* this output shows the previous pair (B + P) */
} PCFXInterlaceState;

const char *pcfx_interlace_mode_name(PCFXInterlaceMode mode);
int pcfx_interlace_init(PCFXInterlaceState *state, size_t pitch_bytes, unsigned height);
void pcfx_interlace_reset(PCFXInterlaceState *state);
void pcfx_interlace_destroy(PCFXInterlaceState *state);

/* dst must not alias src; pitch must include horizontal padding. Supports RGB565
   and 32-bit RGB(A), with alpha in the high byte of the native pixel. The
   state must be updated exactly ONCE per newly emulated field, never per UI
   redraw; pcfx_interlace_present() saves the newest field for comparisons.
   row: the framebuffer rows the newest field's lines are on (0 even, 1 odd:
   pcfx_headless_video_last_field_row()); odd: it is the odd field (TETSU SR
   bit 14), the first of a pair in time. */
void pcfx_interlace_present(PCFXInterlaceState *state, void *dst, const void *src,
                            size_t pitch_bytes, unsigned height, unsigned bytes_per_pixel,
                            int row, int odd, PCFXInterlaceMode mode);

/* Bob: the field on rows of parity `row` at its own height, each line also on
   the output line below it (the field's top line also above it when row = 1).
   Static 480i content keeps its place; a thin line flickers as on a CRT. */
void pcfx_bob_field(void *dst, const void *src, size_t pitch_bytes,
                    unsigned output_height, int row);
#endif
