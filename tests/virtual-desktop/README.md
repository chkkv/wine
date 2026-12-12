# Virtual desktop acceptance tests

`run.sh` exercises the macOS virtual desktop implementation:

| case | checks |
| --- | --- |
| `I1_desktop_window` | `explorer /desktop=Name,WxH` creates exactly one Cocoa desktop window and it can be captured. |
| `I2_notepad_inside` | Notepad is hosted as a `CALayerHost` layer inside the desktop window (host trace + no standalone Notepad `NSWindow` + screenshot), and the producer reports the Metal shared-surface path (`gpu=1`). |
| `I8_normal_mode` | With the `Desktop` registry value deleted *before* Notepad starts, Notepad gets a normal, visible Cocoa window. Hidden 500x500 helper windows are not accepted as the Notepad window. |
| `regress_cube32` | The checked-in 32-bit **D3D9 smoke** fixture creates a D3D9 device, clears/presents 120 frames and tears the device down. It draws no geometry (there is no rotating cube); only device creation, present and teardown safety are exercised. |
| `d3d11_clear` | A 64-bit D3D11 clear/present fixture (`fixtures/d3d11clear.exe`, source `tools/d3d11clear.c`) creates a device and swap chain on a virtual desktop child, presents magenta frames, resizes the client area and swap chain, and keeps presenting. It asserts `feature_level=0xb100`, the `attach client layer` producer trace, the tree-changed re-attach that exposes the lazily created `CAMetalLayer` to the `CAContext`, the host's `re-mounting layer context <cid>` for the **same** context id the producer created, magenta screenshots of the presenting and resized/moved/restored window with the expected aspect ratios, and that no standalone `NSWindow` was created. `D3D11_BACKEND` selects the backend (default `d3dmetal`). |
| `d3d11_clear_dxmt` | Runs the full `d3d11_clear` case with `WINE_GFX_BACKEND=dxmt` (the DXMT overlay creates its swap chain through `macdrv_functions.get_win_data`, so the same client-surface/`CAContext` path must be exercised). The case is real, not a placeholder: when the shared-event pool is healthy it must produce the same magenta assertions as `d3d11_clear`. If `build/metal_event` reports `newSharedEvent=0x0` the pool is exhausted before the run and the case records **SKIP** with that reason. The full case runs in an isolated result set so an exhaustion *during* the run (DXMT aborts in `encodeSignalEvent:`) is also reported as **SKIP** with the log path instead of failing the suite. |
| `L1_sc_close` | Closing the desktop window through `SC_CLOSE` destroys its window, releases the desktop object and leaves the desktop name unlinked in the same wineserver. |
| `L2_kill_recreate` | Killing the explorer process (abnormal termination) releases the desktop name even while another process holds an open desktop handle; the wineserver survives, and a fresh desktop with another size can be created. |
| `L3_reuse_resize` | `CreateDesktopW()` on a running desktop name reuses the same object, keeps the virtual flag and resizes the existing window to the new size without creating a second desktop window; reusing a root desktop as virtual replaces the flags. |
| `L4_cycles` | 50 create/destroy cycles at two different sizes leave no desktop object or window behind. |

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

## Lifecycle tests (`L1`–`L4`)

The lifecycle cases use `fixtures/deskprobe.exe` (source:
`tools/deskprobe.c`) to create, enumerate, inspect, resize and close named
virtual desktops from a console program.  They deliberately **delete**
`HKCU\Software\Wine\Explorer\Desktop` before each case so that a probe
process starts on the normal `Default` desktop and cannot recreate the
lifecycle desktop behind the test's back.  The desktop under test is then
started explicitly with `explorer.exe /desktop=$LIFECYCLE_NAME,$size`.

`LIFECYCLE_NAME` (default `vdl`), `LIFECYCLE_SIZE` (default `900x600`),
`LIFECYCLE_SIZE2` (default `913x587`) and `LIFECYCLE_CYCLES` (default `50`)
select the desktop and sizes.  The probe prints line-oriented `PROBE ...`
output that the script parses; `ARTIFACTS` contains the probe output, the
explorer `+explorer` trace and the `+macdrv` desktop trace.

`check_window_size` polls the macOS window bounds instead of sampling once,
because the window can go through an intermediate geometry while the new
display mode is applied.

Rebuild the probe after changing `tools/deskprobe.c` (64-bit Windows console
program, links `user32` and the CRT):

```sh
winegcc -o tests/virtual-desktop/fixtures/deskprobe.exe \
    --wine-objdir . --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 \
    -mconsole -municode -Iinclude tests/virtual-desktop/tools/deskprobe.c \
    -luser32 -lmsvcrt -lkernel32
```

Run the lifecycle cases alone:

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
  ./run.sh L1_sc_close L2_kill_recreate L3_reuse_resize L4_cycles
