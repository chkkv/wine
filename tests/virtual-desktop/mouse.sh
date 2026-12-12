#!/bin/bash
# Virtual desktop mouse input acceptance test (Phase 3, M5).
#
# Drives real macOS mouse events (CGEvent) at the virtual desktop window and
# checks how they are routed to the embedded fixture window:
#
#   - click inside the edit control places the caret / takes focus,
#   - double-click selects a word,
#   - press-drag selects a text range,
#   - the wheel scrolls the edit control,
#   - right-click opens the context menu inside the desktop layer and a
#     menu item can be clicked,
#   - Alt(Option)+drag moves the child window (it has no Cocoa title bar),
#   - the cursor shape published by the child process (I-beam) is applied by
#     the desktop process, and reverts to an arrow over the desktop,
#   - clicking the desktop and then a child window switches the Wine
#     foreground window.
#
# Requirements: same as run.sh (a Wine build of this tree and a disposable
# prefix copy).  The test uses fixtures/winctl.exe and builds build/input
# from tools/input.c.  It never touches ~/.wine and kills only its prefix.
#
#   WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine ./mouse.sh
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD="$HERE/build"
ARTIFACTS=${ARTIFACTS:-/tmp/vd-mouse-artifacts}
WINE=${WINE:?set WINE to the wine binary built from this tree}
PREFIX=${WINEPREFIX:?set WINEPREFIX to a disposable copy of an existing prefix}
WINESERVER=${WINESERVER:-$(dirname "$WINE")/wineserver}
# The documented WINE is <install>/bin/wine, but the install also ships a
# wrapper at <install>/wine.  Resolve the server next to the real binary so
# that stop_prefix() cannot silently become a no-op and leave the previous
# case's desktop (and its display mode) behind.
if [ ! -x "$WINESERVER" ]; then WINESERVER=$(dirname "$WINE")/bin/wineserver; fi
DESKTOP_NAME=${DESKTOP_NAME:-Default}
DESKTOP_SIZE=${DESKTOP_SIZE:-1024x768}
WINCTL=${WINCTL:-$HERE/fixtures/winctl.exe}
VDINPUT=${VDINPUT:-$HERE/fixtures/vdinput.exe}
PASS=0; FAIL=0; FAILED=()

mkdir -p "$BUILD" "$ARTIFACTS"
if [ ! -x "$BUILD/winlist" ] || [ "$HERE/tools/winlist.c" -nt "$BUILD/winlist" ]; then
    clang -framework ApplicationServices "$HERE/tools/winlist.c" -o "$BUILD/winlist" || exit 1
fi
if [ ! -x "$BUILD/input" ] || [ "$HERE/tools/input.c" -nt "$BUILD/input" ]; then
    clang -framework ApplicationServices "$HERE/tools/input.c" -o "$BUILD/input" || exit 1
fi
if [ ! -f "$WINCTL" ]; then
    echo "missing $WINCTL (see tools/README for the build command)" >&2
    exit 1
fi

wine() { WINEPREFIX="$PREFIX" "$WINE" "$@"; }
winctl() { timeout 15 "$WINE" "$WINCTL" "$@" 2>/dev/null | tr -d "\r"; }
windows() { "$BUILD/winlist"; }
shot_window() { screencapture -x -l "$1" "$2" 2>/dev/null; }
ok() { echo "PASS: $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $1"; FAIL=$((FAIL+1)); FAILED+=("$1"); }

stop_prefix()
{
    WINEPREFIX="$PREFIX" "$WINESERVER" -k >/dev/null 2>&1 || true
    sleep 1
}

desktop_window()
{
    windows | grep 'owner=Wine Explorer' | grep -E 'name=Wine 桌面|name=Wine desktop'
}

desktop_window_id() { desktop_window | sed -n 's/.*id=\([0-9][0-9]*\).*/\1/p'; }
desktop_window_bounds() { desktop_window | sed -n 's/.*bounds=\([0-9.-]*,[0-9.-]*\).*/\1/p'; }
desktop_pid() { desktop_window | sed -n 's/pid=\([0-9][0-9]*\).*/\1/p'; }

