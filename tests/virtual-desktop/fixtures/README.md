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
