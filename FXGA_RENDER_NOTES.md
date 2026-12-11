# PC-FXGA / HuC6273 first-pass renderer

This tree includes a first-stage PC-FXGA HuC6273/Aurora implementation for FARL/GMAKER titles, plus the headless build/API work used for validation.

The implementation is not cycle-accurate and not a complete Aurora renderer. It implements enough of the command/register path used by Same Game FX to pass hardware probing, run the command stream, play audio, and display the title/menu/gameplay paths with approximate 3D output.

Implemented HuC6273 areas include FIFO/CMT/readback/status/config behavior, PE/TE register writes and reads, 32 texture banks, 9-bit I/C texture conversion through the live VCE palette, fixed-point matrix command/copy paths used by FARL, put-image/fill paths, textured triangle list/strip rasterization, and overlay into the PC-FX video output.

BIOS and game images are intentionally not included. Place `pcfx.rom` in the selected `--bios-dir` and run PC-FX/PC-FXGA CUE/CHD media normally.


## Shading pass

This revision adds FARL/HuC6273 lighting support for the primitive formats exercised by Same Game FX. The renderer now parses vertex-normal and facet-normal triangle list/strip variants, transforms normals through the TE normal matrix, evaluates the two TE light vectors with the ambient/diffuse material registers, and applies the result to the I component of I/C colors and textures before VCE palette lookup. This keeps the implementation hardware-facing rather than using a final-frame darkening filter.

The lighting model is still approximate. It is deliberately biased toward the source texture intensity after comparing against S-Video capture, because directly multiplying Same Game's mid-intensity I/C texture words by the raw Lambert term produced cubes that were much darker than real hardware.

## Bully Off and GMAKER path

The HuC6273 path now keeps FARL's packed/CMT memory separate from the unpacked 9-bit texture plane, including the `0x80530000` write window. Matrix operations use the documented fixed-point formats and source/destination order; projected vertices retain clip-space values for perspective division and logical-region clipping. HuC6273 FIFO, TE, PE, sprite, and swap completion events advance from V810 timestamps.

Bully Off needs a few narrowly selected GMAKER paths while the general FARL projection remains active: the `0x14xx` high-intensity title glyphs use their title projection; bank-0 `0x0801` floor strips use the floor path; and `0x0801` playfield geometry uses a separate compact projection and depth handling for the car meshes. I5C4 material lighting preserves the palette hue. These paths improve the match to PC-FXGA output but remain an approximation of Aurora hardware.

## Conformance pass against the NEC device manual (C6273_2/3/5)

Checked against the original GMAKER `DOC/DEVICE` text (the English translation drops the packet and bit diagrams). Brought in line with the manual:

- Z buffer in NEC's device units everywhere: `zd = 65536 x zs + 65535`, 0x0000 farthest, 0xFFFF nearest. Polygons, Fill buffer, Put image, Read pixel, the PE clear Z value register and sprite Z values now share one scale (sprites used raw 16-bit Z against polygon Z stored as `zs x 32768`). Sprite ZCMP draws when sprite Z >= the buffer (it was strictly greater).
- PE target register: WBEN gates display and Z writes for every command; RBSEL selects the Z buffer for Read pixel. Read pixel from the texture buffer (option 1) is implemented.
- Fill buffer and Put image (to D/Z) write their Z value; Put image with D/Z pairs writes the Z values.
- Write TE register (source matrix[6]) loads all six Vertex test extrema; Vertex test (Misc option 1) is implemented.
- Poly line / line list: every packet layout (vertex, facet and default colour, with and without normals) is decoded; lines are transformed, rejected, Z clipped, clipped to the TE window, Z compared, lit, and coloured by the I-C rule (I interpolated, C of the last vertex). With BCE=1 a line whose two normals face -z is removed.
- TE control NNF reverses -z normals before lighting.
- Index colour mode uses the last vertex's colour for the whole primitive (it interpolated the colour words).
- Colour word 0 is an ordinary colour (it was treated as "use the default colour"); the default colour register keeps only its 12 valid bits (the bit-12 "FARL I5C4 selector" special case is gone); window scale and clip values of 0 are used as written (they fell back to defaults).
- Reset values: PE control ZCAT=1, target WBEN=11, mask and clear mask all ones, frame control SWV=1 BSL=10, clip window 0..255 x 0..239.
- Frame control BSL=11 does not switch buffers.

Not modelled yet (the frame buffer holds frontend pixels, not 16-bit D words): PE mask register, shadow (SDW/RSDW/SSFT), fog and dither, flash I/C, the overlay plane, Read pixel of the display buffer as a D word, WDM/C12M/OLEN taking effect only at the next swap, BSL 00/01 (treated as a swap). Still capture-fitted rather than documented: the lighting response curve, the specular exponent, the 0x0801 material path and the non-Z sprite Z write.

`tests/run_huc6273_doc_test.sh` drives these command paths through the FIFO.