```

## Mouse input (`mouse.sh`)

`mouse.sh` exercises the Phase 3 mouse routing of a virtual desktop.  It
starts a virtual desktop and the `fixtures/vdinput.exe` test window (an edit
control with a context menu and a status line) and drives real macOS mouse
events with `build/input` (built from `tools/input.c`):

| check | expectation |
| --- | --- |
| focus | clicking the empty desktop defocuses the child; clicking the edit makes its process the foreground window |
| click | the caret moves to the clicked character offset |
| double click | a word is selected (`EM_GETSEL` start < end) |
| drag | a press-drag selects a text range |
| wheel | `EM_GETFIRSTVISIBLELINE` advances |
| right click | the edit context menu is hosted inside the desktop and its "Select All" item can be clicked |
| window move | Alt(Option)+drag moves the child window; the layer follows |
| cursor | the desktop process applies the child's I-beam cursor and restores the arrow over the desktop |

The desktop window is located with `build/winlist`; desktop coordinates are
converted to global macOS points by adding its origin.  Screenshots of the
selection, context menu and moved window are written to `$ARTIFACTS`.
`fixtures/winctl.exe` (source `tools/winctl.c`) inspects the fixture from a
separate Wine process: it reports window rectangles, `EM_GETSEL`,
`EM_GETFIRSTVISIBLELINE`, the text length, the foreground window and sends
`WM_NULL` with a timeout to detect a busy UI thread.

Rebuild the fixtures after changing their sources (64-bit Windows console
programs):

```sh
WINEBUILD=/path/to/wine/build/toolchain/wine-tools/tools/winebuild/winebuild
WINEGCC=/path/to/wine/build/toolchain/wine-tools/tools/winegcc/winegcc
$WINEGCC -o tests/virtual-desktop/fixtures/winctl.exe --wine-objdir /path/to/wine-build \
    --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
    tests/virtual-desktop/tools/winctl.c -luser32 -lmsvcrt -lkernel32
$WINEGCC -o tests/virtual-desktop/fixtures/vdinput.exe --wine-objdir /path/to/wine-build \
    --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
    tests/virtual-desktop/tools/vdinput.c -luser32 -lmsvcrt -lkernel32
```

Run it like the other cases:

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine ./mouse.sh
```

Note that synthetic mouse events require the process running the test (the
terminal) to have macOS Accessibility permission.

## Keyboard and focus input (`focus.sh`)

`focus.sh` exercises the Phase 3 keyboard routing of a virtual desktop with
`fixtures/vdfocus.exe` (source `tools/vdfocus.c`), a deterministic Win32
fixture that starts two target processes, injects input with `SendInput` and
inspects the server state with `GetGUIThreadInfo`.  It verifies cross-process
foreground/focus/capture, ordinary keys, modifiers, combinations, hotkeys and
the Cocoa Edit menu path through `macdrv_send_keyboard_input()`.  The fixture
does not cache the focus, so a vanished or unrelated focus falls back to the
desktop window instead of being misrouted.

A final check sends one real macOS key event with `build/keyinput` (built from
`tools/keyinput.c`) to the desktop process.  The event's original target is
the desktop window; the test asserts both the fixture counter and the winemac
`+key` trace line `get_virtual_desktop_key_target ...` /
`macdrv_send_keyboard_input hwnd ...` for the focused child.

The script uses its own desktop name (`DESKTOP_NAME`, default `vdf`) and size
(`DESKTOP_SIZE`, default `900x700`), starts and stops its prefix itself, and
prints `RESULT: PASS (<n> checks)` on success.  It needs no Accessibility
permission and no real keyboard layout beyond the US mapping used by
`keyinput`:

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine ./focus.sh
```

Rebuild `fixtures/vdfocus.exe` after changing `tools/vdfocus.c`:

```sh
$WINEGCC -o tests/virtual-desktop/fixtures/vdfocus.exe --wine-objdir /path/to/wine-build \
    --winebuild "$WINEBUILD" -b x86_64-w64-mingw32 -mconsole -Iinclude \
    tests/virtual-desktop/tools/vdfocus.c -luser32 -lmsvcrt -lkernel32
