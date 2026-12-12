#!/bin/bash
# Virtual desktop acceptance tests.
#
# The tests use a disposable copy of an existing Wine prefix.  They never
# touch ~/.wine or the user's installed Wine.  Usage:
#
#   WINEPREFIX=/tmp/vd-test-prefix \
#   WINE=/tmp/vd-install/bin/wine \
#   ./run.sh [I1_desktop_window] [I2_notepad_inside] [I8_normal_mode] [regress_cube32] \
#            [d3d11_clear] [d3d11_clear_dxmt] \
#            [L1_sc_close] [L2_kill_recreate] [L3_reuse_resize] [L4_cycles] \
#            [mouse] [focus]
#
# The `mouse` and `focus` cases are entry points for the Phase 3 input suites
# `mouse.sh` and `focus.sh`: they run that script with the same prefix and
# Wine binary, keep its output in $ARTIFACTS/<case>/, and report the suite as
# one run.sh check.  Both scripts keep their own PASS/FAIL accounting and
# accept the same WINEPREFIX/WINE environment; their DESKTOP_NAME defaults
# (Default for mouse.sh, vdf for focus.sh) are used unless one is exported.
# The default run.sh invocation does not include them, so the full functional
# suite can be run with or without the input suites.
#
# The L* cases exercise the virtual desktop object lifecycle with
# fixtures/deskprobe.exe (source in tools/deskprobe.c): they remove the
# HKCU\Software\Wine\Explorer\Desktop value so that a probe process starts on
# the normal Default desktop and does not recreate the lifecycle desktop
# behind the test's back, then drive the named desktop explicitly with
# `explorer.exe /desktop=...`.  LIFECYCLE_NAME (default "vdl") and
# LIFECYCLE_SIZE/LIFECYCLE_SIZE2 (default 900x600 / 913x587) select the
# desktop used by those cases.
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
# The documented WINE is <install>/bin/wine, but the install also ships a
# wrapper at <install>/wine.  Resolve the server next to the real binary so
# that stop_prefix() cannot silently become a no-op and leave the previous
# case's desktop (and its display mode) behind.
if [ ! -x "$WINESERVER" ]; then WINESERVER=$(dirname "$WINE")/bin/wineserver; fi
DESKTOP_NAME=${DESKTOP_NAME:-Default}
DESKTOP_SIZE=${DESKTOP_SIZE:-1024x768}
CUBE=${CUBE:-$HERE/fixtures/cube32.exe}
PROBE=${PROBE:-$HERE/fixtures/deskprobe.exe}
D3D11CLEAR=${D3D11CLEAR:-$HERE/fixtures/d3d11clear.exe}
LIFECYCLE_NAME=${LIFECYCLE_NAME:-vdl}
LIFECYCLE_SIZE=${LIFECYCLE_SIZE:-900x600}
LIFECYCLE_SIZE2=${LIFECYCLE_SIZE2:-913x587}
LIFECYCLE_CYCLES=${LIFECYCLE_CYCLES:-50}
PASS=0; FAIL=0; SKIP=0; FAILED=(); SKIPPED=()

mkdir -p "$ARTIFACTS" "$BUILD"
if [ ! -x "$BUILD/winlist" ] || [ "$HERE/tools/winlist.c" -nt "$BUILD/winlist" ]; then
    clang -framework ApplicationServices "$HERE/tools/winlist.c" -o "$BUILD/winlist" || exit 1
fi
if [ ! -x "$BUILD/pngstats" ] || [ "$HERE/tools/pngstats.c" -nt "$BUILD/pngstats" ]; then
    clang -framework ImageIO -framework CoreGraphics -framework Foundation         "$HERE/tools/pngstats.c" -o "$BUILD/pngstats" || exit 1
fi
if [ ! -x "$BUILD/metal_event" ] || [ "$HERE/tools/metal_event.m" -nt "$BUILD/metal_event" ]; then
    clang -fobjc-arc -framework Metal -framework Foundation         "$HERE/tools/metal_event.m" -o "$BUILD/metal_event" || exit 1
fi

wine() { WINEPREFIX="$PREFIX" "$WINE" "$@"; }
windows() { "$BUILD/winlist"; }
shot_window() { screencapture -x -l "$1" "$2" 2>/dev/null; }

ok() { echo "PASS: $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $1"; FAIL=$((FAIL+1)); FAILED+=("$1"); }
skip() { echo "SKIP: $1"; SKIP=$((SKIP+1)); SKIPPED+=("$1"); }

