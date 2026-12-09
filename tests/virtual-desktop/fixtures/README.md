# Virtual desktop test fixtures

## cube32.exe

32-bit D3D9 regression fixture used by `case_regress_cube32` in `../run.sh`.
The binary was restored from the existing development fixture
(`/tmp/cubetest/cube32.exe`) and is checked in so the acceptance test is
reproducible.

* SHA-256: `aa3258fe8b7bf08b245cf7fd4611e6599450d54d3659c10ba1c2405943a0417f`
* It creates a D3D9 device, renders a spinning cube for 120 frames and prints
  `cube32: d3d9 device created, rendering 120 frames`.  A missing line, an
  `Unhandled` exception or `invalid frame` in the log makes the regression
  test fail.

Run it through a disposable prefix copy, for example:

```sh
WINEPREFIX=/tmp/vd-test-prefix \
  WINE=/tmp/vd-install/bin/wine \
  ./run.sh regress_cube32
```

The fixture is self-contained; no source or build step is required.  If the
binary needs to be regenerated later, build a 32-bit Windows D3D9 program that
prints the same completion line and update the checksum above.