```

## D3D11 client surface (`d3d11_clear`)

The case exercises the client-surface (DXMT/D3DMetal) path of the virtual
desktop compositor.  The fixture source is `tools/d3d11clear.c`; the checked-in
`fixtures/d3d11clear.exe` is built with `./build-d3d11clear.sh` (mingw-w64,
64-bit; set `CC`/`OUT` to override).  It supports `--frames`, `--width`,
`--height`, `--resize WxH`, `--resize-at N` and the constant color switches
`--red`, `--green`, `--blue`, `--magenta`.

`run.sh` starts the usual virtual desktop, runs the fixture with
`WINE_GFX_BACKEND=d3dmetal`, and captures the desktop window while the fixture
is presenting.  `build/pngstats` counts the clear-color pixels and their
bounding box; the check fails if the magenta area is missing or has the wrong
aspect ratio (which catches a wrong layer frame or a Retina contents-scale
mistake).  The producer log must contain `attach client layer frame ...` and
the desktop log the host's `re-mounting context <id>` line, proving that the
host re-mounted its `CALayerHost` when the producer's layer tree changed.

The case also moves the window and minimizes/restores it: the screenshot
must follow the move and the desktop log must show the layer being removed on
minimize and re-added on restore.  The fixture additionally supports
`--child` (a swap chain on a child HWND, mapped into its position inside the
toplevel context) and the `--minimize-at`/`--restore-at` options; see
`fixtures/README.md`.

Set `D3D11_RETINA=1` to run the case with
`HKCU\Software\Wine\Mac Driver\RetinaMode=Y` (the previous value is
restored afterwards).  The desktop is then started at 1600x1200 so it stays
above `large_windows()`'s 500x500 threshold (AppKit bounds are in points).  The
`--resize` step also verifies that the layer frame is expressed in points
(`device pixels / 2`) while the screenshot bounding box stays in device
pixels.

The DXMT case first probes the host with `build/metal_event`.  When
`newSharedEvent` returns `NULL` the IOSurface shared-event pool is exhausted
system-wide; this is an environment limitation (DXMT aborts in
`encodeSignalEvent:`), so the case prints `SKIP` and does not fail the suite.
The probe is not trusted exclusively: the real case runs in a subshell and its
`PASS`/`FAIL` lines are only committed after `d3d11clear.log` has been checked
for the `encodeSignalEvent`/`NSInvalidArgumentException` abort signature, so a
pool that fills up while DXMT is running is still a `SKIP` with the reason,
whereas a missing magenta layer remains a `FAIL`.
Set `D3D11_DXMT=0` to skip it unconditionally.

## Stale-content regression (`stale.sh`)

The Metal host caches an alias (an `MTLTexture`) of every published IOSurface.
That cache must never hand a texture of one window to another window: a cache
miss with a full cache must evict the least recently used alias and rebuild it,
not return it as-is.  `stale.sh` is the regression test for that rule:

* it runs short-lived solid-colour repainting windows to fill the host cache
  (`STALE_FILL`, default 45; one second each, so all three ring slots are published),
* then opens notepad and winecfg and moves them,
* captures the desktop window and fails when pixels of the filler colour
  (saturated red or green) are visible where the applications should be.

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
    ./stale.sh
```

The `vdsolid.exe` fixture source is `tools/vdsolid.c`; `stale.sh` builds it into
`build/` when it is missing:

```sh
x86_64-w64-mingw32-gcc -O2 -o build/vdsolid.exe tools/vdsolid.c -lgdi32 -luser32
```

It can also be used manually to reproduce the cross-window residual: start a
virtual desktop, run a few `vdsolid.exe <seconds> 60 400 300 R G B 8` windows
and then open an application.  Before the fix, after enough windows the new
application showed one of the closed windows instead.  See section 3.6 of
`docs/virtual-desktop-compositor.md` for the measured before/after.

## Continuous resize (`resize.sh`)

The Metal host keeps a retained front texture per layer so that a resize can
never drop the layer to black while the producer rebuilds its IOSurface ring.
`resize.sh` verifies that:

* `vdsolid.exe` resizes itself by +-`RESIZE_PIXELS` (default 120) in both
  dimensions every 60 ms while repainting at 60 fps (continuous corner-style
  resizes),
* the desktop window is captured `RESIZE_SHOTS` times; every capture must show
  the window colour (a black frame has no red pixels),
* the captured bounding boxes must vary (the window really resized), the host
  log must not report a visible layer without a front texture
  (`empty layer(s)/s` after the two startup samples must be zero), and at
  least one sample must report `front kept/s > 0`, proving the atomic
  displayed/pending commit held the old-sized frame while a new size was
  pending (the `displayed-pending.txt` artifact records an example);
* every sampled layer line must show `displayed_rect` following the pending
  layer rect immediately, and the `resize-latency-summary.txt` artifact
  records the size-change-to-commit frame latency distribution produced by
  the resize fast path (back-pressure bypass + grow-only ring).

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
    ./resize.sh
