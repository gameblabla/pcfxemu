#!/bin/sh
# Official PC-FX / PC-FXGA game regression suite (skips any disc not present on host).
# Env: PCFX_GAMES_DIR, PCFX_STATES_DIR, PCFX_BIOS_DIR
set -eu
cd "$(dirname "$0")/.."
make -f Makefile.headless -j"$(nproc)" >/dev/null
exec python3 tests/official_games_test.py "$@"
