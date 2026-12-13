#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
OUT=${TMPDIR:-/tmp}/pcfx-dotwidth-test
# Sanitizer runtimes are not installed everywhere (libasan/libubsan missing here): try them, fall back to a plain build.
SAN="-fsanitize=address,undefined"
echo 'int main(void){return 0;}' > "$OUT.probe.c"
cc $SAN -o "$OUT.probe" "$OUT.probe.c" 2>/dev/null || { echo "(no sanitizer runtime available: plain build)"; SAN=""; }
rm -f "$OUT.probe" "$OUT.probe.c"
cc -std=c11 -Wall -Wextra -Werror $SAN -g -Ishell/video/headless tests/dotwidth_test.c -o "$OUT"
"$OUT"