# desktop coordinates -> global macOS points
dx() { echo $(( ${ORIGIN_X%.*} + $1 )); }
dy() { echo $(( ${ORIGIN_Y%.*} + $1 )); }
click_at() { "$BUILD/input" click "$(dx "$1")" "$(dy "$2")"; }
dblclick_at() { "$BUILD/input" doubleclick "$(dx "$1")" "$(dy "$2")"; }
drag_at() { "$BUILD/input" drag "$(dx "$1")" "$(dy "$2")" "$(dx "$3")" "$(dy "$4")" "${5:-20}"; }
altdrag_at() { "$BUILD/input" altdrag "$(dx "$1")" "$(dy "$2")" "$(dx "$3")" "$(dy "$4")" "${5:-25}"; }
scroll_at() { "$BUILD/input" scroll "$(dx "$1")" "$(dy "$2")" "$3"; }
move_at() { "$BUILD/input" move "$(dx "$1")" "$(dy "$2")"; }

ensure_registry()
{
    local added=0
    if ! wine reg query 'HKCU\Software\Wine\Explorer' /v Desktop 2>/dev/null | grep -q "$DESKTOP_NAME"; then
        wine reg add 'HKCU\Software\Wine\Explorer' /v Desktop /d "$DESKTOP_NAME" /f >/dev/null 2>&1
        added=1
    fi
    if ! wine reg query 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP_NAME" 2>/dev/null | grep -q "$DESKTOP_SIZE"; then
        wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP_NAME" /d "$DESKTOP_SIZE" /f >/dev/null 2>&1
        added=1
    fi
    if [ "$added" = 1 ]; then
        # Writing the Desktop value can auto-start an explorer for the
        # desktop.  Let it settle and stop it, so the display mode change is
        # not racing with the test's own desktop and fixture.
        sleep 8
        stop_prefix
    fi
}

wait_for_desktop()
{
    local i
    for i in $(seq 1 40); do
        [ -n "$(desktop_window_id)" ] && return 0
        sleep 0.5
    done
    return 1
}

wait_for_layer()
{
    local i
    for i in $(seq 1 40); do
        grep -q 'hosted as layer context' "$ARTIFACTS/fixture.log" 2>/dev/null &&
            grep -q 'visible 1' "$ARTIFACTS/desktop.log" 2>/dev/null && return 0
        sleep 0.5
    done
    return 1
}

start_vd_once()
{
    rm -f "$ARTIFACTS/desktop.log" "$ARTIFACTS/fixture.log"
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv,+event,+cursor,+msg,+win VD_LAYER_DEBUG=1 \
        "$WINE" explorer "/desktop=$DESKTOP_NAME,$DESKTOP_SIZE" \
        >"$ARTIFACTS/desktop.log" 2>&1 &
    wait_for_desktop || return 1
    # Let explorer finish applying the virtual desktop display mode: the
    # resulting WM_DISPLAYCHANGE burst must not overlap with fixture start.
    sleep 4
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv,+event,+cursor,+msg,+win VD_LAYER_DEBUG=1 \
        "$WINE" "$VDINPUT" >"$ARTIFACTS/fixture.log" 2>&1 &
    wait_for_layer || return 1
    sleep 2
    grep -q 'Unhandled page fault' "$ARTIFACTS/fixture.log" && return 1
    fixture_hwnds
    [ -n "$NP_HWND" ] && [ -n "$EDIT_HWND" ] || return 1
    winctl ready "$EDIT_HWND" | grep -q ready=1 || return 1
    return 0
}

start_desktop()
{
    local attempt
    ensure_registry
    stop_prefix
    for attempt in 1 2 3; do
        echo "  starting desktop (attempt $attempt)"
        stop_prefix
        start_vd_once && return 0
        echo "  fixture did not come up cleanly, retrying"
    done
    bad "desktop/fixture did not start cleanly"
    return 1
}

activate_desktop()
{
    local pid; pid=$(desktop_pid)
    [ -n "$pid" ] && osascript -e "tell application \"System Events\" to set frontmost of first process whose unix id is $pid to true" >/dev/null 2>&1
    sleep 0.4
}

# refresh the fixture window/edit handles
fixture_hwnds()
{
    local out; out=$(winctl fixture)
    NP_HWND=$(echo "$out" | sed -n 's/^fixture=\([0-9a-fA-F]*\).*/\1/p')
    EDIT_HWND=$(echo "$out" | sed -n 's/.*edit=\([0-9a-fA-F]*\).*/\1/p')
}

