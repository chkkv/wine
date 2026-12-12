# gptk

Apple Game Porting Toolkit (GPTK) evaluation runtime for the portable Wine
tree.

GPTK is **not downloaded or built by this repository**.  Apple distributes it
as a DMG.  For the development tree, a user-supplied image is kept in this
directory:

```text
Evaluation_environment_for_Windows_games_4.0_beta_3.dmg
```

The installer can use this bundled image, or any image passed explicitly.  It
copies the image's redistributable Wine/D3DMetal files into a Wine
installation.

## What gets installed

The GPTK image contains:

```text
redist/lib/external/D3DMetal.framework
redist/lib/external/libd3dshared.dylib
redist/lib/wine/x86_64-unix/*.so
redist/lib/wine/x86_64-windows/*.dll
```

By default the installer creates an isolated overlay:

```text
<wine>/lib/backends/d3dmetal/
  x86_64-unix/
  x86_64-windows/
  external/
```

Wine's default DLLs stay untouched, so the default backend remains wined3d
(OpenGL).  GPTK is selected explicitly with `WINE_GFX_BACKEND=d3dmetal`.

GPTK only provides 64-bit Windows DLLs, so 32-bit D3D continues to use Wine's
builtin libraries.  The DXMT overlay also carries 32-bit DXMT DLLs for
explicit `WINE_GFX_BACKEND=dxmt` launches.

## Usage

```sh
# Auto-find the newest matching DMG and install the overlay.
third_party/gptk/install.sh --wine "$HOME/.local/opt/wine"

# Or specify the image explicitly.
third_party/gptk/install.sh \
    --wine "$HOME/.local/opt/wine" \
    --image "$HOME/Downloads/Evaluation_environment_for_Windows_games_4.0_beta_3.dmg"
```

Use `--system` only for the legacy behavior of replacing Wine's default
64-bit D3D DLLs.

## Per-prefix backend file

A prefix can choose its backend without changing the environment:

```sh
printf '%s\n' dxmt > "$WINEPREFIX/WINE_GFX_BACKEND"
```

Accepted values are `wined3d`, `d3dmetal` (or `gptk`), and `dxmt`.  The file is
read by both the installed launcher and `ntdll` itself, so it also works when
starting `bin/wine` directly.  The `WINE_GFX_BACKEND` environment variable takes
precedence when it is set; the prefix file is the fallback.

Default image search paths:

```text
third_party/gptk/*.dmg
$HOME/Downloads/Evaluation_environment_for_Windows_games_*.dmg
/Volumes/Game Porting Toolkit/Evaluation_environment_for_Windows_games_*.dmg
/Volumes/Evaluation environment for Windows games*/redist/lib
```

The installer makes a backup of existing files under:

```text
<wine>/lib/gptk-backup-YYYYMMDD-HHMMSS/
```

Use `--no-backup` to skip it.

## Runtime environment

The installer writes:

```text
<wine>/gptk-env.sh
```

For direct `bin/wine` launches, source it (or set the same variables):

```sh
. "$HOME/.local/opt/wine/gptk-env.sh"
"$HOME/.local/opt/wine/bin/wine" game.exe
```

It sets `DYLD_FALLBACK_LIBRARY_PATH` to the overlay's `external` directory and
sets `D3DMETAL_FRAMEWORK_PATH` plus `CX_APPLEGPTK_LIBD3DSHARED_PATH` for the
copied GPTK runtime.

## Integration with scripts/install.sh

`scripts/install.sh` accepts an optional `--gptk` flag.  It installs the Wine
tree first, then calls this installer.  With no explicit image, the GPTK
installer searches the default locations:

```sh
scripts/install.sh --source build/wine --force --gptk ~/.local/opt/wine
```

Use `--gptk-image FILE` to pass a specific DMG.

## Notes

- WineD3D is the **default** graphics backend.  GPTK is installed only into
  `<wine>/lib/backends/d3dmetal`; a normal `wine program.exe` does not load
  D3DMetal.  WineD3D defaults to its OpenGL renderer; on macOS the legacy GL
  feature level may be insufficient for D3D11, in which case use GPTK, DXMT,
  or configure wined3d's Vulkan renderer.
- Select GPTK explicitly:

  ```sh
  WINE_GFX_BACKEND=d3dmetal "$HOME/.local/opt/wine/wine" game.exe
  ```

  The installed launcher sets `WINE_GFX_DLLPATH` to the GPTK overlay and
  applies the matching builtin overrides.  `WINE_GFX_DLLPATH` is searched
  before Wine's default DLL directory, so the overlay wins without changing
  the prefix.
- DXMT is built separately into `<wine>/lib/backends/dxmt`.  Select it with
  `WINE_GFX_BACKEND=dxmt`.
- GPTK only provides 64-bit DLLs.  The 32-bit default set remains Wine's
  builtin D3D implementation; the DXMT overlay contains 32-bit DXMT DLLs for
  `WINE_GFX_BACKEND=dxmt`.
- The bundled GPTK DMG is subject to Apple's Game Porting Toolkit license; it
  is included here only as a local development dependency.
