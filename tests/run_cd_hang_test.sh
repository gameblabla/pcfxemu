#!/bin/sh
# Builds and runs the test of the CD drive that stops answering (docs/cd-hang.md) against the headless objects.
set -eu
cd "$(dirname "$0")/.."
make -f Makefile.headless -j"$(nproc)" >/dev/null
B=build/headless-RGBA8888
OBJS=$(ls $B/*.o | grep -v pcfx_headless_cli.o | tr '\n' ' ')
cc -O1 -g -DLSB_FIRST -DPCFX_HEADLESS -DWANT_32BPP -DFRONTEND_SUPPORTS_RGBA8888 -DWANT_STEREO_SOUND -I. -Imednafen -Imednafen/pcfx -Imednafen/cdrom -Imednafen/sound \
   -std=gnu11 -o /tmp/cd-hang-test tests/cd_hang_test.c $OBJS -lm -lz -lpthread 2>&1 | grep -v "^$" || true
# It expects an answer to SEL at once.
PCFXEMU_SEL_BSY_US=0,0 /tmp/cd-hang-test
