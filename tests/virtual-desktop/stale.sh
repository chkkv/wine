#!/bin/bash
# Regression test: the host must never composite a texture which belongs to
# another (possibly closed) layer.
#
# The Metal host keeps an LRU of IOSurface aliases.  It used to return the
# least recently used texture on a cache miss with a full cache, so every new
# window whose surface id was not cached inherited the pixels of an older
# window.  That is exactly the cross-window / closed-window residual users
# saw after opening several windows (or resizing/dragging one, which creates
# new surfaces).
#
# The test fills the cache with short-lived red/green repainting windows,
# then opens notepad and winecfg and moves them.  A correct host shows the
# applications; a buggy host shows a solid red or green window instead, which
# pngstats detects.
#
# Usage (the suite already documents WINEPREFIX and WINE):
#
#   WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
#       ./stale.sh
#
# The prefix is a disposable copy; the test never touches ~/.wine.
set -uo pipefail
export LC_ALL=C

: "${WINEPREFIX:?WINEPREFIX must point at a disposable prefix}"
: "${WINE:?WINE must point at the install bin/wine}"

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=$HERE/build
WINESERVER=$(dirname "$WINE")/wineserver
[ -x "$WINESERVER" ] || WINESERVER=$(dirname "$WINE")/bin/wineserver
ARTIFACTS=${ARTIFACTS:-/tmp/vd-stale-artifacts}
DESKTOP=${DESKTOP_NAME:-stale}
SIZE=${DESKTOP_SIZE:-1024x768}
FILL=${STALE_FILL:-45}
SECONDS_PER_FILLER=${STALE_FILLER_SECONDS:-1}

export WINEPREFIX
mkdir -p "$ARTIFACTS"
PASS=0
FAIL=0

ok() { PASS=$((PASS + 1)); echo "PASS: $*"; }
bad() { FAIL=$((FAIL + 1)); echo "FAIL: $*"; }

stop_prefix() { WINEPREFIX=$WINEPREFIX "$WINESERVER" -k >/dev/null 2>&1 || true; sleep 1; }
wine() { WINEPREFIX=$WINEPREFIX WINEDEBUG=${WINEDEBUG:--all} "$WINE" "$@"; }
field() { grep -a "$1" "$2" | head -1 | cut -d' ' -f1 | cut -d= -f2; }
desktop_window() {
    "$BUILD/winlist" 2>/dev/null | grep -F "$DESKTOP - Wine" | head -1
}

if [ ! -x "$BUILD/winlist" ] || [ ! -x "$BUILD/pngstats" ]; then
    echo "error: build winlist/pngstats first (see tests/virtual-desktop/README.md)" >&2
    exit 2
fi
if [ ! -x "$BUILD/vdsolid.exe" ]; then
    echo "building vdsolid.exe"
    x86_64-w64-mingw32-gcc -O2 -o "$BUILD/vdsolid.exe" "$HERE/tools/vdsolid.c" -lgdi32 -luser32 || exit 2
fi

stop_prefix
wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP" /d "$SIZE" /f >"$ARTIFACTS/reg.log" 2>&1
wine reg add 'HKCU\Software\Wine\Explorer' /v Desktop /d "$DESKTOP" /f >>"$ARTIFACTS/reg.log" 2>&1
stop_prefix

VD_LAYER_DEBUG=1 WINEPREFIX=$WINEPREFIX WINEDEBUG=-all "$WINE" explorer "/desktop=$DESKTOP,$SIZE" \
    >"$ARTIFACTS/desktop.log" 2>&1 &
for i in $(seq 1 60); do
    [ -n "$(desktop_window)" ] && break
    sleep 0.5
done
wid=$(desktop_window | cut -d' ' -f2 | cut -d= -f2)
if [ -z "${wid:-}" ]; then
    bad "virtual desktop window was not created"
    stop_prefix
    echo "RESULT: FAIL ($FAIL failure(s))"
    exit 1
fi
echo "desktop window=$wid"
sleep 1

# Red and green are far away from every application colour and from the
# desktop wallpaper, and each filler publishes the three ring slots.
echo "filling the host texture cache with $FILL red/green windows"
fill=0
for i in $(seq 1 "$FILL"); do
    if [ $((i % 2)) -eq 0 ]; then r=255; g=0; else r=0; g=255; fi
    WINEPREFIX=$WINEPREFIX WINEDEBUG=-all "$WINE" "$BUILD/vdsolid.exe" \
        "$SECONDS_PER_FILLER" 60 400 300 "$r" "$g" 0 8 0 0 >/dev/null 2>&1 || fill=$((fill + 1))
done

VD_LAYER_DEBUG=1 WINEPREFIX=$WINEPREFIX WINEDEBUG=-all "$WINE" notepad >"$ARTIFACTS/notepad.log" 2>&1 &
sleep 3
VD_LAYER_DEBUG=1 WINEPREFIX=$WINEPREFIX WINEDEBUG=-all "$WINE" winecfg >"$ARTIFACTS/winecfg.log" 2>&1 &
sleep 3

wine "$HERE/fixtures/winctl.exe" list >"$ARTIFACTS/list.log" 2>&1
NP=$(field 'cls=Notepad ' "$ARTIFACTS/list.log")
CFG=$(field 'cls=#32770 ' "$ARTIFACTS/list.log")
echo "notepad=$NP winecfg=$CFG"
[ -n "$NP" ] && wine "$HERE/fixtures/winctl.exe" move "$NP" 20 20 >/dev/null 2>&1
[ -n "$CFG" ] && wine "$HERE/fixtures/winctl.exe" move "$CFG" 520 260 >/dev/null 2>&1
sleep 1.5
screencapture -x -l "$wid" "$ARTIFACTS/stale.png" 2>/dev/null || true
sleep 1
stop_prefix

red=$("$BUILD/pngstats" "$ARTIFACTS/stale.png" 255 0 0 60 2>/dev/null | sed -n 's/.*match=\([0-9]*\).*/\1/p')
green=$("$BUILD/pngstats" "$ARTIFACTS/stale.png" 0 255 0 60 2>/dev/null | sed -n 's/.*match=\([0-9]*\).*/\1/p')
echo "red pixels=${red:-?} green pixels=${green:-?} (screenshot $ARTIFACTS/stale.png)"
if [ -z "${red:-}" ] || [ -z "${green:-}" ]; then
    bad "could not capture or analyse the desktop screenshot"
else
    # A leaked filler window covers at least a 400x300 area (~120k pixels).
    if [ "$red" -lt 20000 ] && [ "$green" -lt 20000 ]; then
        ok "no filler (red/green) window pixels leaked into the applications"
    else
        bad "another window's texture is composited (red=$red green=$green)"
    fi
fi

if [ "$fill" -ne 0 ]; then
    bad "$fill filler window(s) failed to start"
fi
echo "RESULT: $([ "$FAIL" -eq 0 ] && echo PASS || echo FAIL) ($PASS pass, $FAIL fail)"
exit $((FAIL != 0))
