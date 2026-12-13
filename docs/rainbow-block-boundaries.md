# RAINBOW physical block boundaries and trailing rescale controls

Both `rainbow_accurate.c` and `rainbow_fast.c` count the discarded stuffing byte
in an entropy `FF 00` pair. A terminal `FF` cannot fetch beyond the entropy
budget. The existing parser subtraction of two bytes is retained: MPCONV's
declared data length includes a two-byte inner dummy, following the aligned
entropy, and excludes the four-byte header. Three further zero guard words lie
outside that declared data length.

The column decoder nevertheless reads the inner dummy like the rest of the
entropy: the chip decodes every byte the size field declares. Not every
encoder leaves those two bytes empty. In Return to Zork's opening FMV, and in
some Queen of Queens strips, the last Huffman codes of a block end inside them
(`... FF 00 | C0 00`; one Zork strip needs 659 bits for column 15 where 657
come before the dummy). Counting them out made those blocks overrun, and the
page-9 INVALID rule then showed each one as a black 16-line bar for one video
frame; Mednafen reads them and shows the strips. Page 9's "short" and
"zeros" strips are still INVALID: they run out hundreds of bytes early, not
inside the dummy.

After decoding 16 macroblock columns, both backends consume complete DC-Y
`0x10..0x1F` rescale controls before chroma processing. The drain accepts already
buffered bits even when no physical bytes remain, but never reads outside the
budget. A separate count of real buffered bits prevents the ordinary decoder's
underflow zero-fill from completing an otherwise truncated control. The drain also
ignores bits that came from the inner dummy, so a short `11111` tail plus the
dummy's zeros cannot become the scale-0 opcode either.

In-strip and trailing controls share the same qtable rescale helper. UV DC
continues to use `base >> 2` independently of scale. Null-run colour, IDCT,
palette/RLE decoding, registers, and savestate format are unchanged.

Evidence supplied in the parent workspace:

- `rainbow_findings/RAINBOW_trailing_rescale_bug.txt`, Paul Daniel's QoQ/hardware
  investigation: discarded trailing rescale controls leave stale quantizers.
- `rainbow_findings/MPCONV_RAINBOW_IMPLEMENTATION.md`, sections 2 and 3: stored
  byte counts, inner dummy, buffer-aware bounded tail parsing, and both backends.
- `rainbow_findings/OFFICIAL_SDK_RAINBOW_NOTES.md`: HuC6272 transport guards.

No build or tests were run for this change, as requested by the user. Their
pending checks are both backends, QoQ Disc B scenario FMV, null-heavy portraits
and stills, BIOS/menus, palette/RLE scenes, and streams with stuffed bytes or
truncated tail controls. Compare each backend against its own baseline; their
IDCT results need not be identical. Doom's matching encoder change is in the
separate sibling `doom-pcfx` repository.
