#!/bin/bash
# Continuous-resize regression test for the virtual desktop Metal host.
#
# vdsolid.exe resizes itself by +-120 device pixels in both dimensions at
# ~16 Hz while repainting.  The compositor must keep the last complete frame
# visible while the producer rebuilds its surface ring: every screenshot has
# to show the window colour (no black frame) and the host must not report a
# visible layer without a front texture.  This exercises corner and
# continuous resizes, including the IOSurface id recycling of the producer's
# per-size ring.
#
# Usage:
#
#   WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
#       ./resize.sh
set -uo pipefail
export LC_ALL=C

: "${WINEPREFIX:?WINEPREFIX must point at a disposable prefix}"
: "${WINE:?WINE must point at the install bin/wine}"

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=$HERE/build
WINESERVER=$(dirname "$WINE")/wineserver
[ -x "$WINESERVER" ] || WINESERVER=$(dirname "$WINE")/bin/wineserver
ARTIFACTS=${ARTIFACTS:-/tmp/vd-resize-artifacts}
DESKTOP=${DESKTOP_NAME:-vdresize}
SIZE=${DESKTOP_SIZE:-1024x768}
RESIZE=${RESIZE_PIXELS:-120}
SHOTS=${RESIZE_SHOTS:-18}
SECONDS_RUN=${RESIZE_SECONDS:-30}

export WINEPREFIX
mkdir -p "$ARTIFACTS"
PASS=0
FAIL=0

ok() { PASS=$((PASS + 1)); echo "PASS: $*"; }
bad() { FAIL=$((FAIL + 1)); echo "FAIL: $*"; }

stop_prefix() { WINEPREFIX=$WINEPREFIX "$WINESERVER" -k >/dev/null 2>&1 || true; sleep 1; }
wine() { WINEPREFIX=$WINEPREFIX WINEDEBUG=${WINEDEBUG:--all} "$WINE" "$@"; }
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

# Pure red is far from the desktop wallpaper and application colours; a black
# frame has no red pixels at all.
VD_LAYER_DEBUG=1 WINEPREFIX=$WINEPREFIX WINEDEBUG=-all "$WINE" "$BUILD/vdsolid.exe" \
    "$SECONDS_RUN" 60 400 300 255 0 0 8 100 100 "$RESIZE" 60 \
    >"$ARTIFACTS/solid.out" 2>"$ARTIFACTS/solid.err" &
app=$!
sleep 2

for i in $(seq 1 "$SHOTS"); do
    screencapture -x -l "$wid" "$ARTIFACTS/r$i.png" 2>/dev/null || true
    sleep 0.35
done

wait $app
status=$?
sleep 1
stop_prefix
echo "== fixture status $status =="
grep -a "VD_SOLID" "$ARTIFACTS/solid.out" | tail -1

minarea=999999999; maxarea=0
for i in $(seq 1 "$SHOTS"); do
    [ -f "$ARTIFACTS/r$i.png" ] || continue
    line=$("$BUILD/pngstats" "$ARTIFACTS/r$i.png" 255 0 0 60 2>/dev/null)
    match=$(echo "$line" | sed -n 's/.*match=\([0-9]*\).*/\1/p')
    x0=$(echo "$line" | sed -n 's/.*x0=\([0-9]*\).*/\1/p')
    y0=$(echo "$line" | sed -n 's/.*y0=\([0-9]*\).*/\1/p')
    x1=$(echo "$line" | sed -n 's/.*x1=\([0-9]*\).*/\1/p')
    y1=$(echo "$line" | sed -n 's/.*y1=\([0-9]*\).*/\1/p')
    area=0
    [ -n "$x0" ] && [ -n "$x1" ] && [ -n "$y0" ] && [ -n "$y1" ] && area=$(( (x1-x0) * (y1-y0) ))
    echo "shot $i red=${match:-0} bbox_area=$area"
    if [ -z "${match:-}" ] || [ "$match" -lt 40000 ]; then
        bad "shot $i lost the window colour (red=${match:-0}); black frame?"
    fi
    [ "$area" -lt "$minarea" ] && minarea=$area
    [ "$area" -gt "$maxarea" ] && maxarea=$area
done

if [ "$minarea" -gt 0 ] && [ $((maxarea * 10 / minarea)) -lt 15 ]; then
    bad "the window did not resize enough (bbox area $minarea..$maxarea)"
