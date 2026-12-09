#!/bin/bash
# Virtual desktop acceptance tests.
#
# The tests use a disposable copy of an existing Wine prefix.  They never
# touch ~/.wine or the user's installed Wine.  Usage:
#
#   WINEPREFIX=/tmp/vd-test-prefix \
#   WINE=/tmp/vd-install/bin/wine \
#   ./run.sh [I1_desktop_window] [I2_notepad_inside] [I8_normal_mode] [regress_cube32]
#
# DESKTOP_NAME selects the desktop (default "Default"; use DESKTOP_NAME=vd for
# a second one) and DESKTOP_SIZE its size (default 1024x768).  Before starting
# a desktop the script ensures:
#
#   HKCU\Software\Wine\Explorer\Desktop                = $DESKTOP_NAME
#   HKCU\Software\Wine\Explorer\Desktops\$DESKTOP_NAME = $DESKTOP_SIZE
#
# in the test prefix, adding missing values with `wine reg add` and printing a
# note.  Set SKIP_REG_SETUP=1 to manage these keys yourself.  Without the
# Desktop value new processes stay on the normal Default desktop; without the
# Desktops value Wine falls back to an 800x600 auto-started desktop.
#
# For DESKTOP_NAME=Default an unset Desktop value resolves to Default, but
# Desktops\Default still sets the size when Wine starts that desktop
# implicitly.  For any other name (e.g. vd) both values are required: without
# Desktop=vd new processes stay on the Default desktop and I2 fails.
#
# All processes are cleaned up with a WINEPREFIX-scoped wineserver -k; the
# script never uses a global pkill.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD="$HERE/build"
ARTIFACTS=${ARTIFACTS:-/tmp/vd-final-artifacts}
WINE=${WINE:?set WINE to the wine binary built from this tree}
PREFIX=${WINEPREFIX:?set WINEPREFIX to a disposable copy of an existing prefix}
WINESERVER=${WINESERVER:-$(dirname "$WINE")/wineserver}
DESKTOP_NAME=${DESKTOP_NAME:-Default}
DESKTOP_SIZE=${DESKTOP_SIZE:-1024x768}
CUBE=${CUBE:-$HERE/fixtures/cube32.exe}
PASS=0; FAIL=0; FAILED=()

mkdir -p "$ARTIFACTS" "$BUILD"
if [ ! -x "$BUILD/winlist" ] || [ "$HERE/tools/winlist.c" -nt "$BUILD/winlist" ]; then
    clang -framework ApplicationServices "$HERE/tools/winlist.c" -o "$BUILD/winlist" || exit 1
fi

wine() { WINEPREFIX="$PREFIX" "$WINE" "$@"; }
windows() { "$BUILD/winlist"; }
shot_window() { screencapture -x -l "$1" "$2" 2>/dev/null; }

ok() { echo "PASS: $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $1"; FAIL=$((FAIL+1)); FAILED+=("$1"); }

# Kill only the processes belonging to the test prefix.
stop_prefix()
{
    WINEPREFIX="$PREFIX" "$WINESERVER" -k >/dev/null 2>&1 || true
    sleep 1
}

# Make sure new processes in the test prefix are routed to DESKTOP_NAME and
# that Wine uses DESKTOP_SIZE for that desktop.  Wine resolves the desktop
# name from HKCU\Software\Wine\Explorer\Desktop and the size from
# HKCU\...\Explorer\Desktops\<name> (an AppDefaults\<exe>\Explorer\Desktop
# value would override it for that executable).  The size is written first:
# writing the Desktop value makes the next wine process auto-start explorer
# for that desktop, and it must already see the final size.
ensure_desktop_registry()
{
    [ "${SKIP_REG_SETUP:-0}" = "1" ] && { echo "  registry setup skipped (SKIP_REG_SETUP=1)"; return 0; }
    echo "  registry: ensure HKCU\\Software\\Wine\\Explorer\\Desktop=$DESKTOP_NAME"
    echo "  registry: ensure HKCU\\Software\\Wine\\Explorer\\Desktops\\$DESKTOP_NAME=$DESKTOP_SIZE"
    wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP_NAME" /d "$DESKTOP_SIZE" /f \
        >"$ARTIFACTS/reg-desktops.log" 2>&1 || \
        echo "  warning: could not set Desktops\\$DESKTOP_NAME (see $ARTIFACTS/reg-desktops.log)"
    wine reg add 'HKCU\Software\Wine\Explorer' /v Desktop /d "$DESKTOP_NAME" /f \
        >"$ARTIFACTS/reg-desktop.log" 2>&1 || \
        echo "  warning: could not set Desktop=$DESKTOP_NAME (see $ARTIFACTS/reg-desktop.log)"
    stop_prefix
}

