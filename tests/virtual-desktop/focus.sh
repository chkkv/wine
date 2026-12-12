#!/bin/bash
# Deterministic virtual desktop keyboard/focus acceptance test (Phase 3).
#
# The test runs a Win32 fixture inside a virtual desktop.  The fixture starts
# two target processes, injects mouse and keyboard input with SendInput and
# checks the server focus/foreground/capture and the keyboard messages that
# reach the child windows.  A second, minimal check posts one real macOS key
# event to the desktop process and verifies both the fixture counter and the
# winemac +key trace (the original event target is the desktop window, while
# the routed target is the focused child).
#
# It requires a Wine build of this tree and a disposable prefix copy.  Only
# this prefix is killed; ~/.wine is never touched.
#
#   WINEPREFIX=/tmp/vd-key-prefix WINE=/tmp/vd-install/bin/wine ./focus.sh
#
# Rebuild fixtures/vdfocus.exe after changing tools/vdfocus.c:
#   WINEBUILD=/path/to/build/toolchain/wine-tools/tools/winebuild/winebuild
#   WINEGCC=/path/to/build/toolchain/wine-tools/tools/winegcc/winegcc
#   $WINEGCC -o tests/virtual-desktop/fixtures/vdfocus.exe --wine-objdir /path/to/build #       --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude #       tests/virtual-desktop/tools/vdfocus.c -luser32 -lmsvcrt -lkernel32
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
BUILD="$HERE/build"
ARTIFACTS=${ARTIFACTS:-/tmp/vd-focus-artifacts}
WINE=${WINE:?set WINE to the wine binary built from this tree}
PREFIX=${WINEPREFIX:?set WINEPREFIX to a disposable copy of an existing prefix}
WINESERVER=${WINESERVER:-$(dirname "$WINE")/wineserver}
# The documented WINE is <install>/bin/wine, but the install also ships a
# wrapper at <install>/wine.  Resolve the server next to the real binary so
# that stop_prefix() cannot silently become a no-op and leave the previous
# case's desktop (and its display mode) behind.
if [ ! -x "$WINESERVER" ]; then WINESERVER=$(dirname "$WINE")/bin/wineserver; fi
DESKTOP_NAME=${DESKTOP_NAME:-vdf}
DESKTOP_SIZE=${DESKTOP_SIZE:-900x700}
VDFOCUS=${VDFOCUS:-$HERE/fixtures/vdfocus.exe}
PASS=0; FAIL=0; FAILED=()

mkdir -p "$BUILD" "$ARTIFACTS"
if [ ! -x "$BUILD/winlist" ] || [ "$HERE/tools/winlist.c" -nt "$BUILD/winlist" ]; then
    clang -framework ApplicationServices "$HERE/tools/winlist.c" -o "$BUILD/winlist" || exit 1
fi
if [ ! -x "$BUILD/keyinput" ] || [ "$HERE/tools/keyinput.c" -nt "$BUILD/keyinput" ]; then
    clang -framework ApplicationServices "$HERE/tools/keyinput.c" -o "$BUILD/keyinput" || exit 1
fi
if [ ! -f "$VDFOCUS" ]; then
    echo "missing $VDFOCUS (rebuild it with the winegcc command above)" >&2
    exit 1
fi

wine() { WINEPREFIX="$PREFIX" WINEDEBUG=-all "$WINE" "$@"; }
windows() { "$BUILD/winlist"; }
ok() { echo "PASS: $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $1"; FAIL=$((FAIL+1)); FAILED+=("$1"); }
note() { echo "  $*"; }

stop_prefix()
{
    WINEPREFIX="$PREFIX" "$WINESERVER" -k >/dev/null 2>&1 || true
    sleep 1
}

desktop_window()
{
    windows | grep 'owner=Wine Explorer' | grep -F "name=$DESKTOP_NAME - Wine "
}
desktop_window_id() { desktop_window | sed -n 's/.*id=\([0-9][0-9]*\).*/\1/p'; }
desktop_pid() { desktop_window | sed -n 's/.*pid=\([0-9][0-9]*\).*/\1/p'; }

ensure_registry()
{
    [ "${SKIP_REG_SETUP:-0}" = "1" ] && return 0
    wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$DESKTOP_NAME" /d "$DESKTOP_SIZE" /f \
        >"$ARTIFACTS/reg-desktops.log" 2>&1 || true
    wine reg add 'HKCU\Software\Wine\Explorer' /v Desktop /d "$DESKTOP_NAME" /f \
        >"$ARTIFACTS/reg-desktop.log" 2>&1 || true
    sleep 8
    stop_prefix
}

