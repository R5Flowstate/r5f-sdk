# Building

Release builds only. The tree targets x64 Windows and builds with Visual
Studio 2026 (generator `Visual Studio 18 2026`).

## Requirements

- Visual Studio 2026 with the Desktop Development with C++ workload, the
  MSVC x64 toolset and CMake (bundled with Visual Studio).
- Windows SDK 10.0.10240.0 or higher.
- Optional: Python 3 on `PATH` as `py`, `python3` or `python`, used by the
  pre-build checks. Override the interpreter with
  `-DSDK_PYTHON_EXECUTABLE=<path>` if needed.

## Configure

Run `CreateSolution.bat` from the repository root. It creates
`build_intermediate/` and `game/` and configures CMake with:

```
cmake .. -G"Visual Studio 18 2026" -A"x64"
  -DOPTION_RETAIL=ON -DOPTION_CERTAIN=OFF -DOPTION_LTCG_MODE=ALL
  -DOPTION_WARNINGS_AS_ERRORS=OFF -DBOOST_REGEX_STANDALONE=OFF
```

or run the equivalent directly:

```
cmake -B build_intermediate -G "Visual Studio 18 2026" -A x64
  -DBOOST_REGEX_STANDALONE=OFF -DOPTION_CERTAIN=OFF -DOPTION_RETAIL=ON
  -DOPTION_LTCG_MODE=ALL -DOPTION_WARNINGS_AS_ERRORS=OFF
```

CMake lists sources at configure time. Re-run configure after adding or
removing a source file, after changing CMake flags, or on a fresh checkout;
incremental MSBuild does not pick up new translation units.

### Configure options

| option | default | effect |
|--------|---------|--------|
| `OPTION_RETAIL` | `OFF` | defines `_RETAIL`; retail SDK build |
| `OPTION_CERTAIN` | `OFF` | defines `_CERT`; release build: deterministic `/Brepro` compile and link, trimmed source paths, default `OPTION_WIP=OFF` |
| `OPTION_WIP` | `OFF` when `OPTION_CERTAIN=ON`, otherwise `ON` | defines `SDK_WIP`; gates unfinished S21 client features only (portal gun, scene views, cubemap capture) |
| `OPTION_LTCG_MODE` | `OFF` | `OFF`, `ON` (only targets requesting it), `ALL` (link-time codegen on every Release/Profile target) |
| `OPTION_WARNINGS_AS_ERRORS` | `ON` | treat compiler warnings as errors (third-party code can suppress its own) |
| `OPTION_RING` | `live` | `live` or `playtest`; `playtest` defines `SDK_RING_PLAYTEST` |
| `BOOST_REGEX_STANDALONE` | `OFF` | pass `OFF` to build against the vendored Boost |
| `SDK_PYTHON_EXECUTABLE` | auto-detected | Python used for pre-build checks |

S30 portal, sceneview and cubemap capture are released S30 features and are
built unconditionally in `client_s30`; `OPTION_WIP` does not remove them.

## Build targets

Build each product project in `Release|x64`:

```
msbuild src/core/client.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/core/server.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/core_s30/client_s30.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/loader/loader.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
```

You can also open `build_intermediate/r5sdk.slnx` in Visual Studio and build
the `Release` configuration. Build `loader` through its own `.vcxproj`. Do
not pipe MSBuild through `tail` / `head`; the pipe hides the exit code.

### Output artifacts

All products write to `game/` (with symbols):

- `game/client.dll`, `game/client.pdb`
- `game/server.dll`, `game/server.pdb`
- `game/client_s30.dll`, `game/client_s30.pdb`
- `game/loader.dll`, `game/loader.pdb`

Import libraries go to `lib/<target>/`, intermediate files to
`build_intermediate/`. `PostBuild.cmake` writes `game/build.txt` for the S21
`client` and `server` products; `client_s30` identifies itself through its PE
version resource and the S30 image gate instead.

## Pre-build checks

The S21 `client` and `server` projects run two scripts as pre-build steps
when Python is available and the scripts exist under `tools/`:

- `tools/check_convar_names.py --product <client|server> --root <repo> --build-dir <build>`
  fails the build when the same ConVar or ConCommand wire name is declared
  more than once for one product. Dual-body declarations (one client half,
  one server half) are accepted.
- `tools/check_hot_path.py` fails the build when a detour or send proxy newly
  reaches an expensive call (memory probes, file/registry access, library
  loads, sleeps, pattern scans). Accepted pairs live in
  `tools/hot_path_baseline.txt`; rewrite that file with `--write-baseline`
  only when a new hop is deliberately reviewed.

If Python is not found or a script is absent, configure prints a skip message
and the build proceeds without that check. For a release build, confirm the
configure output found the scripts and Python (or pass
`-DSDK_PYTHON_EXECUTABLE=...`), and keep `tools/check_convar_names.py`,
`tools/check_hot_path.py` and `tools/hot_path_baseline.txt` in the tree.

## Mod tool pin (`mod_tool_pin.h`)

The in-game mod manager only launches `r5f-modtool.exe` when the client was
built with that exact tool's SHA-256 pinned. The generated header
`src/engine/client/mod_tool_pin.h` is not tracked in git.

Before building a client that should ship mod downloads, run:

```
py tools/gen_mod_tool_pin.py <path-to-r5f-modtool.exe>
```

This writes the header with the tool's SHA-256; then build `client` and
`client_s30` for that release. A build without the header has mod downloads
disabled (`ToolPinned()` is false and the mod manager reports the tool as
unavailable). `py tools/gen_mod_tool_pin.py --clear` removes the pin.

The release workflow does not fetch the tool or run this step; a clean CI
build ships with mod downloads off unless the pin header is generated in the
build job before compiling.

## Determinism and line endings

With `OPTION_CERTAIN=ON`, Release builds use `/Brepro` for compilation and
linking, `/d1trimfile:<source root>` and `/PDBALTPATH:%_PDB%`, so the same
source and toolset produce the same binaries and reproducible PDB paths. The
release workflow pins the MSVC toolset, linker, Windows SDK and checks the
CRT/import library hashes before building.

Line endings are part of the build input. `.gitattributes` sets `* -text`,
so git preserves every file's committed bytes on checkout on every machine.
Do not normalize or mass-rewrite line endings; change them only as a
deliberate, reviewed change.

## Fresh clone verification

1. Clone the repository and run `CreateSolution.bat`.
2. Build the four targets above in `Release|x64`.
3. Confirm the configure/build log shows `check_convar_names` and
   `check_hot_path` ran for `client` and `server` (not skipped), and that
   they passed.
4. Confirm `game/client.dll`, `game/server.dll`, `game/client_s30.dll` and
   `game/loader.dll` exist with their PDBs.
5. For a release that ships mod downloads, confirm `mod_tool_pin.h` was
   generated before the client builds.
