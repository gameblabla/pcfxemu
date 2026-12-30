# PCFXemu by Gameblabla

This is an improved fork of Mednafen, aiming for accuracy and testing,
mostly aimed for helping me develop my own homebrew games for the PC-FX.

Features :
- World's first PC-FXGA emulator (for the 2 games + numerous homebrew games that can leverage the hardware)
- Entirely C-based
- Webassembly version that does not leverage Emscripten (no annoying startup time)
- Many accuracy improvements, useful in particular for homebrew games, but also applies to a few commercial games that may run too fast.
- Has a headless mode and can be ported to other devices

## Backup save warning

By default, `pcfx-headless` prints a warning to stderr when a game asks the BIOS
to open a file for writing directly under `/SRAM` or `/CARD`. The BIOS save
manager cannot delete loose files. Create a game directory first and save to
a path such as `/SRAM/MYGAME/SAVE.DAT`. The warning leaves the operation
unchanged. Set `PCFX_WARN_ROOT_SAVE=0` to silence it.

## Illegal colors

The HuC6261's Y, U and V can say colors that red, green and blue in 0 to 255 cannot
(red 386, for example). An emulator or an LCD clamps them, but a console sends them
out as they are, and on CRTs they smear over their neighbours. `pcfx-headless` looks
for them in what is on screen (cellophane and RAINBOW included, not the HuC6273's own
pixels) and reports on stderr: a warning at the first frame that has any, and at the
end how many, the worst one with its frame, place and layer, and those shown the most.
The picture and the exit status do not change. `--ignore-illegal-colors` switches it off.

# TODO

- Android version
- HLE BIOS (there's some portions already for PC-FXGA games)
- Proper windowed debugger for Windows. There's quite a lot already in the headless build but it's more targeted towards homebrew
- SDL3 version should get a proper Imgui interface + AppImage for Linux
- Redo/remove some of the provided tests for headless mode, some are now broken
- Allowing cartridge boot of binary executables (as used for PCFXUploader for instance and related), namely the PCFXBoot images.
- MCP Server for AI tools, like GearSystem. There's a headless mode that can do some things but not as flexible
- A proper Qt-like UI, for those that neither like the Web or the basic SDL3 ui.