desktop_windows()
{
    windows | grep -i 'Wine Explorer' | grep -Ei 'Wine 桌面|Wine desktop' | large_windows
}

desktop_window_id()
{
    desktop_windows | head -1 | sed -n 's/.*id=\([0-9][0-9]*\).*/\1/p'
}

notepad_windows()
{
    windows | grep -Ei 'Notepad|记事本|记事'
}

# Keep only windows larger than 500x500.  Wine keeps hidden 500x500 helper
# windows (shell/IME) around; CGWindowListCopyWindowInfo reports them as
# ordinary windows, so filtering on size drops them without requiring a
# particular screen or Space for the real window.
large_windows()
{
    awk '
        {
            if (match($0, /bounds=[0-9.-]+,[0-9.-]+ [0-9.]+x[0-9.]+/)) {
                b = substr($0, RSTART, RLENGTH)
                sub(/bounds=/, "", b)
                split(b, p, " ")
                split(p[2], s, "x")
                if (s[1] > 500 && s[2] > 500) print
            }
        }'
}

# Keep only on-screen windows larger than 500x500: the visible main window of
# a normal application, as opposed to a hidden 500x500 helper.
visible_main_windows()
{
    large_windows | grep -F 'onscreen=1'
}

# The visible main window, ignoring hidden 500x500 helper windows.
notepad_main_windows()
{
    notepad_windows | visible_main_windows
}

wait_for_desktop()
{
    local i
    for i in $(seq 1 30); do
        if [ "$(desktop_windows | wc -l | tr -d ' ')" -ge 1 ]; then return 0; fi
        sleep 0.5
    done
    return 1
}

start_desktop()
{
    stop_prefix
    ensure_desktop_registry
    echo "  starting desktop $DESKTOP_NAME $DESKTOP_SIZE"
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv "$WINE" explorer "/desktop=$DESKTOP_NAME,$DESKTOP_SIZE" \
        >"$ARTIFACTS/desktop.log" 2>&1 &
    wait_for_desktop
}

# Wait for a layer context reported by the notepad process to be hosted with a
# non-trivial rectangle.  Prints the context id on success.
wait_for_layer()
{
    local np_log=$1 desktop_log=$2 ctx line i rect
    for i in $(seq 1 40); do
        for ctx in $(grep -o 'hosted as layer context [0-9][0-9]*' "$np_log" 2>/dev/null |
                     awk '{print $NF}' | sort -u); do
            line=$(grep -E "layer context $ctx rect .* visible 1" "$desktop_log" 2>/dev/null | tail -1)
            if [ -n "$line" ]; then
                rect=$(echo "$line" | sed -n 's/.*rect \([0-9-]*\),\([0-9-]*\)-\([0-9-]*\),\([0-9-]*\).*/\1 \2 \3 \4/p')
                if [ -n "$rect" ]; then
                    set -- $rect
                    if [ $(( $3 - $1 )) -gt 1 ] && [ $(( $4 - $2 )) -gt 1 ]; then
                        echo "$ctx"
                        return 0
                    fi
                fi
            fi
        done
        sleep 0.5
    done
    return 1
}

case_I1_desktop_window()
{
    start_desktop || { bad "I1 desktop window exists"; return; }
    local count id
    count=$(desktop_windows | wc -l | tr -d ' ')
    echo "  desktop windows: $count"
    desktop_windows | sed 's/^/  /'
    if [ "$count" -eq 1 ]; then ok "I1 exactly one desktop window"; else bad "I1 exactly one desktop window (got $count)"; fi
    id=$(desktop_window_id)
    if [ -n "$id" ]; then
        shot_window "$id" "$ARTIFACTS/I1-desktop.png"
        ok "I1 desktop screenshot"
    else
        bad "I1 desktop screenshot"
    fi
    stop_prefix
}