else
    ok "the window resized continuously (bbox area $minarea..$maxarea)"
fi

# The host prints once per second.  Ignore the first two samples: the very
# first render of a new layer can legitimately happen before its producer has
# published a surface.
empty_max=0
samples=0
while read -r n; do
    [ -z "$n" ] && continue
    samples=$((samples + 1))
    [ "$samples" -le 2 ] && continue
    int=${n%.*}
    [ "${int:-0}" -gt "$empty_max" ] 2>/dev/null && empty_max=$int
done < <(grep -a "render stats" "$ARTIFACTS/desktop.log" | sed -n 's/.*\([0-9.][0-9.]*\) empty layer[(]s[)]\/s.*/\1/p')
echo "max empty-layer/s after startup=$empty_max"
if [ "${empty_max:-0}" -gt 0 ]; then
    bad "a visible layer had no front texture during the resize"
else
    ok "the compositor always had a front texture"
fi

# The atomic displayed/pending commit keeps drawing the old-sized frame while
# the application repaints.  The host reports those held frames as
# "front kept/s"; at least one sample must be non-zero for the resize to have
# exercised that path.
kept=$(grep -a "render stats" "$ARTIFACTS/desktop.log" |
       sed -n 's/.*, \([0-9.]*\) front kept\/s.*/\1/p' |
       sort -nr | head -1)
echo "max front kept/s=${kept:-0}"
if [ -n "${kept:-}" ] && [ "${kept%.*}" -gt 0 ]; then
    ok "the compositor held the old frame while a new size was pending (front kept/s=$kept)"
else
    bad "the compositor never held the old frame during the resize"
fi

# Record an example where the content subrect still lags the displayed
# rectangle (the old texture is cropped in the meantime).
grep -a "layer .* content" "$ARTIFACTS/desktop.log" 2>/dev/null |
    awk '{ d=""; c=""; for (i=1;i<=NF;i++) { if ($i=="displayed") d=$(i+2); if ($i=="content") c=$(i+1); } if (d!="" && c!="" && d!="0x0" && c!=d) print }' |
    head -3 >"$ARTIFACTS/displayed-pending.txt"

# Every sampled layer line must show the layer rectangle following the
# pending geometry immediately (the content may still lag and is cropped).
mismatch=$(grep -a "layer .* displayed" "$ARTIFACTS/desktop.log" 2>/dev/null |
           awk '{ d=""; p=""; for (i=1;i<=NF;i++) { if ($i=="displayed") d=$(i+2); if ($i=="pending") p=$(i+2); } if (d!="" && p!="" && d!="0x0" && d!=p) print }' |
           wc -l | tr -d ' ')
echo "displayed/pending mismatch samples=$mismatch"
if [ "${mismatch:-1}" -eq 0 ]; then
    ok "displayed_rect followed the pending layer rect immediately"
else
    bad "$mismatch layer sample(s) kept an old displayed_rect"
fi

# Record the "size change -> matching frame committed" latency distribution.
grep -a "committed after" "$ARTIFACTS/desktop.log" 2>/dev/null >"$ARTIFACTS/resize-latency.txt"
if [ -s "$ARTIFACTS/resize-latency.txt" ]; then
    lat=$(sed -n 's/.*after \([0-9][0-9]*\) frame(s).*/\1/p' "$ARTIFACTS/resize-latency.txt")
    printf '%s\n' "$lat" | awk 'NF { n++; s+=$1; if ($1>m) m=$1 } END { printf "resize commits=%d avg=%.2f max=%d frame(s)\n", n, s/n, m }' >"$ARTIFACTS/resize-latency-summary.txt"
    cat "$ARTIFACTS/resize-latency-summary.txt"
    ok "recorded the resize commit latency distribution"
else
    bad "no resize commit latency samples were logged"
fi

if [ "$status" -ne 0 ]; then
    bad "the resize fixture exited with status $status"
elif grep -aq "segv\|Segmentation\|Backtrace\|Unhandled exception" "$ARTIFACTS/desktop.log"; then
    bad "the desktop process logged a crash"
else
    ok "the desktop process survived the continuous resize"
fi

echo "RESULT: $([ "$FAIL" -eq 0 ] && echo PASS || echo FAIL) ($PASS pass, $FAIL fail)"
exit $((FAIL != 0))
