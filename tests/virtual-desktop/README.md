# Virtual desktop acceptance tests

`run.sh` exercises the macOS virtual desktop implementation:

| case | checks |
| --- | --- |
| `I1_desktop_window` | `explorer /desktop=Name,WxH` creates exactly one Cocoa desktop window and it can be captured. |
| `I2_notepad_inside` | Notepad is hosted as a `CALayerHost` layer inside the desktop window (host trace + no standalone Notepad `NSWindow` + screenshot). |
| `I8_normal_mode` | With the `Desktop` registry value deleted *before* Notepad starts, Notepad gets a normal, visible Cocoa window. Hidden 500x500 helper windows are not accepted as the Notepad window. |
| `regress_cube32` | The checked-in 32-bit **D3D9 smoke** fixture creates a D3D9 device, clears/presents 120 frames and tears the device down. It draws no geometry (there is no rotating cube); only device creation, present and teardown safety are exercised. |

## Registry prerequisites

Wine picks the desktop for a new process from
`HKCU\Software\Wine\Explorer\Desktop` and the size for that desktop from
`HKCU\Software\Wine\Explorer\Desktops\<name>`.  (An
`HKCU\Software\Wine\AppDefaults\<exe>\Explorer\Desktop` value overrides the
name for that executable; don't leave such an override in the test prefix.)

For the desktop used by the tests (`DESKTOP_NAME`, default `Default`) the
prefix must effectively contain:

```
HKCU\Software\Wine\Explorer\Desktop                 = <DESKTOP_NAME>
HKCU\Software\Wine\Explorer\Desktops\<DESKTOP_NAME> = <DESKTOP_SIZE>
```

`run.sh` writes both values with `wine reg add` before it starts a desktop,
prints what it ensures, and stops the processes Wine may have auto-started for
the old key before launching the real desktop.  Set `SKIP_REG_SETUP=1` to
skip this and manage the keys yourself.  The size is written before the name,
so the auto-started explorer already sees the final size.

Per desktop name:

* **`Default`** – an unset `Desktop` value is equivalent to `Default`, so the
  desktop window is created either way; `Desktops\Default` controls the size
  when Wine starts the desktop implicitly (the stock `1024x768` virtual
  desktop configuration is exactly this).  This is the default run.
* **`vd` (and any other non-`Default` name)** – `Desktop=vd` is mandatory:
  without it new processes stay on the Default desktop, so `notepad` is not
  routed into the `vd` desktop and I2 fails.  `Desktops\vd=1024x768` is also
  required, otherwise an implicitly started `vd` desktop falls back to
  800x600 and the explicit `explorer /desktop=vd,1024x768` can collide with
  it.

Expected results when the keys are missing:

* **No keys at all** – `explorer /desktop=Name,WxH` still creates the virtual
  desktop from the explicit size (I1 can pass).  A program started afterwards
  is not routed to a non-`Default` name, so I2 fails and Notepad appears in a
  normal Cocoa window.  Without a desktop window, new programs simply use the
  normal Default desktop; that is the state I8 verifies.
* **`Desktop=<name>` but no `Desktops\<name>`** – the next Wine process
  auto-starts explorer for the named desktop with the 800x600 fallback before
  the test launches its own explicit desktop.  `run.sh` avoids this by always
  creating the size value first.
* **`I8_normal_mode`** deletes only the `Desktop` value, never the `Desktops`
  key; the next `run.sh` invocation re-adds it.

## Requirements

* A Wine build from this tree (`WINE=/path/to/build/bin/wine`).
* An existing, disposable prefix copy.  The tests intentionally require
  `WINEPREFIX` to be set and never create or modify `~/.wine`:

  ```sh
  cp -a /path/to/existing-prefix /tmp/vd-test-prefix
  printf disable > /tmp/vd-test-prefix/.update-timestamp
  ```

  The registry values above are written into this copy only.

## Run

```sh
WINEPREFIX=/tmp/vd-test-prefix \
WINE=/tmp/vd-install/bin/wine \
./run.sh
```

A second desktop name:

```sh
DESKTOP_NAME=vd DESKTOP_SIZE=1024x768 \
WINEPREFIX=/tmp/vd-test-prefix \
WINE=/tmp/vd-install/bin/wine \
./run.sh
```

`ARTIFACTS` defaults to `/tmp/vd-final-artifacts`; desktop/notepad traces,
screenshots and the D3D9 smoke logs are written there.  The script cleans up
only its own prefix with `wineserver -k`; it never runs a global `pkill`.

The layer check uses the `+macdrv` traces.  The notepad process reports
`hosted as layer context <id>`, and the desktop process must then report that
same context with `visible 1` and a rectangle larger than 1x1.

## Rendering benchmark

`bench.sh` measures the virtual desktop compositor overhead.  It builds
`tools/vdbench.exe` (a fixed-rate GDI repaint loop), starts a desktop, runs the
benchmark inside it and prints a `RESULT` line with the achieved frame rate and
the CPU time consumed by the application (producer), the desktop process (host)
and WindowServer:

```sh
cp -c ~/.wine /tmp/vd-bench-prefix
WINEPREFIX=/tmp/vd-bench-prefix \
WINE=/tmp/vd-install/bin/wine \
BENCH_SECONDS=10 BENCH_FPS=60 ./bench.sh
```

`BENCH_FPS=0` runs the repaint loop unthrottled; this is the most useful
comparison because it shows how much CPU is spent presenting frames that the
display never samples.  `RETINA=1` enables Wine's Retina mode.  The benchmark
uses its own desktop name (`vdbench`), writes its logs and screenshots to
`ARTIFACTS` and cleans up only its own prefix.

The layer producer prefers a `CAMetalLayer` root in the CAContext and uploads
each window surface straight into the IOSurface backing the current drawable;
`VD_LAYER_CPU=1` forces the old CGImage path (useful to compare both paths).
`VD_LAYER_DEBUG=1` logs the chosen path and the geometry of each layer.