case_I2_notepad_inside()
{
    start_desktop || { bad "I2 desktop start"; return; }
    echo "  launching notepad"
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv "$WINE" notepad >"$ARTIFACTS/notepad.log" 2>&1 &
    sleep 3

    local ctx count id
    if ctx=$(wait_for_layer "$ARTIFACTS/notepad.log" "$ARTIFACTS/desktop.log"); then
        echo "  notepad layer context $ctx is hosted and visible"
        ok "I2 notepad rendered as an embedded layer"
    else
        bad "I2 notepad rendered as an embedded layer"
    fi

    if notepad_windows | grep -q .; then
        echo "  unexpected notepad NSWindows:"
        notepad_windows | sed 's/^/  /'
        bad "I2 no standalone notepad NSWindow"
    else
        ok "I2 no standalone notepad NSWindow"
    fi

    count=$(desktop_windows | wc -l | tr -d ' ')
    if [ "$count" -eq 1 ]; then ok "I2 still exactly one desktop window"; else bad "I2 still exactly one desktop window (got $count)"; fi

    id=$(desktop_window_id)
    if [ -n "$id" ]; then
        shot_window "$id" "$ARTIFACTS/I2-desktop-notepad.png"
        ok "I2 desktop screenshot"
    else
        bad "I2 desktop screenshot"
    fi
    stop_prefix
}

case_I8_normal_mode()
{
    stop_prefix
    echo "  deleting Desktop value before launching notepad"
    wine reg delete 'HKCU\Software\Wine\Explorer' /v Desktop /f >"$ARTIFACTS/I8-reg-delete.log" 2>&1 || true
    # A wine invocation without a desktop value can auto-start a root explorer;
    # stop it before testing notepad so that the two starts cannot race.
    stop_prefix
    if wine reg query 'HKCU\Software\Wine\Explorer' /v Desktop >>"$ARTIFACTS/I8-reg-delete.log" 2>&1; then
        bad "I8 Desktop value deleted"
    else
        ok "I8 Desktop value deleted"
    fi
    stop_prefix

    echo "  launching notepad without a Desktop value"
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv "$WINE" notepad >"$ARTIFACTS/I8-notepad.log" 2>&1 &
    local i line
    for i in $(seq 1 30); do
        if notepad_main_windows | grep -q .; then break; fi
        sleep 0.5
    done
    line=$(notepad_main_windows | head -1)
    if [ -n "$line" ]; then
        echo "  notepad window: $line"
        ok "I8 notepad runs in normal mode"
        local id
        id=$(echo "$line" | sed -n 's/.*id=\([0-9][0-9]*\).*/\1/p')
        [ -n "$id" ] && shot_window "$id" "$ARTIFACTS/I8-notepad-window.png"
    else
        bad "I8 notepad runs in normal mode"
    fi

    if grep -q 'hosted as layer context' "$ARTIFACTS/I8-notepad.log" 2>/dev/null; then
        bad "I8 notepad does not use a desktop layer"
    else
        ok "I8 notepad does not use a desktop layer"
    fi
    stop_prefix
}

# 32-bit D3D9 smoke regression: the fixture creates a device, clears/presents
# 120 frames and tears down.  It does not draw geometry (there is no rotating
# cube); only device/present/teardown safety is covered.
case_regress_cube32()
{
    [ -f "$CUBE" ] || { bad "regress D3D9 smoke fixture missing ($CUBE)"; return; }
    local i log okc=0
    for i in 1 2 3; do
        stop_prefix
        log="$ARTIFACTS/cube32-$i.log"
        echo "  D3D9 smoke fixture (cube32.exe) run $i"
        WINEPREFIX="$PREFIX" WINEDEBUG=-all "$WINE" "$CUBE" >"$log" 2>&1 &
        local j
        for j in $(seq 1 30); do
            if grep -q 'd3d9 device created, rendering 120 frames' "$log" 2>/dev/null; then break; fi
            sleep 0.5
        done
        if grep -q 'd3d9 device created, rendering 120 frames' "$log" 2>/dev/null &&
           ! grep -q 'Unhandled\|invalid frame' "$log" 2>/dev/null; then
            okc=$((okc+1))
        else
            echo "  cube32 log tail:"
            tail -10 "$log" | sed 's/^/  /'
        fi
        stop_prefix
    done
    [ "$okc" -eq 3 ] && ok "regress D3D9 smoke 3/3" || bad "regress D3D9 smoke ($okc/3)"
}

CASES=${*:-I1_desktop_window I2_notepad_inside I8_normal_mode regress_cube32}
for c in $CASES; do
    echo "=== $c"
    "case_$c"
done
stop_prefix

echo
echo "RESULT: ${PASS} passed, ${FAIL} failed"
echo "artifacts: $ARTIFACTS"
[ "$FAIL" -eq 0 ] || { printf 'failed: %s\n' "${FAILED[*]}"; exit 1; }
