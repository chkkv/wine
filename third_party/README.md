# third_party

Dependency references for the portable Wine build.

Each dependency directory contains:

- `ref.sh` — source repository, pinned commit, recursive-submodule flag and
  artifact mappings.
- `build.sh` — dependency-specific build commands. It receives:
  - `DEP_NAME`
  - `DEP_SRC` (checked-out source directory)
  - `DEP_INSTALL`
  - `TOOLCHAIN_DIR`
  - `LLVM_DIR`
  - `DXMT_WINE_DIR`
  - `JOBS`

`scripts/build-deps.sh` clones the repository, checks out the pinned commit,
runs `build.sh`, then copies artifacts according to `DEP_ARTIFACTS`.

Artifact mapping format:

```sh
DEP_ARTIFACTS=(
    "path/inside/source|path/inside/wine/install"
    "path/inside/source/*.dll|lib/wine/x86_64-windows/"
)
```

- The left side is relative to `DEP_SRC`.
- The right side is relative to the Wine installation root.
- A trailing `/` means the destination is a directory.
- A missing artifact aborts the build.

## Updating a dependency

1. Change `DEP_COMMIT` in `ref.sh` to the desired commit.
2. Update `build.sh` if the upstream build system changed.
3. Update `DEP_ARTIFACTS` if output paths changed.
4. Run `scripts/build-deps.sh --ref third_party/<name>` to verify.

## Current dependencies

| Directory | Upstream | Purpose |
|---|---|---|
| `moltenvk/` | KhronosGroup/MoltenVK | Vulkan backend (Metal) |
| `dxmt/` | 3Shain/dxmt | Full D3D10/D3D11 backend (Metal, `lib/backends/dxmt` overlay) |
| `gptk/` | Apple Game Porting Toolkit | D3DMetal evaluation runtime (user-supplied DMG) |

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