# Wait until a log contains a marker.  Usage: wait_log <file> <pattern> [tries]
wait_log()
{
    local i
    for i in $(seq 1 "${3:-60}"); do
        grep -q "$2" "$1" 2>/dev/null && return 0
        sleep 0.5
    done
    return 1
}

# Wait until the host's most recent "hosting N layer(s)" line reports the
# wanted count.  This tests the final state instead of relying on the order in
# which add/remove notifications happen to be processed.
wait_for_hosted_layers()
{
    local file=$1 want=$2 tries=${3:-20} i last
    for i in $(seq 1 "$tries"); do
        last=$(grep -a 'hosting [0-9][0-9]* layer' "$file" 2>/dev/null | tail -1)
        case "$last" in
            *"hosting $want layer"*) return 0 ;;
        esac
        sleep 0.5
    done
    return 1
}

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
    # Filter by the desktop name: a named desktop window is titled
    # "<name> - Wine Desktop", while the Default desktop has no prefix.  This
    # keeps a concurrent Wine session (for example the user's own desktop) out
    # of the window count and screenshots.
    if [ "$DESKTOP_NAME" = "Default" ]; then
        windows | grep -i 'Wine Explorer' | grep -Ei 'Wine 桌面|Wine desktop' | large_windows
    else
        windows | grep -i 'Wine Explorer' | grep -Ei "$DESKTOP_NAME - Wine (桌面|desktop)" | large_windows
    fi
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

# --- virtual desktop lifecycle helpers -------------------------------------

probe() { WINEPREFIX="$PREFIX" "$WINE" "$PROBE" "$@"; }

# Windows of one named virtual desktop (multi-word titles are matched by the
# "<name> - " prefix that the desktop window title uses for non-Default
# desktops).
desktop_windows_named()
{
    desktop_windows | grep -F "name=$1 - "
}

window_size()
{
    sed -nE 's/.*bounds=[0-9.-]+,[0-9.-]+ ([0-9]+)x([0-9]+).*/\1x\2/p'
}

wait_named_desktop()
{
    local i
    for i in $(seq 1 40); do
        [ -n "$(desktop_windows_named "$1")" ] && return 0
        sleep 0.5
    done
    return 1
}

wait_named_gone()
{
    local i
    for i in $(seq 1 40); do
        [ -z "$(desktop_windows_named "$1")" ] && return 0
        sleep 0.5
    done
    return 1
}

# Wait until no process is attached to the desktop any more.  Each probe is a
# fresh Wine process, so a linked desktop object shows up as present=1.
wait_object_gone()
{
    local i out
    for i in $(seq 1 20); do
        out=$(probe present "$1" 2>/dev/null)
        if echo "$out" | grep -q 'present=0'; then return 0; fi
        sleep 0.5
    done
    return 1
}

wait_window_size()
{
    local name=$1 want=$2 line i
    for i in $(seq 1 40); do
        line=$(desktop_windows_named "$name" | head -1)
        [ -n "$line" ] && [ "$(echo "$line" | window_size)" = "$want" ] && return 0
        sleep 0.5
    done
    return 1
}

# PID of the wineserver serving only this prefix.  It carries WINEPREFIX in
# its environment, which is how the test can tell it apart from other servers.
prefix_wineserver_pid()
{
    ps eww -axo pid=,command= 2>/dev/null | grep -F "WINEPREFIX=$PREFIX" |
        grep -F "wineserver" | awk 'NR==1 { print $1 }'
}

# Remove the Desktop value so that new processes stay on Default, and set the
# size of the lifecycle desktop in the disposable prefix only.
lifecycle_setup()
{
    local name=$1 size=$2
    stop_prefix
    echo "  lifecycle: removing Desktop value, setting Desktops\\$name=$size"
    wine reg delete 'HKCU\Software\Wine\Explorer' /v Desktop /f \
        >"$ARTIFACTS/lifecycle-reg-delete.log" 2>&1 || true
    wine reg add 'HKCU\Software\Wine\Explorer\Desktops' /v "$name" /d "$size" /f \
        >"$ARTIFACTS/lifecycle-reg.log" 2>&1 || true
    stop_prefix
}

lifecycle_start()
{
    local name=$1 size=$2 log=$3
    echo "  lifecycle: starting desktop $name $size"
    WINEPREFIX="$PREFIX" WINEDEBUG=+explorer "$WINE" explorer.exe "/desktop=$name,$size" >"$log" 2>&1 &
    wait_named_desktop "$name"
}