wait_desktop()
{
    local i
    for i in $(seq 1 60); do
        [ -n "$(desktop_window_id)" ] && return 0
        sleep 0.5
    done
    return 1
}

hexnorm()
{
    printf '%s' "$1" | sed 's/^0*//' | tr 'A-F' 'a-f'
}

# --- start --------------------------------------------------------------
ensure_registry
stop_prefix
echo "  starting desktop $DESKTOP_NAME $DESKTOP_SIZE"
WINEPREFIX="$PREFIX" WINEDEBUG=+key \
    "$WINE" explorer "/desktop=$DESKTOP_NAME,$DESKTOP_SIZE" >"$ARTIFACTS/desktop.log" 2>&1 &
wait_desktop || { echo "could not start the virtual desktop" >&2; exit 1; }
DPID=$(desktop_pid)
note "desktop pid=$DPID window=$(desktop_window | head -1)"

# --- deterministic SendInput focus/keyboard test -----------------------
echo "  running vdfocus host"
timeout 90 env WINEPREFIX="$PREFIX" WINEDEBUG=-all "$WINE" "$VDFOCUS" host >"$ARTIFACTS/vdfocus-host.log" 2>&1
HOST_STATUS=$?
cat "$ARTIFACTS/vdfocus-host.log"
if [ "$HOST_STATUS" -eq 0 ] && grep -q '^RESULT: PASS' "$ARTIFACTS/vdfocus-host.log"; then
    ok "SendInput focus/keyboard fixture passed"
else
    bad "SendInput focus/keyboard fixture passed"
fi
PASS=$((PASS + $(grep -c '^PASS:' "$ARTIFACTS/vdfocus-host.log" || true)))
FAIL=$((FAIL + $(grep -c '^FAIL:' "$ARTIFACTS/vdfocus-host.log" || true)))

# --- minimal real macOS key -> winemac routing trace -------------------
echo "  checking winemac key routing with a real CGEvent"
WINEPREFIX="$PREFIX" WINEDEBUG=-all "$WINE" "$VDFOCUS" target "VDFocus Trace" 100 100 fg \
    >"$ARTIFACTS/trace-target.log" 2>&1 &
TRACE_INFO=
for i in $(seq 1 40); do
    TRACE_INFO=$(wine "$VDFOCUS" query "VDFocus Trace" 2>/dev/null)
    echo "$TRACE_INFO" | grep -q '^window=00000000[0-9a-fA-F]' && break
    sleep 0.25
done
TRACE_WIN=$(echo "$TRACE_INFO" | sed -n 's/^window=0*\([0-9a-fA-F]*\).*/\1/p')
if [ -z "$TRACE_WIN" ]; then
    bad "trace target window exists"
else
    ok "trace target window $TRACE_WIN exists"
    "$BUILD/keyinput" key 0 down --pid "$DPID"
    sleep 0.1
    "$BUILD/keyinput" key 0 up --pid "$DPID"
    sleep 0.8
    TRACE_KEY=$(wine "$VDFOCUS" query "VDFocus Trace" 2>/dev/null | sed -n 's/.* keydown=\([0-9]*\).*/\1/p')
    [ "${TRACE_KEY:-0}" -ge 1 ] && ok "real CGEvent key reaches the focused child" \
        || bad "real CGEvent key reaches the focused child (keydown=${TRACE_KEY:-0})"

    # The event arrives for the desktop window, but the driver must route it
    # to the focused child's top-level window.
    trace_target=$(hexnorm "$TRACE_WIN")
    if grep -q "get_virtual_desktop_key_target.* -> target 0x$trace_target" "$ARTIFACTS/desktop.log" &&
       grep -q "macdrv_send_keyboard_input hwnd 0x$trace_target " "$ARTIFACTS/desktop.log"; then
        ok "winemac +key trace shows routing to child hwnd 0x$trace_target"
    else
        bad "winemac +key trace shows routing to child hwnd 0x$trace_target"
        tail -20 "$ARTIFACTS/desktop.log" >&2
    fi
fi

echo
if [ "$FAIL" -ne 0 ]; then
    echo "RESULT: FAIL ($FAIL failures)"
    printf 'failed: %s\n' "${FAILED[*]}"
    stop_prefix
    exit 1
fi
echo "RESULT: PASS ($PASS checks)"
stop_prefix
exit 0