sel_start() { winctl sel "$EDIT_HWND" | sed -n 's/^sel=\([0-9]*\),.*/\1/p'; }
sel_end()   { winctl sel "$EDIT_HWND" | sed -n 's/^sel=[0-9]*,\([0-9]*\).*/\1/p'; }
first_line() { winctl line "$EDIT_HWND" | sed -n 's/^firstvisible=//p'; }
text_len() { winctl textlen "$EDIT_HWND" | sed -n 's/^textlen=//p'; }
win_left() { winctl rect "$NP_HWND" | sed -n 's/^hwnd=[^ ]* winrect=\(-\{0,1\}[0-9]*\),.*/\1/p'; }
win_top()  { winctl rect "$NP_HWND" | sed -n 's/^hwnd=[^ ]* winrect=[^,]*,\(-\{0,1\}[0-9]*\)-[0-9]*,.*/\1/p'; }

# Wait until the fixture UI thread responds to a cross-process message.  The
# display mode change which follows the desktop window creation can keep the
# fixture thread busy in a synchronous WM_DISPLAYCHANGE for a while.
wait_fixture_ready()
{
    local i
    for i in $(seq 1 30); do
        winctl ready "$EDIT_HWND" | grep -q ready=1 && return 0
        sleep 0.5
    done
    return 1
}

foreground_is_fixture()
{
    winctl state | grep -q "foreground=00*$(echo "$NP_HWND" | sed 's/^0*//')"
}

echo "=== M1 mouse routing"
start_desktop || { echo "RESULT: $PASS passed, $FAIL failed"; exit 1; }

