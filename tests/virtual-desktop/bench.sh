#!/bin/bash
# Virtual desktop rendering benchmark.
#
# Runs tools/vdbench.exe (a fixed-rate GDI repaint loop) inside a Wine
# virtual desktop and reports the achieved frame rate together with the CPU
# time consumed by the application (producer) and the desktop process (host).
#
#   WINEPREFIX=/tmp/vd-bench-prefix \
#   WINE=/path/to/wine/bin/wine \
#   ./bench.sh
#
# Environment:
#   BENCH_SECONDS   measurement length (default 10)
#   BENCH_FPS       target repaint rate (default 60; 0 = unthrottled)
#   DESKTOP_NAME    virtual desktop name (default vdbench)
#   DESKTOP_SIZE    virtual desktop size (default 1024x768)
#   RETINA=1        enable Wine's Retina mode (device pixels == screen pixels)
#   LABEL           label printed in the result line (default: basename of WINE)
#   ARTIFACTS       output directory (default /tmp/vd-bench-artifacts)
#
# The prefix must be a disposable copy of an existing prefix; the script
# never creates one and never touches ~/.wine.  It cleans up its own prefix
# with a WINEPREFIX-scoped wineserver -k.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD="$HERE/build"
ARTIFACTS=${ARTIFACTS:-/tmp/vd-bench-artifacts}
WINE=${WINE:?set WINE to the wine binary built from this tree}
PREFIX=${WINEPREFIX:?set WINEPREFIX to a disposable copy of an existing prefix}
WINESERVER=${WINESERVER:-$(dirname "$WINE")/wineserver}
# The documented WINE is <install>/bin/wine, but the install also ships a
# wrapper at <install>/wine.  Resolve the server next to the real binary so
# that stop_prefix() cannot silently become a no-op and leave the previous
# case's desktop (and its display mode) behind.
if [ ! -x "$WINESERVER" ]; then WINESERVER=$(dirname "$WINE")/bin/wineserver; fi
DESKTOP_NAME=${DESKTOP_NAME:-vdbench}
DESKTOP_SIZE=${DESKTOP_SIZE:-1024x768}
BENCH_SECONDS=${BENCH_SECONDS:-10}
BENCH_FPS=${BENCH_FPS:-60}
LABEL=${LABEL:-$(basename "$(dirname "$(dirname "$WINE")")")}
BENCH="$BUILD/vdbench.exe"

mkdir -p "$ARTIFACTS" "$BUILD"

wine() { WINEPREFIX="$PREFIX" "$WINE" "$@"; }
windows() { "$BUILD/winlist"; }
stop_prefix()
{
    WINEPREFIX="$PREFIX" "$WINESERVER" -k >/dev/null 2>&1 || true
    sleep 1
}

if [ ! -x "$BUILD/winlist" ] || [ "$HERE/tools/winlist.c" -nt "$BUILD/winlist" ]; then
    clang -framework ApplicationServices "$HERE/tools/winlist.c" -o "$BUILD/winlist" || exit 1
fi
if [ ! -x "$BENCH" ] || [ "$HERE/tools/vdbench.c" -nt "$BENCH" ]; then
    i686-w64-mingw32-gcc -O2 -o "$BENCH" "$HERE/tools/vdbench.c" -lgdi32 -luser32 || exit 1
fi

cpu_seconds()
{
    ps -o time= -p "$1" 2>/dev/null | awk -F: '
        NF == 3 { print $1 * 3600 + $2 * 60 + $3 }
        NF == 2 { print $1 * 60 + $2 }
        NF == 1 && $1 != "" { print $1 }
        END { if (NF == 0) print 0 }'
}

desktop_pid()
{
    windows | grep -F "$DESKTOP_NAME - Wine" | sed -n 's/.*pid=\([0-9][0-9]*\).*/\1/p' | head -1
}

stop_prefix

# Same registry prerequisites as run.sh: size first, then the desktop name.
wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP_NAME" /d "$DESKTOP_SIZE" /f \
    >"$ARTIFACTS/bench-reg.log" 2>&1 || true
wine reg add 'HKCU\Software\Wine\Explorer' /v Desktop /d "$DESKTOP_NAME" /f \
    >>"$ARTIFACTS/bench-reg.log" 2>&1 || true
