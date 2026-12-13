#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec python3 tests/maze2d_bg_text_test.py "$@"
