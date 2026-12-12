# third_party

Dependency references for the portable Wine build.

Each dependency directory contains:

- `ref.sh` — source location, pinned commit or tarball checksum,
  recursive-submodule flag and artifact mappings.
- `build.sh` — dependency-specific build commands. It receives:
  - `DEP_NAME`
  - `DEP_SRC` (checked-out or extracted source directory)
  - `DEP_INSTALL`
  - `DEP_DEST` (shared artifact installation root)
  - `TOOLCHAIN_DIR`
  - `LLVM_DIR`
  - `DXMT_WINE_DIR`
  - `JOBS`

`scripts/build-deps.sh` clones the repository (or downloads and verifies a
release tarball), runs `build.sh`, then copies artifacts according to
`DEP_ARTIFACTS`. Tarball dependencies set `DEP_TARBALL_URL` and
`DEP_TARBALL_SHA256` instead of `DEP_REPO`/`DEP_COMMIT`.

Artifact mapping format:

```sh
DEP_ARTIFACTS=(
    "path/inside/source|path/inside/wine/install"
    "path/inside/source/*.dll|lib/wine/x86_64-windows/"
)
```

- The left side is relative to `DEP_SRC`.
- The right side is relative to the `--dest` installation root (the Wine
  tree for runtime overlays, or the toolchain for build-time dependencies).
- A trailing `/` means the destination is a directory.
- A missing artifact aborts the build.

## Updating a dependency

1. Change `DEP_COMMIT` (or `DEP_TARBALL_URL`/`DEP_TARBALL_SHA256`) in
   `ref.sh` to the desired version.
2. Update `build.sh` if the upstream build system changed.
3. Update `DEP_ARTIFACTS` if output paths changed.
4. Run `scripts/build-deps.sh --ref third_party/<name>` to verify.

## Current dependencies

| Directory | Upstream | Purpose |
|---|---|---|
| `moltenvk/` | KhronosGroup/MoltenVK | Vulkan backend (Metal) |
| `dxmt/` | 3Shain/dxmt | Full D3D10/D3D11 backend (Metal, `lib/backends/dxmt` overlay) |
| `gptk/` | Apple Game Porting Toolkit | D3DMetal evaluation runtime (user-supplied DMG) |
| `nettle/` | Nettle 3.10.2 | GnuTLS crypto dependency, built with mini-gmp |
| `gnutls/` | GnuTLS 3.8.13 | schannel/TLS and bcrypt crypto backend, built for x86_64 |
| `sdl2/` | SDL 2.32.10 | Game controller mappings, loaded with dlopen() by winebus |

Nettle and GnuTLS are built into `<toolchain>/gnutls-x64` before Wine is
configured.  GnuTLS uses its bundled libtasn1 and unistring, so the runtime
dylibs are limited to `libgnutls`, `libnettle` and `libhogweed`.  Their
install names are rewritten to `@loader_path` so they can be copied into
`<wine>/lib/wine/x86_64-unix` as a portable bundle.

SDL2 is built from the release tarball for x86_64 and installed into
`<toolchain>/sdl2-x64`; `winebus` dlopen()s `libSDL2-2.0.0.dylib` at runtime,
so the dylib is copied into `<wine>/lib/wine/x86_64-unix` with the rest of the
portable bundle.  This is what supplies controller mappings for non-Xbox
gamepads (PS4/PS5/Switch); the native IOHID backend remains the fallback.

MoltenVK is built from source at the pinned commit; its external dependency
revisions are controlled by MoltenVK's `fetchDependencies`/`ExternalRevisions`.
DXMT is built with LLVM 15 and Wine 8.16 tools prepared by
`scripts/prepare-tools.sh`.  Its complete 32/64-bit output is installed into
`<wine>/lib/backends/dxmt` rather than overwriting Wine's default DLLs.
GPTK is installed into `<wine>/lib/backends/d3dmetal`.  Wine's default
`<wine>/lib/wine` remains untouched, so wined3d is the default; the installed
launcher selects GPTK with `WINE_GFX_BACKEND=d3dmetal` and DXMT with
`WINE_GFX_BACKEND=dxmt`.  The Wine loader honors `WINE_GFX_DLLPATH` as a search
path ahead of its default DLL directory, which is how the overlays take
precedence per process.

DXMT's `winemetal.dll` is a shared dependency imported by its `d3d11.dll` and
`dxgi.dll`.  Because Wine resolves that imported dependency from the prefix's
`system32`/`syswow64` rather than from the builtin overlay, the launcher
installs the matching `winemetal.dll` into the prefix when DXMT is selected.

A prefix-level `<WINEPREFIX>/WINE_GFX_BACKEND` file is used only when the
`WINE_GFX_BACKEND` environment variable is not set.  The environment takes
precedence for both the launcher and direct `bin/wine` launches.  File values
are one of `wined3d`, `d3dmetal`/`gptk`, or `dxmt`.

`gptk/` is not built from source.  It provides an installer that finds a
user-supplied Apple GPTK DMG and copies its D3DMetal/Wine redistributables
into a portable Wine tree.  See `gptk/README.md`.

## Application support shims

`app-support/` contains small adapters written for this tree that work around
Wine limitations for a specific application (for example a stub kernel driver
for CPU-Z).  They are installed into a Wine prefix and are not part of the
dependency build above; see `app-support/README.md`.
