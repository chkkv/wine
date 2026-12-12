#!/bin/bash
# Run the virtual desktop layer protocol test.
#
# A pre-existing Wine prefix is required: this script never runs wineboot and
# never creates a prefix.  Because the test creates hidden windows, use a
# disposable copy of an existing prefix when validating changes.
#
#   WINEPREFIX=/tmp/vd-prefix ./run.sh
#
# The test program itself creates its private desktop and positions its hidden
# windows on a secondary monitor.  If no secondary monitor is visible to Wine
# it prints SKIP and exits successfully.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WINE=${WINE:-$ROOT/build/wine/bin/wine}
WINE_BUILD=${WINE_BUILD:-$ROOT/build/build-wine}
TIMEOUT=${TEST_TIMEOUT:-120}
LOG="$HERE/build/proto_test.log"

if [ -z "${WINEPREFIX:-}" ]; then
    echo "error: WINEPREFIX must point to an existing Wine prefix (no prefix is created)" >&2
    exit 2
fi
if [ ! -x "$WINE" ]; then
    echo "error: wine executable not found at $WINE (set WINE)" >&2
    exit 2
fi

WINE_BUILD="$WINE_BUILD" "$HERE/build.sh" || exit 1

mkdir -p "$HERE/build"
WINEPREFIX="$WINEPREFIX" WINEDEBUG="${WINEDEBUG:--all}" \
    timeout "$TIMEOUT" "$WINE" "$HERE/build/proto_test.exe" >"$LOG" 2>&1
status=$?

grep -E "^(PASS|FAIL|SKIP|RESULT|secondary monitor|warning):?" "$LOG" || true

if [ "$status" -eq 124 ]; then
    echo "FAIL: test timed out after ${TIMEOUT}s" >&2
    exit 1
fi
if grep -q '^FAIL:' "$LOG"; then
    exit 1
fi
if grep -q '^SKIP:' "$LOG"; then
    echo "note: windowed protocol test skipped (no secondary monitor)"
    echo "RESULT: SKIP (windowed protocol test requires a secondary monitor)"
    exit 0
fi
if ! grep -q '^RESULT: PASS' "$LOG"; then
    echo "FAIL: test did not report a passing result (see $LOG)" >&2
    exit 1
fi
exit 0
