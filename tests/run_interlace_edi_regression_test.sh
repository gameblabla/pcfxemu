#!/bin/sh
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=/tmp/pcfx_interlace_edi_regression_test
cc -O2 -Wall -Wextra -Werror -I"$ROOT" \
   "$ROOT/tests/interlace_edi_regression_test.c" \
   "$ROOT/sdl3/pcfx_interlace.c" -o "$BIN"
"$BIN"
rm -f "$BIN"
