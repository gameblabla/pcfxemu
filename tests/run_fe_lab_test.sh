#!/bin/sh
# FE_game KRAM lab regression (pinned to the console's photos of 2026-11-29).  Needs FE_game's lab disc
# (make -C pcfx lab in FE_game, or FE_LAB_DIR) and a BIOS.  See tests/fe_lab_test.py.
set -eu
cd "$(dirname "$0")/.."
make -f Makefile.headless -j"$(nproc)" >/dev/null
exec python3 tests/fe_lab_test.py "$@"
