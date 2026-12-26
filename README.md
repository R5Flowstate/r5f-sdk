# R5Flowstate SDK

Source SDK for Apex Legends: a detour layer injected into the retail game
executables. It is not a standalone game and contains no game assets.

## Products

This tree builds three products plus the injection loader:

| product | project | injects into | output |
|---------|---------|--------------|--------|
| `client` | `src/core/client.vcxproj` | the Season 21 client (`r5apex.exe`) | `game/client.dll` |
| `server` | `src/core/server.vcxproj` | the Season 3 dedicated server (`r5apex_ds.exe`) | `game/server.dll` |
| `client_s30` | `src/core_s30/client_s30.vcxproj` | the Season 30 client | `game/client_s30.dll` |
| loader | `src/loader/loader.vcxproj` | the host executable (client or dedicated) | `game/loader.dll` |

- `server` is dual-client: one build serves both the S21 and S30 clients.
  `+bridge_client_set auto|s21|s30` (default `auto`) selects the client build
  whose activity numbering and datatable shapes the server speaks.
- `loader.dll` selects `client.dll` or `client_s30.dll` from the host
  executable's PE TimeDateStamp, stages the required launch flags, and runs the
  SDK init gate.

## Supported game builds

| product | game build |
|---------|------------|
| `client` | `R5pc_r5-211_J12_CL6933961_2024_06_14_13_58` (S21 client) |
| `server` | `R5pc_r5launch_N1094_CL456479_2019_10_30_05_20_PM` (S3 dedicated server) |
| `client_s30` | `R5pc_r5-301_J28_CL11570498_FSv30_1_2026_09_16_17_18` (S30 client), PE TimeDateStamp `0x6AAB34CE` |

The S30 SDK is tied to that exact image and fails closed on other images: the
loader only loads `client_s30.dll` when the host PE TimeDateStamp matches, and
the S30 client's hooks resolve only against the matching image. An updated or
patched executable gets no hooks.

This is not a cheat or hack; attempting to use the SDK on the live version of
the game could result in a permanent account ban.

## Source layout

- `src/core_s30/` - S30 client product (`client_s30.dll`): S30 net bridge,
  platform guards, mods and plugin wiring, overlay/UI, gameplay modules, demo
  and practice tools, and portal/sceneview/cubemap tooling. Modules are grouped
  into `bridge/`, `platform/`, `mods/`, `pak/`, `overlay/`, `gameplay/`,
  `practice/` and `debug/`.
- `src/engine/client/`, `src/game/client/` and the S21 client-only libraries -
  S21 client bridge, client modules, and the S21 client product.
- `src/game/shared/`, `src/game/server/`, `src/engine/` - shared and server
  game code used by the dual-client `server` product.
- `src/loader/` - `loader.dll`.
- `src/pluginsystem/`, `src/public/cafe_plugin/` - shared plugin host and the
  plugin C API contract.
- `src/thirdparty/` - vendored dependencies.

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) - products, loader flow, S21
  bridge vs S30 client, module map, plugins, generated tables.
- [docs/BUILD.md](docs/BUILD.md) - configure options, build commands, output
  artifacts, pre-build checks, mod tool pin, determinism.
- [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) - supported builds, image
  gate, feature status and compatibility stubs.
- [docs/SECURITY.md](docs/SECURITY.md) - security model and guards.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) - contributor workflow.
- [CREDITS.md](CREDITS.md) - who made this.
- [AGENTS.md](AGENTS.md) - code conventions and rules for changing this tree.
- [tools/plugin/GUIDE.md](tools/plugin/GUIDE.md) - plugin author guide.

## Building

Visual Studio 2026 with the Desktop C++ workload and a Windows SDK (10.0.10240.0
or higher) is required. CMake is driven by `CreateSolution.bat`, which
generates `build_intermediate` (Visual Studio 2026 generator, x64). Release
only.

1. Run `CreateSolution.bat` from the repository root. Re-run it after adding
   or removing source files; CMake lists sources at configure time.
2. Build each product project in `Release|x64`:
   - `src/core/client.vcxproj` -> `game/client.dll`
   - `src/core/server.vcxproj` -> `game/server.dll`
   - `src/core_s30/client_s30.vcxproj` -> `game/client_s30.dll`
   - `src/loader/loader.vcxproj` -> `game/loader.dll`

All binaries, symbols and generated files land in `game/` and `lib/`. See
[docs/BUILD.md](docs/BUILD.md) for the explicit CMake options, pre-build
checks, and the optional `mod_tool_pin.h` release step.

## Crash reports

The client uploads a minidump only after the EULA is accepted; a dedicated
server uploads only when started with `+backtrace_enabled 1`.

## License and notices

Valve Source SDK terms are in `license/LICENSE` and
`license/thirdpartylegalnotices.txt`; the summary of terms for this repository
is in `NOTICE`. This project is unaffiliated with, and not endorsed by,
Respawn Entertainment or Electronic Arts.

## Security

Report vulnerabilities privately as described in [SECURITY.md](SECURITY.md).
Do not open a public issue for an unreleased vulnerability. The design of the
local network guard, build binding and dev-only tools is summarized in
[docs/SECURITY.md](docs/SECURITY.md).

## Spire [DISCLAIMER]

When you host game servers on the Server Browser (Spire) you will stream your
IP address to the database, which will be stored there until you stop hosting
the server; this is needed so other people can connect to your server.

There is a checkbox in the Server Browser called `Server Visibility` that
defaults to `Offline`.
- `Offline`: No data is broadcasted to the master server; you are playing
  offline.
- `Hidden`: Your server will be broadcasted to the master server, but could
  only be joined using a private token.
- `Online`: Your server will be broadcasted to the master server, and could be
  joined from the public list.

Alternatively, you can host game servers without the use of our master server.
You can grant people access to your game server by sharing the IP address and
port manually. The client can connect using the `connect` command. The usage of
the `connect` command is as follows: IPv4 `connect 127.0.0.1:37015`, IPv6
`connect [::1]:37015`. NOTE: the IP address and port were examples.
