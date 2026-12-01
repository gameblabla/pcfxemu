#!/bin/sh
# FE_game hardware test disc regression (page 7 pinned to the console's photos).  FE_HWT_DIR = folder with fe_hwtest.cue.
set -eu
cd "$(dirname "$0")/.."
make -f Makefile.headless -j"$(nproc)" >/dev/null
exec python3 tests/fe_hwt_page7_test.py "$@"