```

`RESIZE_SECONDS` (fixture run time, default 30), `RESIZE_SHOTS` (default 18)
and `RESIZE_PIXELS` tune the test.  The legacy composer (`VD_COMPOSITOR=legacy`
exported to both processes) must also pass; it does not use the Metal host.

The Cocoa **desktop** window's own resize/zoom is a separate path: the content
scale is now derived synchronously from the new content size in
`WineWindow -setFrame:` / `windowDidResize:` (see
`docs/virtual-desktop-compositor.md` 3.10), so the guest content fills the
window in the same frame instead of waiting for `WINDOW_FRAME_CHANGED`.  A
manual check is: start a desktop, zoom with the green button or a title-bar
double-click, drag a corner continuously, and compare the content bounding box
with the window size; `VD_COMPOSITOR=legacy` must behave the same.

## Display menu: MetalFX and HUD

The desktop process's menu bar has a **显示** menu with two checkable items:

* **MetalFX 空间超分** — render the desktop scene into a half-resolution
  (configurable with `VD_UPSCALE_SCALE`) private texture and upscale it with
  `MTLFXSpatialScaler`; the result is blitted into the drawable (the drawable
  texture itself cannot be the scaler output).
* **Metal HUD（仅桌面窗口）** — a small CoreText overlay drawn by the
  compositor only inside the virtual desktop window.  It does not use
  `MTL_HUD_ENABLED` and never appears in child processes.

Selections persist in the `org.winehq.wine.virtualdesktop` NSUserDefaults
suite.  When no choice was saved, `VD_UPSCALE=metalfx|off` and `VD_HUD=1|0`
provide the defaults.  In `VD_COMPOSITOR=legacy` the menu is present but both
items are disabled.

Manual check: start a desktop, toggle both items, verify the HUD is confined to
the desktop window, resize/zoom with MetalFX on, quit and restart to confirm
the checkmarks persist.  `defaults delete org.winehq.wine.virtualdesktop`
clears the saved choice for a fresh environment-variable test.

## Requirements

* A Wine build from this tree (`WINE=/path/to/build/bin/wine`).
* An awake, unlocked macOS session for the screenshot assertions.
  `screencapture -l` cannot capture a window while the session is locked, so
  the D3D11 and screenshot checks must run with the display awake (for
  example, run `caffeinate -d -i -u` alongside the suite).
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

The Phase 3 input suites are reachable through the same entry point; they are
not part of the default case list because `mouse.sh` needs Accessibility
permission and real CGEvent timing:

```sh
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine ./run.sh mouse
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine ./run.sh focus
```

`run.sh mouse` / `run.sh focus` run `mouse.sh` / `focus.sh` with the same
prefix and Wine binary, write the suite output under `$ARTIFACTS/<case>/`
(with the suite log at `$ARTIFACTS/<case>.log`) and count the suite as one
check in `run.sh`'s summary.  Each suite keeps its own PASS/FAIL list and
`RESULT` line, and can still be run directly as shown below.

`ARTIFACTS` defaults to `/tmp/vd-final-artifacts`; desktop/notepad/probe traces,
screenshots and the D3D9 smoke logs are written there.  The script cleans up
only its own prefix with `wineserver -k`; it never runs a global `pkill`.

The layer check uses the `+macdrv` traces.  The notepad process reports
`hosted as layer context <id>`, and the desktop process must then report that
same context with `visible 1` and a rectangle larger than 1x1.  `run.sh` also
sets `VD_LAYER_DEBUG=1`, so the producer prints
`created context <id> (gpu=1 ...)`; I2 asserts that line, which makes a silent
fallback to the CGImage path visible instead of passing anyway.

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

## Dirty-upload benchmark

`tools/vdtext.c` paints a static 400x300 window once and then only repaints a
152xN text strip, so the window surface damage is small while the surface
itself is not.  `tools/vdclear9.c` is a small D3D9 clear/present fixture used
for the 32-bit and 64-bit client-surface screenshots.

```sh
i686-w64-mingw32-gcc -O2 -o build/vdtext.exe tools/vdtext.c -lgdi32 -luser32
i686-w64-mingw32-gcc   -O2 -o build/vdclear9-32.exe tools/vdclear9.c -ld3d9 -lgdi32 -luser32
x86_64-w64-mingw32-gcc -O2 -o build/vdclear9-64.exe tools/vdclear9.c -ld3d9 -lgdi32 -luser32

# inside a virtual desktop, with VD_LAYER_DEBUG=1:
WINEPREFIX=/tmp/vd-test-prefix WINE=/tmp/vd-install/bin/wine \
VD_LAYER_DEBUG=1 /tmp/vd-install/bin/wine build/vdtext.exe 20 120 400 300 8
```

The producer prints the per-second upload rate and the partial/full split
(`pace: ... uploads/s (N partial, M full), ... MB/s, dirty P%`).
`VD_DIRTY_UPLOAD=0` restores the full-frame upload (the stage 1 behaviour) and
`VD_DIRTY_FULL_INTERVAL=N` forces a full frame every N published frames
(default 120, `0` disables it).  Both variables only affect the shared-surface
Metal path.  The numbers and the correctness checks are recorded in
`docs/virtual-desktop-compositor.md`, sections 3 and 4.