if [ "${RETINA:-0}" = "1" ]; then
    wine reg add 'HKCU\Software\Wine\Mac Driver' /v RetinaMode /d Y /f >>"$ARTIFACTS/bench-reg.log" 2>&1 || true
else
    wine reg delete 'HKCU\Software\Wine\Mac Driver' /v RetinaMode /f >>"$ARTIFACTS/bench-reg.log" 2>&1 || true
fi
stop_prefix

echo "bench $LABEL: desktop $DESKTOP_NAME $DESKTOP_SIZE, ${BENCH_SECONDS}s at ${BENCH_FPS} fps, retina=${RETINA:-0}"
WINEPREFIX="$PREFIX" WINEDEBUG=-all VD_LAYER_DEBUG=1 "$WINE" explorer "/desktop=$DESKTOP_NAME,$DESKTOP_SIZE" \
    >"$ARTIFACTS/bench-desktop.log" 2>&1 &

desktop=""
for i in $(seq 1 40); do
    desktop=$(desktop_pid)
    if [ -n "$desktop" ] &&
       windows | grep -F "$DESKTOP_NAME - Wine" >/dev/null 2>&1; then
        break
    fi
    sleep 0.5
done
if [ -z "$desktop" ]; then
    echo "FAIL: desktop process did not start (see $ARTIFACTS/bench-desktop.log)"
    stop_prefix
    exit 1
fi
sleep 1
win=$(windows | grep -F "$DESKTOP_NAME - Wine" | sed -n 's/.*id=\([0-9][0-9]*\).*/\1/p' | head -1)
echo "  desktop pid=$desktop window=$win"

app_log="$ARTIFACTS/bench-vdbench.log"
app_err="$ARTIFACTS/bench-vdbench.err.log"
ws_before=$(cpu_seconds "$(pgrep -x WindowServer | head -1)")
desktop_before=$(cpu_seconds "$desktop")
WINEPREFIX="$PREFIX" WINEDEBUG=-all VD_LAYER_DEBUG=1 \
    "$WINE" "$BENCH" "$BENCH_SECONDS" "$BENCH_FPS" \
    >"$app_log" 2>"$app_err" &
app=$!

wait "$app"
status=$?

desktop_after=$(cpu_seconds "$desktop")
ws_after=$(cpu_seconds "$(pgrep -x WindowServer | head -1)")
result=$(tr -d '\r' < "$app_log" | grep -o 'VD_BENCH.*' | tail -1)
if [ -z "$result" ]; then
    echo "FAIL: vdbench produced no result (status $status, see $app_log)"
    tail -5 "$app_log" | sed 's/^/  /'
    stop_prefix
    exit 1
fi
cpu_app=$(echo "$result" | sed -n 's/.*cpu=\([0-9.]*\).*/\1/p')

cpu_desktop=$(awk -v a="$desktop_before" -v b="$desktop_after" 'BEGIN { printf "%.3f", b - a }')
cpu_ws=$(awk -v a="$ws_before" -v b="$ws_after" 'BEGIN { printf "%.3f", b - a }')
elapsed=$(echo "$result" | sed -n 's/.*seconds=\([0-9.]*\).*/\1/p')
total=$(awk -v a="$cpu_app" -v d="$cpu_desktop" 'BEGIN { printf "%.3f", a + d }')
pct=$(awk -v c="$total" -v e="$elapsed" 'BEGIN { if (e > 0) printf "%.1f", 100.0 * c / e; else print 0 }')
ws_pct=$(awk -v c="$cpu_ws" -v e="$elapsed" 'BEGIN { if (e > 0) printf "%.1f", 100.0 * c / e; else print 0 }')

echo "$result gpu=$(grep -c 'gpu=1' "$app_err")"
echo "RESULT label=$LABEL $result cpu_app=$cpu_app cpu_desktop=$cpu_desktop total_cpu=$total wine_cpu_pct=$pct windowserver_cpu=$cpu_ws windowserver_pct=$ws_pct"
echo "  logs: $app_log $app_err $ARTIFACTS/bench-desktop.log"
if [ -n "$win" ]; then
    screencapture -x -l "$win" "$ARTIFACTS/bench-$LABEL.png" 2>/dev/null || true
fi
stop_prefix
