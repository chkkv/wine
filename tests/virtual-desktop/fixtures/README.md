# Virtual desktop test fixtures

## cube32.exe

32-bit D3D9 **smoke** fixture used by `case_regress_cube32` in `../run.sh`.
Despite the historical file name, it is not a spinning-cube demo: the program
creates a 320x240 window, creates a D3D9 device, clears/presents 120 frames
with no geometry at all, and then releases the device and the D3D9 object.
The regression covers device creation, present and teardown safety in the
virtual desktop / winemac changes; there is no vertex buffer or draw call.

* SHA-256: `aa3258fe8b7bf08b245cf7fd4611e6599450d54d3659c10ba1c2405943a0417f`
* Success marker in the log:
  `cube32: d3d9 device created, rendering 120 frames`.
  A missing marker, an `Unhandled` exception or `invalid frame` makes the
  regression fail.  If D3D9 cannot be initialised the binary logs
  `FALLBACK ...` and pumps GDI for ~2s instead, which also fails the test.

Run it through a disposable prefix copy, for example:

```sh
WINEPREFIX=/tmp/vd-test-prefix \
  WINE=/tmp/vd-install/bin/wine \
  ./run.sh regress_cube32
```

The fixture is self-contained; no source or build step is required.  If the
binary needs to be regenerated later, build a 32-bit Windows D3D9 program that
prints the same completion line and update the checksum above.

## deskprobe.exe

64-bit Windows console fixture used by the `L1`–`L4` lifecycle cases in
`../run.sh`.  It drives `CreateDesktopW()`/`OpenDesktopW()`/`EnumDesktopsW()`
directly so the tests do not need a second explorer process:

* `enum` – list every named desktop of the current window station.
* `present <name>` – open a desktop and print its flags.
* `create <name> <W>x<H>` – create or reuse a virtual desktop with that size.
* `root <name>` / `reuse <name> <W>x<H>` – flag replacement checks.
* `apply <name> <W>x<H>` – switch to the desktop and apply a display mode.
* `size <name>` – switch to the desktop and print its current size.
* `hold <name> <ms>` – keep an open desktop handle without attaching a thread
  (used to prove that the server unlinks the name even when a stale handle
  survives).
* `close <name>` / `wm_end <name>` – deliver `SC_CLOSE` / `WM_ENDSESSION` to
  the desktop window.
* `kill <name>` – terminate the process owning the desktop window.
* `cycle <name> <W>x<H> <count>` – repeated create/destroy pairs.

Output lines start with `PROBE ` and are parsed by `run.sh`.

* Source: `../tools/deskprobe.c`.
* SHA-256: `6ee61eccf3904f865068c5e2505464e1740d3bff8f5e543a50115a24b4710532`
* Build (from a configured Wine build tree, 64-bit prefix):

  ```sh
  winegcc -o tests/virtual-desktop/fixtures/deskprobe.exe \
      --wine-objdir . --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 \
      -mconsole -municode -Iinclude tests/virtual-desktop/tools/deskprobe.c \
      -luser32 -lmsvcrt -lkernel32
  ```

## winctl.exe

64-bit Windows console helper used by `../mouse.sh`.  It runs in a separate
Wine process from the fixture and inspects it: window rectangles, the
`EM_GETSEL` selection and caret, `EM_GETFIRSTVISIBLELINE`, the text length, the
foreground window, and a `WM_NULL` round trip with a timeout (to detect a busy
UI thread).  Output lines are key=value and are parsed by `mouse.sh`; a
non-zero exit or a missing line makes the corresponding mouse check fail.

* Source: `../tools/winctl.c`.
* SHA-256: `65bb057173dc92fbdf1373c0396a0d37f7decd9e82cf976b526eb1eccd16802d`
* Build (same `winegcc` invocation as the other console fixtures):

  ```sh
  $WINEGCC -o tests/virtual-desktop/fixtures/winctl.exe --wine-objdir /path/to/wine-build \
      --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
      tests/virtual-desktop/tools/winctl.c -luser32 -lmsvcrt -lkernel32
  ```

## vdinput.exe

64-bit Windows test window for `../mouse.sh`: an edit control (with a context
menu) and a status line in one top-level window.  The script drives real macOS
mouse events at it and uses `winctl.exe` to observe the caret, selection,
scroll position and context-menu command.  It is a passive fixture: it starts,
creates the window, pumps messages and exits when the prefix is killed.

* Source: `../tools/vdinput.c`.
* SHA-256: `5068736d1c3fa2da0b460433dd7e44004ce0fc9805069b7a7b7b3a82e839d8a1`
* Build:

  ```sh
  $WINEGCC -o tests/virtual-desktop/fixtures/vdinput.exe --wine-objdir /path/to/wine-build \
      --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
      tests/virtual-desktop/tools/vdinput.c -luser32 -lmsvcrt -lkernel32
  ```

## vdfocus.exe

64-bit Windows keyboard/focus fixture used by `../focus.sh`.  Modes:

* `host` – starts two target processes, injects mouse and keyboard input with
  `SendInput`, then checks foreground/focus/capture and the keyboard messages
  received by the child windows.  Prints `PASS:`/`FAIL:` lines and a final
  `RESULT: PASS` or `RESULT: FAIL`.
* `target <title> <x> <y> [fg]` – runs one target window used by the real
  CGEvent trace check; `fg` makes it the foreground window.
* `query <title>` – prints the target's `window=` handle and `keydown=` count
  for the script.

The fixture is deterministic: it does not depend on the user's keyboard layout
or on synthesised macOS events for the main checks, and it never caches the
focus, so a stale focus cannot silently pass.

* Source: `../tools/vdfocus.c`.
* SHA-256: `b4f272d446474b6e4182b1f05ac219cecbc28e9e7af3d7a6381a3f591ab7d58c`
* Build:

  ```sh
  $WINEGCC -o tests/virtual-desktop/fixtures/vdfocus.exe --wine-objdir /path/to/wine-build \
      --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
      tests/virtual-desktop/tools/vdfocus.c -luser32 -lmsvcrt -lkernel32
  ```

## d3d11clear.exe

64-bit Windows console fixture used by `case_d3d11_clear` in `../run.sh`.
It creates a Win32 window on the virtual desktop, a D3D11 device and a DXGI
swap chain, clears the back buffer to a constant color (magenta by default)
and presents.  `--resize WxH --resize-at N` resizes the client area and calls
`ResizeBuffers` in the middle of the run so the layer frame / drawable size
path is exercised.  `--move X Y --move-at N` moves the window, and
`--minimize-at N --restore-at N` minimize and restore it (the host must drop
and re-add the layer).  `--child` creates a child HWND inside the toplevel and
puts the swap chain on it, exercising the child-HWND layer mapping.  Output
markers are parsed by the script.

* Source: `../tools/d3d11clear.c`.
* Build (mingw-w64, no configured Wine tree needed):

  ```sh
  ./build-d3d11clear.sh
  ```

* Success marker: `D3D11CLEAR: DONE frames=... presented=... feature_level=0xb100`.
  The script additionally checks `D3D11CLEAR: presenting`,
  `D3D11CLEAR: resized WxH`, the layer traces and the screenshot pixels.
