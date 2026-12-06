#!/bin/sh
# Build and run the white-box unit tests with ASan/UBSan.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CC=${CC:-cc}
PKGS="x11 x11-xcb xcb xcb-present xcomposite xfixes xdamage xrender"
SAN=${SAN:--fsanitize=address,undefined}

cd "$ROOT"

$CC -O1 -g -std=gnu11 $SAN -fno-omit-frame-pointer \
  -Wall -Wextra -Wno-unused-function -Wno-unused-variable \
  -Wno-unused-parameter -Wno-sign-compare \
  $(pkg-config --cflags $PKGS) \
  -o tests/test_core tests/test_core.c comp_rect.c cm-root.c \
  cm-global.c cm-util.c cm-window.c cm-event.c \
  $(pkg-config --libs $PKGS) -lm

ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 \
  ./tests/test_core
