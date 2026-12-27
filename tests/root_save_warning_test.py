"""Run tiny V810 BIOS file requests in pcfx-headless, without game media."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile

EMU = os.environ.get("PCFXEMU", Path(__file__).resolve().parents[1] / "pcfx-headless")
WARNING = "WARNING : FILE SAVED AT ROOT, BIOS CANNOT DELETE SUCH A FILE"


def check(directory, path, expected, *, function=7, flags=0x603, enabled=True,
          entry=0xFFF00008):
    # Load r6 (path at $8020), r7 (flags), r10 (function), JAL, then loop.
    # No filesystem init needed. Even failed open attempts should warn.
    disp = entry - 0x8000 - 16
    code = struct.pack("<12H", 0xBCC0, 1, 0xA0C6, 0x8020,
                       0xA0E0, flags, 0xA140, function,
                       0xAC00 | ((disp >> 16) & 0x3FF), disp & 0xFFFF,
                       0xA800, 0)
    game = directory / "check.pcfxboot"
    game.write_bytes(code.ljust(32, b"\0") + path.encode() + b"\0")
    env = dict(os.environ, PCFX_HLE_BIOS="1")
    env.pop("PCFX_WARN_ROOT_SAVE", None)
    if not enabled:
        env["PCFX_WARN_ROOT_SAVE"] = "0"
    result = subprocess.run([EMU, "--save-dir", directory, "--frames", "1", game],
                            env=env, capture_output=True, text=True, check=True)
    assert result.stderr.splitlines().count(WARNING) == expected, (path, result.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for volume in ("/SRAM", "/CARD"):
            file = volume + "/SAVE.DAT"
            check(root, file, 1)
            # libpcfx jumps directly to the retail dispatcher.
            check(root, file, 1, entry=0xFFF5A000)
            check(root, file, 0, entry=0xFFF5A000, enabled=False)
            check(root, file, 0, enabled=False)
            check(root, file, 0, flags=1)  # load
            check(root, file, 0, function=13)  # delete
            check(root, volume + "/GAME", 0, function=15)  # mkdir
            check(root, volume + "/GAME/SAVE.DAT", 0)