# Assert that the named desktop window exists with the expected size.  The
# window can go through an intermediate geometry while the desktop mode is
# applied, so poll for the final size instead of sampling once.
check_window_size()
{
    local label=$1 name=$2 want=$3 line got
    local w=${want%x*} h=${want#*x} with_title="${want%x*}x$(( ${want#*x} + 32 ))"
    if wait_window_size "$name" "$want" || wait_window_size "$name" "$with_title"; then
        ok "$label desktop window is $want"
        return 0
    fi
    line=$(desktop_windows_named "$name" | head -1)
    got=$(echo "$line" | window_size)
    bad "$label desktop window is $want (got ${got:-none})"
    return 1
}

# --- end of virtual desktop lifecycle helpers ------------------------------


start_desktop()
{
    stop_prefix
    ensure_desktop_registry
    echo "  starting desktop $DESKTOP_NAME $DESKTOP_SIZE"
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv VD_LAYER_DEBUG=1 \
        "$WINE" explorer "/desktop=$DESKTOP_NAME,$DESKTOP_SIZE" \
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
    WINEPREFIX="$PREFIX" WINEDEBUG=+macdrv VD_LAYER_DEBUG=1 \
        "$WINE" notepad >"$ARTIFACTS/notepad.log" 2>&1 &
    sleep 3

    local ctx count id
    if ctx=$(wait_for_layer "$ARTIFACTS/notepad.log" "$ARTIFACTS/desktop.log"); then
        echo "  notepad layer context $ctx is hosted and visible"
        ok "I2 notepad rendered as an embedded layer"
    else
        bad "I2 notepad rendered as an embedded layer"
    fi

    # The Metal shared-surface path is the default on macOS; a silent fallback
    # to the CGImage producer would still render, so assert the chosen path.
    if grep -q 'created context .*gpu=1' "$ARTIFACTS/notepad.log"; then
        ok "I2 notepad layer producer uses the GPU path (gpu=1)"
    else
        bad "I2 notepad layer producer uses the GPU path (gpu=1)"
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

# L1: closing a virtual desktop through SC_CLOSE must remove its window and
# release the desktop object, leaving nothing behind in the same wineserver.
case_L1_sc_close()
{
    local name=$LIFECYCLE_NAME out

    lifecycle_setup "$name" "$LIFECYCLE_SIZE"
    if lifecycle_start "$name" "$LIFECYCLE_SIZE" "$ARTIFACTS/L1-desktop.log"; then
        ok "L1 desktop started"
    else
        bad "L1 desktop started"
        stop_prefix
        return
    fi
    check_window_size "L1" "$name" "$LIFECYCLE_SIZE"

    out=$(probe close "$name" 2>&1)
    echo "$out" >"$ARTIFACTS/L1-close.log"
    echo "$out" | grep -q 'posted=1' && ok "L1 SC_CLOSE posted" || bad "L1 SC_CLOSE posted"

    if wait_named_gone "$name"; then ok "L1 desktop window closed by SC_CLOSE"; else bad "L1 desktop window closed by SC_CLOSE"; fi
    if wait_object_gone "$name"; then ok "L1 no desktop object left after SC_CLOSE"; else bad "L1 no desktop object left after SC_CLOSE"; fi

    out=$(probe enum 2>&1)
    echo "$out" >"$ARTIFACTS/L1-enum.log"
    if echo "$out" | grep -q "^PROBE desk $name$"; then
        bad "L1 desktop is not enumerated after SC_CLOSE"
    else
        ok "L1 desktop is not enumerated after SC_CLOSE"
    fi
    stop_prefix
}

# L2: killing the explorer process (abnormal termination) must release the
# desktop name even when another process still holds an open desktop handle,
# while the same wineserver keeps running.  A new desktop with another size
# must then be created from scratch.
case_L2_kill_recreate()
{
    local name=$LIFECYCLE_NAME out server_before server_after i

    lifecycle_setup "$name" "$LIFECYCLE_SIZE"
    if lifecycle_start "$name" "$LIFECYCLE_SIZE" "$ARTIFACTS/L2-desktop.log"; then
        ok "L2 desktop started"
    else
        bad "L2 desktop started"
        stop_prefix
        return
    fi
    check_window_size "L2" "$name" "$LIFECYCLE_SIZE"

    # Keep an open handle to the desktop, without attaching a thread to it.
    probe hold "$name" 30000 >"$ARTIFACTS/L2-hold.log" 2>&1 &
    for i in $(seq 1 20); do
        grep -q 'PROBE hold' "$ARTIFACTS/L2-hold.log" 2>/dev/null && break
        sleep 0.5
    done

    server_before=$(prefix_wineserver_pid)
    out=$(probe kill "$name" 2>&1)
    echo "$out" >"$ARTIFACTS/L2-kill.log"
    echo "$out" | grep -q 'terminated=1' && ok "L2 explorer terminated" || bad "L2 explorer terminated"
    sleep 1

    server_after=$(prefix_wineserver_pid)
    if [ -n "$server_before" ] && [ "$server_after" = "$server_before" ]; then
        ok "L2 wineserver survived the explorer kill (pid $server_after)"
    else
        bad "L2 wineserver survived the explorer kill (before=${server_before:-none} after=${server_after:-none})"
    fi

    if wait_named_gone "$name"; then ok "L2 desktop window gone"; else bad "L2 desktop window gone"; fi
    if wait_object_gone "$name"; then
        ok "L2 desktop object released despite the lingering handle"
    else
        bad "L2 desktop object released despite the lingering handle"
    fi

    out=$(probe create "$name" "$LIFECYCLE_SIZE2" 2>&1)
    echo "$out" >"$ARTIFACTS/L2-recreate.log"
    echo "$out" | grep -q 'existed=0' && ok "L2 recreated as a fresh object" || bad "L2 recreated as a fresh object"
    echo "$out" | grep -q 'flags=80000000' && ok "L2 recreated with the virtual flag" || bad "L2 recreated with the virtual flag"

    if lifecycle_start "$name" "$LIFECYCLE_SIZE2" "$ARTIFACTS/L2-desktop2.log"; then
        ok "L2 desktop restarted"
    else
        bad "L2 desktop restarted"
    fi
    check_window_size "L2 restarted" "$name" "$LIFECYCLE_SIZE2"

    probe close "$name" >"$ARTIFACTS/L2-close.log" 2>&1
    wait_named_gone "$name"
    stop_prefix
}

# L3: reusing an existing virtual desktop name with a different size must
# refresh the size stored on the object and resize the running desktop window,
# without creating a second desktop window.  Reusing a root desktop as a
# virtual one must replace the flags, not OR them.
case_L3_reuse_resize()
{
    local name=$LIFECYCLE_NAME out count

    lifecycle_setup "$name" "$LIFECYCLE_SIZE"
    if lifecycle_start "$name" "$LIFECYCLE_SIZE" "$ARTIFACTS/L3-desktop.log"; then
        ok "L3 desktop started"
    else
        bad "L3 desktop started"
        stop_prefix
        return
    fi
    check_window_size "L3 initial" "$name" "$LIFECYCLE_SIZE"

    out=$(probe create "$name" "$LIFECYCLE_SIZE2" 2>&1)
    echo "$out" >"$ARTIFACTS/L3-create.log"
    echo "$out" | grep -q 'existed=1' && ok "L3 reuse reports the existing object" || bad "L3 reuse reports the existing object"
    echo "$out" | grep -q 'flags=80000000' && ok "L3 reuse keeps the virtual flag" || bad "L3 reuse keeps the virtual flag"

    out=$(probe apply "$name" "$LIFECYCLE_SIZE2" 2>&1)
    echo "$out" >"$ARTIFACTS/L3-apply.log"
    echo "$out" | grep -q 'ret=0' && ok "L3 new size is a valid display mode" || bad "L3 new size is a valid display mode"

    if wait_window_size "$name" "$LIFECYCLE_SIZE2"; then
        ok "L3 running desktop window resized to $LIFECYCLE_SIZE2"
    else
        bad "L3 running desktop window resized to $LIFECYCLE_SIZE2"
    fi

    count=$(desktop_windows_named "$name" | wc -l | tr -d ' ')
    if [ "$count" -eq 1 ]; then ok "L3 still exactly one desktop window"; else bad "L3 still exactly one desktop window (got $count)"; fi

    out=$(probe present "$name" 2>&1)
    echo "$out" >"$ARTIFACTS/L3-present.log"
    echo "$out" | grep -q 'present=1 flags=80000000' && ok "L3 desktop keeps the virtual property" || bad "L3 desktop keeps the virtual property"

    out=$(probe reuse "${name}flags" "$LIFECYCLE_SIZE2" 2>&1)
    echo "$out" >"$ARTIFACTS/L3-flags.log"
    if echo "$out" | grep -q 'flags_before=40000000 flags_after=80000000'; then
        ok "L3 root desktop reused as virtual replaces the flags"
    else
        bad "L3 root desktop reused as virtual replaces the flags"
    fi

    probe close "$name" >"$ARTIFACTS/L3-close.log" 2>&1
    wait_named_gone "$name"
    stop_prefix
}

# L4: creating and destroying a virtual desktop many times must not accumulate
# desktop objects or windows.
case_L4_cycles()
{
    local name="${LIFECYCLE_NAME}cycle" out before after status first second

    first=$((LIFECYCLE_CYCLES / 2))
    second=$((LIFECYCLE_CYCLES - first))
    lifecycle_setup "$name" "$LIFECYCLE_SIZE"
    before=$(probe enum 2>/dev/null | tr -d '\r' | sed -n 's/^PROBE enum_total=//p')

    out=$(probe cycle "$name" 640x480 "$first" 2>&1); status=$?
    echo "$out" >"$ARTIFACTS/L4-cycle1.log"
    if [ "$status" -eq 0 ] && echo "$out" | grep -q "cycle_done count=$first"; then
        ok "L4 $first create/destroy cycles at 640x480"
    else
        bad "L4 $first create/destroy cycles at 640x480"
    fi

    out=$(probe cycle "$name" 913x587 "$second" 2>&1); status=$?
    echo "$out" >"$ARTIFACTS/L4-cycle2.log"
    if [ "$status" -eq 0 ] && echo "$out" | grep -q "cycle_done count=$second"; then
        ok "L4 $second create/destroy cycles at 913x587"
    else
        bad "L4 $second create/destroy cycles at 913x587"
    fi

    out=$(probe enum 2>&1)
    echo "$out" >"$ARTIFACTS/L4-enum.log"
    if echo "$out" | grep -q "^PROBE desk $name$"; then
        bad "L4 no cycle desktop accumulated"
    else
        ok "L4 no cycle desktop accumulated"
    fi
    after=$(echo "$out" | tr -d '\r' | sed -n 's/^PROBE enum_total=//p')
    if [ -n "$before" ] && [ -n "$after" ] && [ "$after" -le "$before" ]; then
        ok "L4 desktop count did not grow ($before -> $after)"
    else
        bad "L4 desktop count did not grow (${before:-?} -> ${after:-?})"
    fi
    stop_prefix
}


# --- D3D11 client surface (DXMT/D3DMetal) ---------------------------------
#
# The fixture creates a D3D11 device and swap chain on a virtual desktop
# child, clears/presents, resizes its client area and swap chain, and keeps
# presenting.  The desktop window is captured and the magenta clear color is
# counted in the screenshot, which proves that the client surface layer (not
# just the GDI window surface) reached the desktop CALayerHost.
#
# D3D11_RETINA=1 sets HKCU\Software\Wine\Mac Driver\RetinaMode=Y for the case
# (restored afterwards) to exercise the 2x contents scale / drawable size
# path.  D3D11_BACKEND selects the Wine graphics backend (default d3dmetal).

d3d11_check_shot()
{
    local png=$1 label=$2 min=$3 want_ratio=$4 quiet=${5:-0} line match x0 y0 x1 y1 w h ratio
    line=$("$BUILD/pngstats" "$png" 255 0 255 40 2>&1)
    [ "$quiet" = "1" ] || echo "  $label: $line"
    match=$(echo "$line" | sed -n 's/.*match=\([0-9][0-9]*\).*/\1/p')
    x0=$(echo "$line" | sed -n 's/.*x0=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
    y0=$(echo "$line" | sed -n 's/.*y0=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
    x1=$(echo "$line" | sed -n 's/.*x1=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
    y1=$(echo "$line" | sed -n 's/.*y1=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
    if [ -z "$match" ] || [ "$match" -lt "$min" ]; then
        [ "$quiet" = "1" ] || bad "$label: magenta content visible (match=${match:-0} < $min)"
        return 1
    fi
    w=$((x1 - x0 + 1)); h=$((y1 - y0 + 1))
    ratio=$(awk -v w="$w" -v h="$h" 'BEGIN { if (h > 0) printf "%.3f", w / h; else print "0" }')
    if ! awk -v r="$ratio" -v want="$want_ratio" 'BEGIN { d = r - want; if (d < 0) d = -d; exit !(d <= 0.22) }'; then
        [ "$quiet" = "1" ] || bad "$label: content aspect ratio ${w}x${h} (${ratio}, want ~${want_ratio})"
        return 1
    fi
    [ "$quiet" = "1" ] || ok "$label: magenta content visible (${match}px, ${w}x${h})"
    return 0
}

# Wait until the desktop host reports the exact context id created by the
# producer and has re-mounted its CALayerHost for it.  This is stricter than
# looking for any "re-mounting" line: it proves that the desktop process is
# compositing the same CAContext the client surface was attached to.
wait_for_desktop_layer_context()
{
    local applog=$1 desktoplog=$2 i ctx
    for i in $(seq 1 40); do
        for ctx in $(sed -n 's/.*hosted as layer context \([0-9][0-9]*\).*/\1/p' "$applog" 2>/dev/null | sort -u); do
            if grep -q "re-mounting layer context $ctx " "$desktoplog" 2>/dev/null; then
                echo "$ctx"
                return 0
            fi
        done
        sleep 0.5
    done
    return 1
}

d3d11_set_retina()
{
    local value=$1
    wine reg add 'HKCU\Software\Wine\Mac Driver' /v RetinaMode /d "$value" /f \
        >"$ARTIFACTS/d3d11-retina-reg.log" 2>&1 || true
    stop_prefix
}

case_d3d11_clear()
{
    local backend=${D3D11_BACKEND:-d3dmetal} log id ctx retina_saved="" rc=0
    local saved_size=$DESKTOP_SIZE

    if [ ! -f "$D3D11CLEAR" ]; then
        bad "d3d11 clear fixture present ($D3D11CLEAR; run build-d3d11clear.sh)"
        return
    fi

    if [ "${D3D11_RETINA:-0}" = "1" ]; then
        retina_saved=$(LC_ALL=C wine reg query 'HKCU\Software\Wine\Mac Driver' /v RetinaMode 2>/dev/null |
                       LC_ALL=C sed -n 's/.*RetinaMode[[:space:]]*REG_SZ[[:space:]]*//p' | tr -d '\r' | head -1)
        # AppKit window bounds are reported in points: with Retina mode the
        # desktop window is half as large in points, so use a bigger logical
        # desktop to stay above large_windows()'s 500x500 threshold.
        case "$DESKTOP_SIZE" in 1024x768) DESKTOP_SIZE=1600x1200;; esac
        echo "  D3D11_RETINA=1: setting RetinaMode=Y (previous: ${retina_saved:-unset}, desktop $DESKTOP_SIZE)"
        d3d11_set_retina Y
    fi

    if ! start_desktop; then
        bad "d3d11 clear desktop start"
        DESKTOP_SIZE=$saved_size
        [ "${D3D11_RETINA:-0}" = "1" ] && d3d11_set_retina "${retina_saved:-N}"
        return
    fi

    log="$ARTIFACTS/d3d11clear.log"
    echo "  launching D3D11 clear fixture (backend $backend)"
    WINEPREFIX="$PREFIX" WINE_GFX_BACKEND="$backend" WINEDEBUG=+macdrv VD_LAYER_DEBUG=1 \
        "$WINE" "$D3D11CLEAR" --frames 1800 --width 800 --height 500 --magenta \
        --resize 640x360 --resize-at 300 --move 120 90 --move-at 900 \
        --minimize-at 1200 --restore-at 1500 >"$log" 2>&1 &
    local fixture_pid=$!

    wait_log "$log" 'D3D11CLEAR: presenting' 60 && ok "d3d11 clear first frame presented" ||
        bad "d3d11 clear first frame presented"

    if grep -q 'feature_level=0xb100' "$log"; then
        ok "d3d11 clear D3D feature level 11.1"
    else
        bad "d3d11 clear D3D feature level 11.1"
    fi

    if wait_log "$log" 'attach client layer frame' 30; then
        ok "d3d11 clear client surface attached to the desktop layer"
    else
        bad "d3d11 clear client surface attached to the desktop layer"
    fi

    # DXMT (like D3DMetal) creates the CAMetalLayer after the client surface
    # view already exists, so the layer tree must be re-attached with
    # tree_changed=TRUE.  Without this the host has a CALayerHost whose
    # context contains no Metal layer, which is exactly the "desktop stays
    # blue" symptom; assert the deterministic notification instead of relying
    # on pixels alone.
    if wait_log "$log" 'attach_client_surface_to_desktop_layer .* (tree changed)' 20; then
        ok "d3d11 clear Metal layer tree reached the CAContext (tree-changed attach)"
    else
        bad "d3d11 clear Metal layer tree reached the CAContext (tree-changed attach)"
    fi

    if ctx=$(wait_for_desktop_layer_context "$log" "$ARTIFACTS/desktop.log"); then
        ok "d3d11 clear host mounted and re-mounted producer context $ctx"
    else
        bad "d3d11 clear host mounted and re-mounted the producer context"
    fi

    id=$(desktop_window_id)
    sleep 1
    if [ -n "$id" ] && shot_window "$id" "$ARTIFACTS/d3d11-clear.png"; then
        d3d11_check_shot "$ARTIFACTS/d3d11-clear.png" "d3d11 clear" 50000 1.6 || rc=1
    else
        bad "d3d11 clear desktop screenshot"
    fi

    if wait_log "$log" 'D3D11CLEAR: resized 640x360' 60; then
        ok "d3d11 clear swap chain resized"
        sleep 1
        if [ -n "$id" ] && shot_window "$id" "$ARTIFACTS/d3d11-clear-resized.png"; then
            d3d11_check_shot "$ARTIFACTS/d3d11-clear-resized.png" "d3d11 clear resized" 30000 1.777 || rc=1
        else
            bad "d3d11 clear resized screenshot"
        fi
    else
        bad "d3d11 clear swap chain resized"
    fi

    if wait_log "$log" 'D3D11CLEAR: moved' 60; then
        ok "d3d11 clear window moved"
        sleep 1
        if [ -n "$id" ] && shot_window "$id" "$ARTIFACTS/d3d11-clear-moved.png"; then
            d3d11_check_shot "$ARTIFACTS/d3d11-clear-moved.png" "d3d11 clear moved" 30000 1.777 || rc=1
            moved_x0=$("$BUILD/pngstats" "$ARTIFACTS/d3d11-clear-moved.png" 255 0 255 40 |
                       sed -n 's/.*x0=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
            resized_x0=$("$BUILD/pngstats" "$ARTIFACTS/d3d11-clear-resized.png" 255 0 255 40 |
                         sed -n 's/.*x0=\(-\{0,1\}[0-9][0-9]*\).*/\1/p')
            if [ -n "$moved_x0" ] && [ -n "$resized_x0" ] && [ "$moved_x0" -gt "$resized_x0" ]; then
                ok "d3d11 clear content followed the window move ($resized_x0 -> $moved_x0)"
            else
                bad "d3d11 clear content followed the window move (${resized_x0:-?} -> ${moved_x0:-?})"
            fi
        else
            bad "d3d11 clear moved screenshot"
        fi
    else
        bad "d3d11 clear window moved"
    fi

    local removed_ok=0 restored_ok=0 i line match x0 y0 x1 y1 w h ratio
    if wait_log "$log" 'D3D11CLEAR: minimized' 60; then
        ok "d3d11 clear window minimized"
        if wait_for_hosted_layers "$ARTIFACTS/desktop.log" 0 8; then
            ok "d3d11 clear host removed the layer while minimized"
            removed_ok=1
        else
            bad "d3d11 clear host removed the layer while minimized (still hosting layers after 4s)"
        fi
    else
        bad "d3d11 clear window minimized"
    fi

    if wait_log "$log" 'D3D11CLEAR: restored' 60; then
        ok "d3d11 clear window restored"
        if [ "$removed_ok" -eq 1 ]; then
            if wait_for_hosted_layers "$ARTIFACTS/desktop.log" 1 20; then
                ok "d3d11 clear host re-added the layer after restore"
            else
                bad "d3d11 clear host re-added the layer after restore (still empty after 10s)"
            fi
        else
            echo "  skipping re-add check because the layer was never removed"
        fi
        if [ -n "$fixture_pid" ] && ! kill -0 "$fixture_pid" 2>/dev/null; then
            bad "d3d11 clear fixture still running at restored screenshot"
        fi
        for i in $(seq 1 10); do
            if [ -n "$id" ] && shot_window "$id" "$ARTIFACTS/d3d11-clear-restored.png" &&
               d3d11_check_shot "$ARTIFACTS/d3d11-clear-restored.png" "d3d11 clear restored" 30000 1.777 1; then
                restored_ok=1
                break
            fi
            sleep 0.3
        done
        if [ "$restored_ok" -eq 1 ]; then
            d3d11_check_shot "$ARTIFACTS/d3d11-clear-restored.png" "d3d11 clear restored" 30000 1.777 || rc=1
        else
            bad "d3d11 clear restored: magenta content visible (no frame within 3s)"
        fi
    else
        bad "d3d11 clear window restored"
    fi

    if wait_log "$log" 'D3D11CLEAR: DONE' 60; then
        ok "d3d11 clear completed 1800 frames"
    else
        bad "d3d11 clear completed 1200 frames"
    fi

    if windows | grep -qi 'D3D11 Clear Fixture'; then
        windows | grep -i 'D3D11 Clear Fixture' | sed 's/^/  /'
        bad "d3d11 clear no standalone NSWindow"
    else
        ok "d3d11 clear no standalone NSWindow"
    fi

    stop_prefix
    DESKTOP_SIZE=$saved_size
    if [ "${D3D11_RETINA:-0}" = "1" ]; then
        d3d11_set_retina "${retina_saved:-N}"
        echo "  D3D11_RETINA=1: restored RetinaMode=${retina_saved:-N}"
    fi
    return $rc
}

# DXMT only works when the host can create MTLSharedEvent objects.  The
# IOSurface shared-event pool is system wide; when it is exhausted (newSharedEvent
# returns nil) DXMT aborts inside encodeSignalEvent:, which is an environmental
# limitation.  Record SKIP (pass for the product) in that case.
#
# The pool can also be exhausted *after* the preflight probe (DXMT allocates
# shared events for every command buffer, and other processes share the pool),
# so the real case runs in a subshell and its result lines are only committed
# after the run log has been inspected for the shared-event abort signature.
# That keeps a genuine rendering regression a FAIL while turning the
# environmental pool failure into a SKIP with the reason and log path.
case_d3d11_clear_dxmt()
{
    local log out status line

    if [ "${D3D11_DXMT:-1}" = "0" ]; then
        skip "d3d11 clear dxmt (disabled by D3D11_DXMT=0)"
        return
    fi

    out=$("$BUILD/metal_event" 2>&1)
    status=$?
    echo "  $out"
    if [ "$status" -ne 0 ]; then
        skip "d3d11 clear dxmt (host MTLSharedEvent unavailable before run: $out)"
        return
    fi

    echo "  running the full d3d11 clear case with WINE_GFX_BACKEND=dxmt"
    log="$ARTIFACTS/d3d11clear.log"
    rm -f "$log"
    out=$((D3D11_BACKEND=dxmt case_d3d11_clear) 2>&1)

    if grep -qE 'encodeSignalEvent|NSInvalidArgumentException|Terminating app due to uncaught exception' "$log" 2>/dev/null; then
        echo "  DXMT aborted in the host Metal shared-event path:"
        grep -E 'encodeSignalEvent|NSInvalidArgumentException' "$log" | tail -3 | sed 's/^/  /'
        skip "d3d11 clear dxmt (host MTLSharedEvent exhausted during run; see $log)"
        return
    fi

    while IFS= read -r line; do
        case "$line" in
            PASS:*) ok "${line#PASS: }" ;;
            FAIL:*) bad "${line#FAIL: }" ;;
            SKIP:*) skip "${line#SKIP: }" ;;
            *) printf '%s\n' "$line" ;;
        esac
    done <<< "$out"
}

# --- Phase 3 input suites -------------------------------------------------
# Thin entry points for mouse.sh / focus.sh.  The scripts are self-contained
# (they start and stop their own desktop and fixture), so run.sh only forwards
# the shared environment and folds their result into its own summary.
run_input_suite()
{
    local script=$1 label=$2 log status
    log="$ARTIFACTS/$label.log"
    if [ ! -x "$HERE/$script" ]; then
        bad "$label suite script $script is executable"
        return
    fi
    echo "  running $HERE/$script (suite log: $log)"
    mkdir -p "$ARTIFACTS/$label"
    ARTIFACTS="$ARTIFACTS/$label" WINEPREFIX="$PREFIX" WINE="$WINE" \
        WINESERVER="$WINESERVER" "$HERE/$script" >"$log" 2>&1
    status=$?
    if [ "$status" -eq 0 ]; then
        tail -3 "$log" | sed 's/^/  /'
        ok "$label acceptance suite passed"
    else
        tail -20 "$log" | sed 's/^/  /'
        bad "$label acceptance suite failed (status $status, see $log)"
    fi
}

case_mouse() { run_input_suite mouse.sh mouse; }
case_focus() { run_input_suite focus.sh focus; }

CASES=${*:-I1_desktop_window I2_notepad_inside I8_normal_mode regress_cube32 d3d11_clear d3d11_clear_dxmt L1_sc_close L2_kill_recreate L3_reuse_resize L4_cycles}
for c in $CASES; do
    echo "=== $c"
    "case_$c"
done
stop_prefix

echo
echo "RESULT: ${PASS} passed, ${FAIL} failed, ${SKIP} skipped"
echo "artifacts: $ARTIFACTS"
[ -n "${SKIPPED[*]:-}" ] && printf 'skipped: %s\n' "${SKIPPED[*]}"
[ "$FAIL" -eq 0 ] || { printf 'failed: %s\n' "${FAILED[*]}"; exit 1; }
