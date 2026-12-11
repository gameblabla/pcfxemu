#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
out="${TMPDIR:-/tmp}/pcfxemu-interlace-field-match-test"
cc -std=c11 -O2 -Wall -Wextra -Werror -I. \
 tests/interlace_field_match_test.c sdl3/pcfx_interlace.c -o "$out"
"$out"
rm -f "$out"
