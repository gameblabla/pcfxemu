#!/usr/bin/env python3
"""pcfx-headless: --elf names, --clock-word, WHEN / UNTIL / + lines, --stop-when, --print, --sheet, --profile-split and the --profile-* counters.
headless_tools_test.py EMULATOR PROFILER_EMULATOR LLVM_BIN BIOS_DIR
The program counts fields in 'ticks' (one per pass, a pass is ~4 fields), copies the pad to 'pad' and keeps the passes with B down in 'held'."""
import re, subprocess, sys, tempfile
from pathlib import Path
EMU, PROF, LLVM, BIOS = sys.argv[1:5]
SRC = """
 .globl _start, _ticks, _pad, _held, _wait
_start:
 movhi 1, r0, r10
 st.w r0, 0[r10]
 st.w r0, 4[r10]
 st.w r0, 8[r10]
loop:
 movhi 2, r0, r11
_wait:
 ld.w 12[r10], r12
 add -1, r11
 bne _wait
 movea 5, r0, r12
 out.h r12, 0x0[r0]
1: in.h 0x0[r0], r12
 andi 1, r12, r0
 bne 1b
 in.h 0x40[r0], r12
 st.w r12, 4[r10]
 andi 2, r12, r0
 be 2f
 ld.w 8[r10], r13
 add 1, r13
 st.w r13, 8[r10]
2: ld.w 0[r10], r13
 add 1, r13
 st.w r13, 0[r10]
 jr loop
 .bss
_ticks: .space 4
_pad: .space 4
_held: .space 4
 .space 4
"""
w = Path(tempfile.mkdtemp()); bad = 0
def sh(*a): subprocess.run([str(x) for x in a], check=True)
(w / "t.S").write_text(SRC)
sh(LLVM + "/clang", "--target=v810-unknown-pcfx", "-c", w / "t.S", "-o", w / "t.o")
sh(LLVM + "/ld.lld", "--image-base=0", "-Ttext=0x8000", "-Tbss=0x10000", "-e", "_start", w / "t.o", "-o", w / "t.elf")
sh(LLVM + "/llvm-objcopy", "-O", "binary", "-j", ".text", w / "t.elf", w / "t.bin")
def run(*opts, keys="", emu=EMU, frames=400):
    (w / "c").write_text(keys)
    r = subprocess.run([str(x) for x in (emu, "--bios-dir", BIOS, "--save-dir", w, "--pcfxboot", "--elf", w / "t.elf", "--commands", w / "c", "--frames", frames, *opts, w / "t.bin")], capture_output=True, text=True)
    return r.returncode, {m[0]: int(m[1]) for m in re.findall(r"^(\w+) 0x\w+: (\d+)$", r.stdout, re.M)}, r.stdout + r.stderr
def check(what, ok, more=""):
    global bad; bad |= not ok; print(("ok    " if ok else "WRONG ") + what, more if not ok else "")
P = ("--print", "ticks", "--print", "held", "--print", "_pad")
rc, v, o = run(*P); check("names, --print", rc == 0 and v.get("ticks", 0) > 20 and v["held"] == 0, o)
rc, v, o = run("--clock-word", "ticks", *P, keys="10 B\n16 NONE\n"); check("--clock-word: held for 6 passes", v["held"] == 6, o)
rc, v, o = run("--stop-when", "ticks", ">=", "12", *P); check("--stop-when reached", rc == 0 and v["ticks"] == 12, o)
rc, v, o = run("--stop-when", "ticks", ">=", "12", "--stop-when", "held", "==", "1", *P); check("--stop-when, both: not reached is 3", rc == 3 and "not reached" in o, o)
rc, v, o = run("--stop-when", "ticks", "==", "20", *P, keys="WHEN ticks == 5 B\n+60 NONE\n"); check("WHEN, +", 3 <= v["held"] < 20 and v["_pad"] & 2 == 0, o)
rc, v, o = run("--stop-when", "ticks", "==", "40", *P, keys="UNTIL held >= 3 EVERY 30 HOLD 12 B\n"); check("UNTIL stops pressing", 3 <= v["held"] <= 5 and v["_pad"] == 0, o)
rc, v, o = run(keys="WHEN nothing == 5 B\n"); check("an unknown name is refused", rc == 2 and "no such symbol" in o, o)
rc, v, o = run("--profile-split", "ticks", "--split-csv", w / "s.csv", "--worst-state", w / "worst.st", "--sheet", "1,5,9", w / "sheet.png")
rows = (w / "s.csv").read_text().split()[1:]; check("--profile-split, --worst-state, --sheet", len(rows) > 10 and (w / "worst.st").stat().st_size > 1e6 and (w / "sheet.png").read_bytes()[:4] == b"\x89PNG", o)
rc, v, o = run("--profile-top", "5"); check("--profile-top needs the profiler build", rc == 2, o)
rc, v, o = run("--profile-top", "5", "--profile-range", "10-29", emu=PROF)
m = re.search(r"profile: 20 fields from 10, (\d+) cycles", o); check("--profile-top", bool(m) and abs(int(m[1]) / 20 / 357955 - 1) < 0.01 and "_wait" in o, o)
sys.exit(1 if bad else 0)
