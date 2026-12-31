#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
cc -O1 -g -ffunction-sections -fdata-sections -DLSB_FIRST -DHAVE_HUC6273 -DPCFX_HEADLESS -DWANT_32BPP -DFRONTEND_SUPPORTS_RGBA8888 -D__STDC_LIMIT_MACROS -I. -Imednafen -Imednafen/pcfx -Imednafen/hw_cpu -Imednafen/hw_sound -Imednafen/sound -Imednafen/video -Ipcfx-common/include -Ishell/headers -Ishell/video/headless -std=gnu11 -Wl,--gc-sections -o /tmp/psg-level-test tests/psg_level_test.c mednafen/sound/raw_audio.c mednafen/hw_sound/pce_psg/pce_psg.c mednafen/pcfx/pcfx_env.c -lm
/tmp/psg-level-test
