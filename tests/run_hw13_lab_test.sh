#!/bin/sh
# DIAG12 hardware labs K16..K19 regression (pinned to the console's photos).  Needs the v810 toolchain, the RAINBOW player sources and a BIOS.
set -eu
cd "$(dirname "$0")/.."
make -f Makefile.headless -j"$(nproc)" >/dev/null
exec python3 tests/hw13_lab_test.py "$@"