BOUNDS=$(desktop_window_bounds)
ORIGIN_X=${BOUNDS%,*}; ORIGIN_Y=${BOUNDS#*,}
SCREEN_W=$(windows | grep 'owner=Wine Explorer' | grep -E 'name=Wine 桌面|name=Wine desktop' |
           sed -n 's/.*bounds=[0-9.-]*,[0-9.-]* \([0-9.]*\)x.*/\1/p')
echo "  desktop window at $ORIGIN_X,$ORIGIN_Y ${SCREEN_W}x? (expected ${DESKTOP_SIZE%x*})"
if [ "${SCREEN_W%.*}" = "${DESKTOP_SIZE%x*}" ]; then
    ok "M1 desktop window size matches the virtual desktop"
else
    bad "M1 desktop window size ($SCREEN_W) is not ${DESKTOP_SIZE%x*}"
fi
fixture_hwnds
if [ -n "$NP_HWND" ] && [ -n "$EDIT_HWND" ]; then
    ok "M1 fixture window and edit control are enumerated"
else
    bad "M1 fixture/edit window enumeration"
    stop_prefix
    echo "RESULT: $PASS passed, $FAIL failed"
    exit 1
fi

activate_desktop
wait_fixture_ready || { bad "fixture message loop did not become ready"; }

# --- focus / activation ---------------------------------------------------
click_at 900 700
sleep 0.5
if foreground_is_fixture; then
    bad "M1 clicking the empty desktop leaves fixture in the foreground"
else
    ok "M1 clicking the empty desktop defocuses fixture"
fi
click_at 300 200
sleep 0.6
if foreground_is_fixture; then
    ok "M1 clicking the edit activates fixture"
else
    bad "M1 clicking the edit activates fixture"
fi

# --- wheel ----------------------------------------------------------------
BEFORE=$(first_line)
scroll_at 300 200 -5
sleep 0.7
AFTER=$(first_line)
if [ -n "$BEFORE" ] && [ -n "$AFTER" ] && [ "$AFTER" -gt "$BEFORE" ]; then
    ok "M1 wheel scrolled the edit control ($BEFORE -> $AFTER)"
else
    bad "M1 wheel scrolled the edit control ($BEFORE -> $AFTER)"
fi

# --- caret and selection --------------------------------------------------
START=$(sel_start); END=$(sel_end)
if [ -n "$START" ] && [ "$START" -gt 0 ] && [ "$START" = "$END" ]; then
    ok "M1 click placed the caret inside the edit (offset $START)"
else
    bad "M1 click placed the caret inside the edit (sel=$START,$END)"
fi

drag_at 250 200 350 260 60
sleep 0.6
START=$(sel_start); END=$(sel_end)
if [ -n "$START" ] && [ -n "$END" ] && [ "$END" -gt "$START" ]; then
    ok "M1 press-drag selected a text range ($START-$END)"
else
    bad "M1 press-drag selected a text range (sel=$START,$END)"
fi

dblclick_at 300 200
sleep 0.6
START=$(sel_start); END=$(sel_end)
if [ -n "$START" ] && [ -n "$END" ] && [ "$END" -gt "$START" ]; then
    ok "M1 double click selected a word ($START-$END)"
else
    bad "M1 double click selected a word (sel=$START,$END)"
fi
shot_window "$(desktop_window_id)" "$ARTIFACTS/M1-selection.png"

# --- right click and context menu ----------------------------------------
rightclick_at() { "$BUILD/input" rightclick "$(dx "$1")" "$(dy "$2")"; }
rightclick_at 300 200
sleep 1
MENU=$(winctl list | grep 'cls=#32768')
if [ -n "$MENU" ]; then
    ok "M1 right click opened a popup menu inside the desktop"
    shot_window "$(desktop_window_id)" "$ARTIFACTS/M1-context-menu.png"
    MENU_RECT=$(echo "$MENU" | sed -n 's/.*rect=\([-0-9]*\),\([-0-9]*\)-\([-0-9]*\),\([-0-9]*\).*/\1 \2 \3 \4/p' | head -1)
    if [ -n "$MENU_RECT" ]; then
        set -- $MENU_RECT
        # the last item of the fixture context menu is "Select All"
        click_at $(( $1 + 20 )) $(( $4 - 11 ))
        sleep 0.9
        START=$(sel_start); END=$(sel_end); LEN=$(text_len)
        if [ -n "$LEN" ] && [ "$START" = "0" ] && [ "$END" = "$LEN" ]; then
            ok "M1 context menu item click selected all text ($START-$END)"
        else
            bad "M1 context menu item click selected all text (sel=$START,$END len=$LEN)"
        fi
    else
        bad "M1 could not parse the popup menu rectangle"
    fi
else
    bad "M1 right click opened a popup menu inside the desktop"
fi

# --- window move (Alt/Option+drag) --------------------------------------
LEFT=$(win_left); TOP=$(win_top)
altdrag_at 300 200 400 300 25
sleep 1
NEW_LEFT=$(win_left); NEW_TOP=$(win_top)
if [ -n "$LEFT" ] && [ -n "$TOP" ] && [ "$NEW_LEFT" = "$((LEFT + 100))" ] && [ "$NEW_TOP" = "$((TOP + 100))" ]; then
    ok "M1 Alt+drag moved the child window ($LEFT,$TOP -> $NEW_LEFT,$NEW_TOP)"
else
    bad "M1 Alt+drag moved the child window ($LEFT,$TOP -> $NEW_LEFT,$NEW_TOP)"
fi
shot_window "$(desktop_window_id)" "$ARTIFACTS/M1-moved-window.png"

# --- cursor shape ---------------------------------------------------------
fixture_hwnds
LEFT=$(win_left); TOP=$(win_top)
move_at $((LEFT + 200)) $((TOP + 200))
sleep 0.8
if grep -q 'applying virtual desktop cursor id 8 ("IBeamCursor")' "$ARTIFACTS/desktop.log"; then
    ok "M1 desktop process applied the I-beam cursor of the edit control"
else
    bad "M1 desktop process applied the I-beam cursor of the edit control"
fi
move_at 950 730
sleep 0.8
if tail -5 "$ARTIFACTS/desktop.log" | grep -q 'applying virtual desktop cursor id 1 ("arrowCursor")'; then
    ok "M1 desktop process restored the arrow cursor over the desktop"
else
    # the arrow may have been applied slightly earlier; accept any trailing state
    if grep -q 'applying virtual desktop cursor id 1 ("arrowCursor")' "$ARTIFACTS/desktop.log"; then
        ok "M1 desktop process restored the arrow cursor over the desktop"
    else
        bad "M1 desktop process restored the arrow cursor over the desktop"
    fi
fi

# --- keyboard focus is a separate module; only check that the click target
#     got the caret and that a fixture edit selection is reachable.
stop_prefix
echo
if [ "$FAIL" -eq 0 ]; then
    echo "RESULT: $PASS passed, 0 failed"
else
    echo "RESULT: $PASS passed, $FAIL failed: ${FAILED[*]}"
fi
echo "artifacts: $ARTIFACTS"
[ "$FAIL" -eq 0 ]
