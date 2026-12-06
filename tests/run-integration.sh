#!/bin/sh
# Headless integration test: run litecompmgr on a private Xvfb display,
# drive it with tests/xclient.c, and fail on compositor crashes, ASan/UBSan
# reports or unexpected X errors.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
XVFB=${XVFB:-Xvfb}
DISPLAY_NUM=${DISPLAY_NUM:-99}
CC=${CC:-cc}
PKGS="x11 x11-xcb xcb xcb-present xcomposite xfixes xdamage xrender"
CFLAGS="-O1 -g -std=gnu11 -Wall -fno-omit-frame-pointer"
SAN="-fsanitize=address,undefined"

cd "$ROOT"

if ! command -v "$XVFB" >/dev/null 2>&1; then
  echo "SKIP: Xvfb not found (set XVFB=/path/to/Xvfb)" >&2
  exit 0
fi

echo "== building test binaries =="
$CC $CFLAGS $SAN $(pkg-config --cflags $PKGS) \
  -o tests/litecompmgr-asan litecompmgr.c comp_rect.c cm-root.c \
  cm-global.c cm-util.c cm-window.c cm-event.c \
  $(pkg-config --libs $PKGS) -lm
$CC $CFLAGS -o tests/xclient tests/xclient.c -lX11

rm -f "tests/cm-$DISPLAY_NUM.log" "tests/xvfb-$DISPLAY_NUM.log"
"$XVFB" ":$DISPLAY_NUM" -screen 0 1280x800x24 -nolisten tcp -ac -noreset \
  >"tests/xvfb-$DISPLAY_NUM.log" 2>&1 &
XVFB_PID=$!

cleanup() {
  if [ -n "${CM_PID:-}" ]; then kill "$CM_PID" 2>/dev/null || true; fi
  kill "$XVFB_PID" 2>/dev/null || true
  wait "$XVFB_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

i=0
while [ ! -S "/tmp/.X11-unix/X$DISPLAY_NUM" ]; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then
    echo "FAIL: Xvfb did not start" >&2
    cat "tests/xvfb-$DISPLAY_NUM.log" >&2 || true
    exit 1
  fi
  sleep 0.1
done

echo "== starting compositor on :$DISPLAY_NUM =="
DISPLAY=":$DISPLAY_NUM" ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ./tests/litecompmgr-asan -f -F -c -R 8 -e 0.9 -i 0.8 -m 0.9 \
  --exclude-class=excluded >"tests/cm-$DISPLAY_NUM.log" 2>&1 &
CM_PID=$!
sleep 1

if ! kill -0 "$CM_PID" 2>/dev/null; then
  echo "FAIL: compositor exited during startup" >&2
  cat "tests/cm-$DISPLAY_NUM.log" >&2 || true
  exit 1
fi

echo "== running client workload =="
if ! DISPLAY=":$DISPLAY_NUM" ./tests/xclient; then
  echo "FAIL: xclient reported errors" >&2
  cat "tests/cm-$DISPLAY_NUM.log" >&2 || true
  exit 1
fi

sleep 1
if ! kill -0 "$CM_PID" 2>/dev/null; then
  echo "FAIL: compositor died during the workload" >&2
  cat "tests/cm-$DISPLAY_NUM.log" >&2 || true
  exit 1
fi

kill "$CM_PID" 2>/dev/null || true
wait "$CM_PID" 2>/dev/null || true
CM_PID=

echo "== checking compositor log =="
if grep -E "AddressSanitizer|runtime error:|SUMMARY: UndefinedBehaviorSanitizer|error [0-9]+ \(" \
    "tests/cm-$DISPLAY_NUM.log"; then
  echo "FAIL: sanitizer or X error reported by the compositor" >&2
  exit 1
fi

echo "PASS: integration test"
