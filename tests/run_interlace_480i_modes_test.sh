#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
cc -std=c11 -Wall -Wextra -Werror -I. \
 tests/interlace_480i_modes_test.c sdl3/pcfx_interlace.c -o /tmp/pcfxemu-interlace-480i-test
/tmp/pcfxemu-interlace-480i-test
rm -f /tmp/pcfxemu-interlace-480i-test
