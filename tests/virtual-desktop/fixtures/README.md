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
