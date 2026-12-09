# Virtual desktop acceptance tests

`run.sh` exercises the macOS virtual desktop implementation:

| case | checks |
| --- | --- |
| `I1_desktop_window` | `explorer /desktop=Name,WxH` creates exactly one Cocoa desktop window and it can be captured. |
| `I2_notepad_inside` | Notepad is hosted as a `CALayerHost` layer inside the desktop window (host trace + no standalone Notepad `NSWindow` + screenshot). |
| `I8_normal_mode` | With the `Desktop` registry value deleted *before* Notepad starts, Notepad gets a normal Cocoa window. |
| `regress_cube32` | The checked-in 32-bit D3D9 fixture creates a device and renders 120 frames three times. |

## Requirements

* A Wine build from this tree (`WINE=/path/to/build/bin/wine`).
* An existing, disposable prefix copy.  The tests intentionally require
  `WINEPREFIX` to be set and never create or modify `~/.wine`:

  ```sh
  cp -a /path/to/existing-prefix /tmp/vd-test-prefix
  printf disable > /tmp/vd-test-prefix/.update-timestamp
  ```

* The prefix must have `HKCU\Software\Wine\Explorer\Desktops\Default` set to
  `1024x768` for `I2`.

## Run

```sh
WINEPREFIX=/tmp/vd-test-prefix \
WINE=/tmp/vd-install/bin/wine \
./run.sh
```

`ARTIFACTS` defaults to `/tmp/vd-final-artifacts`; desktop/notepad traces,
screenshots and cube32 logs are written there.  The script cleans up only its
own prefix with `wineserver -k`; it never runs a global `pkill`.

The layer check uses the `+macdrv` traces.  The notepad process reports
`hosted as layer context <id>`, and the desktop process must then report that
same context with `visible 1` and a rectangle larger than 1x1.
