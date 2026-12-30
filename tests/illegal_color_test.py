"""Tiny V810 programs that show one colour (the HuC6261's backdrop): does pcfx-headless report the illegal ones, and only those?"""
import os
from pathlib import Path
import struct
import subprocess
import tempfile

EMU = os.environ.get("PCFXEMU", Path(__file__).resolve().parents[1] / "pcfx-headless")
WARNING = "WARNING : ILLEGAL COLORS ON SCREEN"


def program(word):
    code = []

    def out(port, value):
        # movea value, r0, r6; out.h r6, port[r0]
        code.extend((0xA0C0, value, 0xF4C0, port))

    for register, value in ((0, 0x0100), (1, 0), (2, word)):  # a layer on: the backdrop is palette entry 0
        out(0x300, register)
        out(0x304, value)
    code.extend((0xA800, 0))  # jr to itself
    return struct.pack(f"<{len(code)}H", *code)


def run(directory, word, *options):
    game = directory / "check.pcfxboot"
    game.write_bytes(program(word))
    shot = directory / "shot.png"
    result = subprocess.run([EMU, "--save-dir", directory, "--frames", "5", "--screenshot", shot, *options, "--pcfxboot", game],
                            env=dict(os.environ, PCFX_HLE_BIOS="1"), capture_output=True, text=True, check=True)
    return result.stderr, shot.read_bytes()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for word, rgb in ((0xFF8F, "R 412 G 175 B 255, 157 outside"), (0x0088, None), (0xFF88, None), (0x8088, None),
                          (0x00F8, "R 0 G -39 B 198, 39 outside"), (0x80F8, "R 128 G 89 B 326, 71 outside")):
            err, shot = run(root, word)
            assert err.count(WARNING) == (rgb is not None), (hex(word), err)
            assert ("Illegal colors: 1," in err) == (rgb is not None), (hex(word), err)
            if rgb:
                assert f"(palette word {word:04X}) = {rgb}" in err and "backdrop" in err, (hex(word), err)
                quiet, same = run(root, word, "--ignore-illegal-colors")
                assert "llegal" not in quiet and "ILLEGAL" not in quiet, quiet
                assert shot == same
    print("illegal_color_test: ok")
